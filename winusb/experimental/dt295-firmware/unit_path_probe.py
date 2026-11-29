# SPDX-License-Identifier: GPL-2.0-only
"""Receive PIX-DT295 TS through the unit 0x016 path instead of the main-CPU pump (diagnostic)."""
# bulk_validate.pyと同じ起動、選局、取り込みリングの設定とTSの解析を使い、リングからEP 0x81へ
# 運ぶ部分だけをユニット0x016のフィーダーに置き換える。--compare-pumpでは、同じチャンネルで
# 主CPUのポンプの区間を先に受信し、2つの経路を同じ条件で比べる。
#
# 各区間の終わりに、ユニット、チャネル、EP、システムのビットを前像へ戻して照合し、次の区間は
# 戻した状態から始める。戻せなかったものがあれば区間を失敗にし、USBの抜き差しを求める。
import argparse
from concurrent.futures import ThreadPoolExecutor, TimeoutError as FutureTimeout
import json
import math
from pathlib import Path
from threading import Event
import time

from aux_probe import image as auxiliary_image, run
from boot_contract import inspect_build
from boot_probe import open_device
from bulk_validate import READ_SIZE, TRANSITION_SECONDS, analyze, channel_arg, pump
from terrestrial_tune import transfers
from ts_ring import RING, RING_SIZE, RUN as CAPTURE_RUN, capture
from unit_path import MARKER_SIGNATURE, RECORD, SENT, START_RESETS, UnitPath, image as feeder_image

TIMEOUTS = (121, 1460)
# 区間の終わりに、フィーダーが送り終えた分がEPから届くのを待つ時間の上限。
QUIET_SECONDS = 2


def strip_marker(dest, total, samples, report):
    """Drop the received stream up to the end of the marker record, keeping the uncut copy."""
    raw = dest / 'bulk-ring.raw'
    data = raw.read_bytes()
    found = data.find(MARKER_SIGNATURE, 0, 1 << 16)
    if found < 0:
        report['marker'] = dict(found=None)
        raise OSError('marker record not found in the first 64 KiB')
    # 目印のTSパケットは署名の 4 バイト前から始まり、記録は 192 バイト。
    cut = found - 4 + RECORD
    raw.rename(dest / 'bulk-ring-uncut.raw')
    raw.write_bytes(data[cut:])
    report['marker'] = dict(found=found, discarded=cut)
    return total - cut, [(max(0, offset - cut), elapsed) for offset, elapsed in samples if offset > cut]


def feed(control, dest, seconds, start_ring, feeder, sample_hz, ring_dump=0, failures=None, flush_records=0,
         cpu_drain=False, marker=False, start_reset=()):
    """Run one capture through the unit path and return the bulk_validate-style samples."""
    path = UnitPath(control, feeder, RING, RING_SIZE, dest, marker=marker, start_reset=start_reset)
    path.prepare()
    paused = Event()
    cancelled = Event()
    ready = Event()
    start = time.monotonic()

    def receive():
        total = 0
        samples = []
        with (dest / 'bulk-ring.raw').open('wb') as stream:
            ready.set()
            while not cancelled.is_set():
                try:
                    data = control.bulk(READ_SIZE)
                except OSError as error:
                    if getattr(error, 'winerror', None) not in TIMEOUTS:
                        raise
                    data = b''
                if data:
                    stream.write(data)
                    total += len(data)
                    samples.append((total, time.monotonic() - start))
                elif paused.is_set():
                    # 停止と送出の確定を求めた後は、空の読み出し (ゼロ長のパケットか、パイプの
                    # 期限の1秒) まで読んでから終える。送信中のEPへの読み出しを取り消すと、
                    # 同じホストコントローラーの別の機器の転送が欠けることがある。
                    break
        return total, samples

    samples = []
    report = dict(sample_hz=sample_hz, start_reset=list(start_reset))
    problems = []
    with ThreadPoolExecutor(max_workers=1) as executor:
        incoming = None
        try:
            path.start()
            incoming = executor.submit(receive)
            if not ready.wait(1):
                raise TimeoutError('USB reader did not start')
            start = time.monotonic()
            start_ring()
            interval = 1 / sample_hz
            next_sample = start
            peak = 0
            alive = None
            with (dest / 'unit-path-samples.csv').open('w') as log:
                log.write('seconds,sent,alive,write,read,pending\n')
                while True:
                    if incoming.done():
                        incoming.result()
                        raise OSError('USB reader ended while the unit path was active')
                    now = time.monotonic()
                    if now - start >= seconds:
                        break
                    if now >= next_sample:
                        stats = path.stats()
                        log.write(f"{now - start:.3f},{stats['sent']},{stats['alive']},"
                                  f"{stats['write']},{stats['read']},{stats['pending']}\n")
                        if stats['alive'] == alive:
                            raise OSError('unit feeder stopped during the stream')
                        alive = stats['alive']
                        peak = max(peak, stats['pending'])
                        next_sample += interval
                    time.sleep(min(.01, max(0, next_sample - time.monotonic())))
            report['ring_peak_pending'] = peak
            if flush_records:
                # 終わりの記録がユニットより先の FIFO に残る (受信した記録とリングの比較で確認) ため、
                # 止める前にレコードをさらに送らせ、その分で押し出されるかを確かめる。
                at_stop = path.get(SENT)
                deadline = time.monotonic() + 1
                while path.get(SENT) < at_stop + flush_records:
                    if time.monotonic() >= deadline:
                        raise OSError('unit feeder did not send the flush records')
                report['flush'] = dict(records_at_stop=at_stop, extra=flush_records)
            report['ring_peak_ratio'] = round(peak / RING_SIZE, 4)
            if not path.pause():
                raise OSError('unit feeder did not answer the stop request')
            if ring_dump:
                # 取り込みはリングの読み出し位置で止まらず、フィーダーの停止の後もリングを上書きし続ける
                # (Rev.01 の実機で、終了までの約 2.7 秒にリングを 1 周以上した)。リングを受信した記録と
                # 比べるため、ts_ring.py の終了処理と同じ書き込みで、ここで取り込みを止める。
                path.put(CAPTURE_RUN, 0x04000000)
                deadline = time.monotonic() + 1
                while path.get(CAPTURE_RUN):
                    if time.monotonic() >= deadline:
                        raise OSError('TS capture did not stop')
                report['capture_stopped_at'] = path.stats()['write']
            # 一杯になっていない最後のパケットを送らせてから、読み出しの終わりを待つ。
            path.commit()
            report['sent_records'] = path.get(SENT)
            paused.set()
            total, samples = incoming.result(timeout=QUIET_SECONDS + 2)
            # 読み出しが空になった後も EP に残っていた分を、もう一度確定させて読み、同じ記録へ足す。
            # Rev.01 の最初の実機試験では、最後の 196 バイトがこの時点で届いていなかった。
            if cpu_drain:
                # DMA のモードでは、満ちていないパケットの確定が効かない可能性がある。主CPUのポンプと同じ
                # CPU のモードへ戻してから確定させ、残りが EP から出るかを確かめる。
                path.ep_mode(False)
            tail = path.drain()
            if tail:
                with (dest / 'bulk-ring.raw').open('ab') as stream:
                    stream.write(tail)
                total += len(tail)
                samples.append((total, time.monotonic() - start))
            path.buffer['end'] = path.buffer_state()
            report['buffer'] = path.buffer
            report['tail_bytes'] = len(tail)
            if marker:
                total, samples = strip_marker(dest, total, samples, report)
            report['received_bytes'] = total
            if ring_dump:
                # 取り込みのリングの先頭と、最後に送ったレコードまでを保存し、受信した記録と比べられるようにする。
                # 送出の合計がリング長より短ければ、先頭はこのストリームの最初の記録のまま残っている。
                ring = path.stats()
                (dest / 'ring-head.bin').write_bytes(path.ring_bytes(0, ring_dump))
                (dest / 'ring-tail.bin').write_bytes(path.ring_bytes(ring['read'] - ring_dump, ring_dump))
                report['ring_dump'] = dict(bytes=ring_dump, write=ring['write'], read=ring['read'],
                                           wrapped=report['sent_records'] * RECORD >= RING_SIZE)
            # 送ったレコードはすべて1度だけ届く。ゼロ長のパケットは数に入らない。
            if total != report['sent_records'] * RECORD:
                problems.append(f"received {total} bytes for {report['sent_records']} records")
        finally:
            cancelled.set()
            paused.set()
            # EPの設定を戻す前に、読み出しのスレッドが終わる (パイプの期限は1秒) のを待つ。
            if incoming is not None:
                try:
                    incoming.exception(timeout=QUIET_SECONDS + 2)
                except FutureTimeout:  # Python 3.10ではTimeoutErrorと別のクラス
                    problems.append('USB reader did not finish before restoration')
            restore_problems = path.restore()
            problems += restore_problems
            report['problems'] = problems
            (dest / 'unit-path.json').write_text(json.dumps(report, indent=2) + '\n')
            print('unit_path_report=' + json.dumps(report), flush=True)
    # 復元できなかった機器は状態が分からないため、--keep-going でも次の区間へ進まない。
    if problems and (restore_problems or failures is None):
        raise OSError('unit path failed: ' + '; '.join(problems))
    if problems:
        failures.append(dict(segment=dest.name, problems=problems))
    if not samples:
        raise OSError('no TS arrived through the unit path')
    with (dest / 'bulk-timing.csv').open('w') as log:
        log.write('bytes,seconds\n')
        log.writelines(f'{offset},{elapsed:.6f}\n' for offset, elapsed in samples)
    return samples


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('interface')
    parser.add_argument('auxiliary_build', type=Path)
    parser.add_argument('bulk_build', type=Path)
    parser.add_argument('feeder_build', type=Path)
    parser.add_argument('init_trace', type=Path)
    parser.add_argument('evidence', type=Path)
    parser.add_argument('--channels', nargs='+', type=channel_arg, required=True)
    parser.add_argument('--seconds', type=float, default=5)
    parser.add_argument('--long-seconds', type=float, default=0,
                        help='additional unit-path receive on the last channel (e.g. 1800)')
    parser.add_argument('--compare-pump', action='store_true',
                        help='receive each channel through the main-CPU pump first')
    parser.add_argument('--ring-dump', type=int, default=0, metavar='BYTES',
                        help='save this many bytes of the ring head and of the ring up to the last sent record')
    parser.add_argument('--flush-records', type=int, default=0, metavar='N',
                        help='before stopping the feeder, let it send N more records (diagnostic)')
    parser.add_argument('--start-reset', action='append', choices=START_RESETS, default=[],
                        help='apply a candidate reset of the path after the unit at every start (diagnostic)')
    parser.add_argument('--marker', action='store_true',
                        help='use a feeder built with --marker and drop the stream up to its marker record (diagnostic)')
    parser.add_argument('--cpu-drain', action='store_true',
                        help='at stop, put EP 0x81 back in CPU mode before the final commit and drain (diagnostic)')
    parser.add_argument('--keep-going', action='store_true',
                        help='record a unit segment whose byte count is off and go on to the next one '
                             '(the probe still fails at the end; a restore problem still stops it)')
    parser.add_argument('--sample-hz', type=float, default=2,
                        help='how often to read the feeder counters and ring offsets')
    args = parser.parse_args()
    if (not math.isfinite(args.seconds) or args.seconds <= TRANSITION_SECONDS
            or not math.isfinite(args.long_seconds)
            or (args.long_seconds != 0 and args.long_seconds <= TRANSITION_SECONDS)):
        parser.error('capture durations must exceed one second (zero disables the additional receive)')
    if args.ring_dump < 0 or args.ring_dump % 64 or args.ring_dump > 0x100000:
        parser.error('--ring-dump must be a multiple of 64 up to 1 MiB')
    if not math.isfinite(args.sample_hz) or not 0.1 <= args.sample_hz <= 20:
        parser.error('--sample-hz must be between 0.1 and 20')

    rows = [json.loads(line) for line in args.init_trace.read_text().splitlines()]
    auxiliary = auxiliary_image(args.auxiliary_build)
    feeder = feeder_image(args.feeder_build, RING, RING_SIZE, args.marker)
    inspect_build(args.bulk_build)
    manifest = json.loads((args.bulk_build / 'manifest.json').read_text(encoding='utf-8'))
    if 'bulk_pump.c' not in manifest.get('sources', {}):
        parser.error('bulk build must be generated with build.py --bulk')
    args.evidence.mkdir(parents=True)
    index = 0
    results = []
    failures = []
    long_capture = None

    def receive_segment(channel, tune_seconds):
        nonlocal index, long_capture
        index += 1
        locked_at = time.monotonic()

        def segment(name, seconds, tuned, unit):
            dest = args.evidence / name
            dest.mkdir()
            setup_seconds = None

            def receive(start_ring):
                nonlocal setup_seconds
                if tuned is not None:
                    setup_seconds = time.monotonic() - locked_at + tuned
                if unit:
                    return feed(control, dest, seconds, start_ring, feeder, args.sample_hz, args.ring_dump,
                                failures if args.keep_going else None, args.flush_records, args.cpu_drain,
                                args.marker, args.start_reset)
                return pump(control, dest, seconds, start_ring)

            samples = capture(control, args.bulk_build, dest, receive)
            return dest, channel, samples, seconds, tuned, setup_seconds

        label = channel.label.lower()
        modes = (('pump', False), ('unit', True)) if args.compare_pump else (('unit', True),)
        for mode, unit in modes:
            # 2つ目の区間はロックから時間がたっているため、選局からの時間は記録しない。
            captured = segment(f'{index:02d}-{label}-{mode}', args.seconds,
                               tune_seconds if mode == modes[0][0] else None, unit)
            passed = analyze(*captured)
            failed = any(f['segment'] == captured[0].name for f in failures)
            results.append(dict(segment=captured[0].name, mode=mode, passed=passed and not failed))
            if not passed:
                raise OSError(f'{captured[0].name} failed TS validation')
        if index == len(args.channels) and args.long_seconds:
            long_capture = segment(f'long-{label}-unit', args.long_seconds, None, True)

    try:
        with open_device(args.interface, bulk_input=True) as control:
            run(control, auxiliary, args.evidence, 7,
                transfers(rows, args.evidence, args.channels, receive_segment))
        print('session_restore=verified', flush=True)
        if long_capture is not None:
            passed = analyze(*long_capture)
            results.append(dict(segment=long_capture[0].name, mode='unit', passed=passed))
            if not passed:
                raise OSError(f'{long_capture[0].name} failed TS validation')
        if failures:
            raise OSError('unit path failed: ' + '; '.join(
                f"{f['segment']}: {', '.join(f['problems'])}" for f in failures))
    finally:
        (args.evidence / 'summary.json').write_text(json.dumps(results, indent=2) + '\n')


if __name__ == '__main__':
    main()
