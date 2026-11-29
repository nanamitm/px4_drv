# SPDX-License-Identifier: GPL-2.0-only
"""Set up, watch and restore the PIX-DT295 unit 0x016 TS path (diagnostic, unverified).

取り込みリングからEP 0x81までを、主CPUのポンプを使わずにユニット0x016のフィーダー、
ストリームのチャネル0、DMAモードのEPで運ぶ。レジスターの位置と値は smpn2/pix-dt295
(MIT) の docs/device.md と docs/raw-ts.md の記載による。この経路は同氏の実機で確認された
もので、Rev.01を含むこのリポジトリの検証環境では未確認のため、開始前に前像を照合し、
変更したものはすべて戻して照合する。
"""
from hashlib import sha256
import json
import time

from aux_probe import mapped_read, mapped_write

UNIT = 0x01600000
RAM = UNIT + 0x000a0000
RAM_SIZE = 0x4000
VECTOR = UNIT + 0x000ffffc
ENTRY = 0x000a2d00
GO = UNIT + 0x000a3f00
SENT = UNIT + 0x000a3f40
STOPPED = UNIT + 0x000a3f80
ALIVE = UNIT + 0x000a3fc0
RING_REGISTERS = 0x01902028  # 書き込み位置、読み出し位置の順の2語
RECORD = 192
# source_firmware.cppが起動時に照合する、電源投入直後のユニット0x016 (+0, +4)。
COLD_UNIT = bytes.fromhex('000200ff01000000')

BYTE_ENABLE = 0xfd814c
EP_DMA = 0xfdbc14
EP_MODE = 0xfdbc04  # source_firmware.cpp の StartEndpoint が主CPUのポンプの前に 0x85000000 を書く語
# --start-reset の候補。ユニットより先の FIFO に前のストリームの終わりが残る (Rev.01 の実機) ため、
# 開始のたびに試し、次のストリームの先頭の残りが 0 になるかを確かめる診断用。
START_RESETS = ('unit-output', 'channel-clock', 'ep-mode', 'ep-reset-dma')
EP = 1  # EP 0x81
EP_CTRL = 0xfdbd08 + 8 * (EP - 1)
EP_STATUS = 0xfdbd0c + 8 * (EP - 1)
CHANNEL = 0xfd8200  # チャネル0 (+0 制御, +4 設定)
CHANNEL_BIT = 1 << 16
CHANNEL_CLOCK = 0xfd8010
CHANNEL_RESET = 0xfd8014
CHANNEL_CONF = 0xb09f0000  # bit 15-12はEPのFIFOの番号 (EP 0x81は0)
# 経路を開く16bitのビット。0xf1010cのbit 3はUSB全体を止めるため立てない。
SYSTEM_BITS = ((0xf1010c, 0x8000), (0xf10130, 0x0001), (0xf10128, 0x0800))
# ユニットのブロックの設定 (オフセット, 値, 戻すか)。割り込みの消去 (0xffffffffの書き込み) は
# 状態を持たないため戻さない。+4 (クロック) はコアの保持と合わせて照合する。
UNIT_SETUP = (
    (0x10, 0xffffffff, False), (0x20, 0xffffffff, False), (0xb8, 0xffffffff, False),
    (0xc8, 0xffffffff, False), (0x90, 0xffffffff, False),
    (0x50, 0x03417673, True), (0x60, 0, True), (0x30, 0x03417673, True), (0x40, 0xfc000004, True),
    (0xb4, 0, True), (0xa0, 0x00010000, True), (0x4, 0xffffffff, False),
    (0x1000, 0xfff00000, True), (0x1018, None, True), (0x1028, None, True),
    # バッファー管理部 (16bitのレジスターで、語の上位の半分)。領域の境界と大きさは純正の多重化と同じ。
    (0x10010, 0, True), (0x10030, 0, True), (0x10034, 0x0800 << 16, True),
    (0x10038, 0x1000 << 16, True), (0x1003c, 0x1840 << 16, True), (0x10040, 0x1840 << 16, True),
    (0x10080, 0x00b8 << 16, True), (0x10084, 0x00b8 << 16, True), (0x10088, 0x00c0 << 16, True),
    (0x1008c, 0x00b8 << 16, True), (0x100b0, 0x1880 << 16, True), (0x100b4, 0x1920 << 16, True),
    (0x2020, 0, True), (0x2024, 0, True), (0x202c, 0x03000400, True), (0x2030, 0x05010101, True),
    (0x3008, 0, True),
    # 出力ブロック (188バイトのTSを192バイトの記録で) と、その開始。
    (0x5000, 0x011080c0, True), (0x5008, 0x11000000, True), (0x200c, 0x01000000, True),
    (0x5004, 0x01000000, True),
)
POLLS = 200
DRAIN_MAX = 1 << 20
# --marker の目印のレコード (build_unit_feeder.py の MARKER と同じ物理アドレス)。ヌルのTSパケットの中に、
# ホストが目印と分かる署名を置く。末尾の 4 バイトはリングのレコードと同じく 0。
MARKER = 0x0198ec00
MARKER_SIGNATURE = b'PX4DT295-UNIT-PATH-MARKER\0'
MARKER_RECORD = (bytes((0x47, 0x1f, 0xff, 0x10)) + MARKER_SIGNATURE).ljust(188, bytes((0xff,))) + bytes(4)


def image(build, ring, ring_size, marker=False):
    """Return the feeder image after checking that it was built for this ring (and the marker)."""
    manifest = json.loads((build / 'manifest.json').read_text(encoding='utf-8'))
    data = (build / 'unit_feeder.bin').read_bytes()
    if (manifest.get('target') != 'PIX-DT295 unit feeder FR' or manifest.get('deployable') is not False
            or manifest.get('entry') != f'{ENTRY:#010x}'
            or manifest.get('ring_base') != f'{ring & 0x7fffffff:#010x}'
            or manifest.get('ring_size') != f'{ring_size:#x}'
            or manifest.get('marker') != (f'{MARKER:#010x}' if marker else None)
            or not 0 < len(data) <= 0x1200
            or manifest.get('binary') != dict(file='unit_feeder.bin', bytes=len(data),
                                              sha256=sha256(data).hexdigest())):
        raise ValueError('expected a unit feeder built for the ts_ring.py ring')
    return data.ljust((len(data) + 3) & ~3, b'\0')


class UnitPath:
    """One use of the path: prepare() checks and saves, start() opens, restore() undoes everything."""

    def __init__(self, control, feeder, ring, ring_size, evidence, marker=False, start_reset=()):
        if ring_size % RECORD or ring_size % 512 or ring_size & 0x1f or ring_size > 0x00ffffe0:
            raise ValueError('ring size must be a multiple of 192, 512 and 32')
        self.control = control
        self.feeder = feeder
        self.ring = ring & 0x7fffffff
        self.ring_cpu = ring | 0x80000000
        self.ring_size = ring_size
        self.evidence = evidence
        self.saved = None
        self.loaded = self.unit_set = self.channel_set = self.system_set = False
        self.generation = 0
        self.marker = marker
        if set(start_reset) - set(START_RESETS):
            raise ValueError(f'unknown start reset: {sorted(set(start_reset) - set(START_RESETS))}')
        self.start_reset = tuple(start_reset)
        self.marker_written = False

    # 24bit以内は直接、それより上は0xBCのバンク窓で読み書きする。
    def get(self, address, size=4):
        data = (self.control(address, size) if address < 0x1000000
                else mapped_read(self.control, address, size))
        return int.from_bytes(data, 'big')

    def put(self, address, value, size=4):
        data = value.to_bytes(size, 'big')
        if address < 0x1000000:
            self.control(address, data)
        else:
            mapped_write(self.control, address, data)

    def enabled(self, group, address, value):
        """Write a USB block register through its byte enables, as source_firmware.cpp does."""
        try:
            self.put(BYTE_ENABLE, group)
            self.put(address, value)
        finally:
            self.put(BYTE_ENABLE, 0xf)

    def prepare(self):
        unit = mapped_read(self.control, UNIT, 8)
        vector = mapped_read(self.control, VECTOR, 4)
        if unit != COLD_UNIT:
            raise ValueError(f'unit 0x016 is not in its power-on state: {unit.hex()}')
        if self.get(BYTE_ENABLE) != 0xf:
            raise ValueError('USB byte enables are not at their default')
        dma = self.get(EP_DMA)
        if dma & (1 << (16 + EP)):
            raise ValueError(f'EP 0x81 is already in DMA mode ({dma:08x})')
        ram = mapped_read(self.control, RAM, RAM_SIZE)
        (self.evidence / 'unit-ram-before.bin').write_bytes(ram)
        self.saved = dict(
            unit=unit, vector=vector, ram=ram, clock=self.get(UNIT + 0x404),
            marker=mapped_read(self.control, MARKER | 0x80000000, RECORD) if self.marker else None,
            registers=[(offset, self.get(UNIT + offset)) for offset, _, restore in UNIT_SETUP if restore],
            system=[(address, self.get(address, 2)) for address, _ in SYSTEM_BITS],
            ep_dma=dma, ep_ctrl=self.get(EP_CTRL), ep_mode=self.get(EP_MODE),
            channel=[(address, self.get(address)) for address in (CHANNEL, CHANNEL + 4)],
            channel_clock=self.get(CHANNEL_CLOCK) & CHANNEL_BIT,
            channel_reset=self.get(CHANNEL_RESET) & CHANNEL_BIT)
        (self.evidence / 'unit-path-before.json').write_text(json.dumps(dict(
            unit=unit.hex(), vector=vector.hex(), clock=f"{self.saved['clock']:08x}",
            registers={f'{offset:#x}': f'{value:08x}' for offset, value in self.saved['registers']},
            system={f'{address:#x}': f'{value:04x}' for address, value in self.saved['system']},
            ep_dma=f'{dma:08x}', ep_ctrl=f"{self.saved['ep_ctrl']:08x}",
            channel={f'{address:#x}': f'{value:08x}' for address, value in self.saved['channel']},
            channel_clock=bool(self.saved['channel_clock']), channel_reset=bool(self.saved['channel_reset'])),
            indent=2) + '\n')
        print('unit_path_preimage=saved', flush=True)
        self.buffer = dict(before=self.buffer_state())

    def alive(self):
        first = self.get(ALIVE)
        return any(self.get(ALIVE) != first for _ in range(8))

    def hold(self):
        self.put(UNIT + 4, 0xffffffff)
        self.put(UNIT, 0xffffffff)

    def start_feeder(self):
        self.hold()
        self.loaded = True
        mapped_write(self.control, UNIT + ENTRY, self.feeder)
        if mapped_read(self.control, UNIT + ENTRY, len(self.feeder)) != self.feeder:
            raise OSError('unit feeder readback mismatch')
        for address in (GO, SENT, STOPPED, ALIVE):
            self.put(address, 0)
        self.put(VECTOR, ENTRY)
        # 先にすべてのリセットとクロックを入れてからクロックを戻し、コア (bit 17) と bit 16
        # 以外のリセットを解く。最後に残りのリセットを1度入れて解く (smpn2/pix-dt295 の手順)。
        for offset, value in ((4, 0xffffffff), (0, 0xffffffff), (4, 0x00800000), (4, 0),
                              (0, 0xfffcffff), (0, 0x000000f7), (0, 0)):
            self.put(UNIT + offset, value)
        if not self.alive():
            raise OSError('unit feeder did not start')
        print('unit_feeder=running', flush=True)

    def set_up_unit(self):
        self.unit_set = True
        self.put(UNIT + 0x404, self.get(UNIT + 0x404) | 0x00040000)
        for offset, value, _ in UNIT_SETUP:
            if offset == 0x1018:
                value = self.ring & 0x07ffffe0
            elif offset == 0x1028:
                value = self.ring_size & 0x00ffffe0
            self.put(UNIT + offset, value)

    def reset_ep(self, value):
        """Reset EP 0x81 (control 1, then wait for bit 0) and write its control word back."""
        self.enabled(8, EP_CTRL, 1)
        for _ in range(POLLS):
            if not self.get(EP_CTRL) & 1:
                break
        else:
            raise OSError('EP 0x81 reset did not complete')
        self.enabled(6, EP_CTRL, value)
        self.enabled(6, EP_CTRL, self.get(EP_CTRL))

    def ep_mode(self, dma):
        on, off = 1 << (16 + EP), 1 << EP
        value = self.get(EP_DMA)
        self.enabled(2, EP_DMA, value | on if dma else value & ~on)
        value = self.get(EP_DMA)
        self.enabled(8, EP_DMA, value & ~off if dma else value | off)

    def set_up_channel(self):
        self.channel_set = True
        self.reset_ep(0x00ff6000)
        self.ep_mode(True)
        # クロックとリセットの1回のパルスが無いと、チャネルは設定の書き込みを受け付けない。
        self.put(CHANNEL_CLOCK, self.get(CHANNEL_CLOCK) | CHANNEL_BIT)
        self.put(CHANNEL_RESET, self.get(CHANNEL_RESET) | CHANNEL_BIT)
        self.put(CHANNEL, 0)
        self.put(CHANNEL, 1)
        self.put(CHANNEL_RESET, self.get(CHANNEL_RESET) & ~CHANNEL_BIT)
        self.put(CHANNEL, 0)
        self.put(CHANNEL + 4, CHANNEL_CONF)
        self.put(CHANNEL, 2)

    def set_system_bits(self):
        self.system_set = True
        for address, bit in SYSTEM_BITS:
            self.put(address, self.get(address, 2) | bit, 2)
            if not self.get(address, 2) & bit:
                raise OSError(f'system bit {bit:#06x} at {address:#x} did not set')

    def commit(self):
        """Send the packet EP 0x81 is still filling (an empty one goes as a zero-length packet)."""
        self.enabled(8, EP_STATUS, 4)

    def drain(self):
        """Read what EP 0x81 still holds (after committing its partial packet) and return it."""
        self.commit()
        out = bytearray()
        while len(out) < DRAIN_MAX:
            try:
                data = self.control.bulk(65536)
            except OSError as error:
                if getattr(error, 'winerror', None) in (121, 1460):
                    break
                raise
            if not data:
                break
            out += data
        return bytes(out)

    def start(self):
        if self.saved is None:
            raise RuntimeError('prepare() must run first')
        self.start_feeder()
        if 'unit-output' in self.start_reset:
            # 出力ブロックを止めてから設定し直す。
            self.unit_set = True
            for offset in (0x5004, 0x5000, 0x5008):
                self.put(UNIT + offset, 0)
        self.set_up_unit()
        if 'channel-clock' in self.start_reset:
            # チャネル0をリセットに保ったまま、クロックを一度止めて入れ直す (bit 16 だけを変える)。
            self.channel_set = True
            self.put(CHANNEL_RESET, self.get(CHANNEL_RESET) | CHANNEL_BIT)
            self.put(CHANNEL_CLOCK, self.get(CHANNEL_CLOCK) & ~CHANNEL_BIT)
            self.put(CHANNEL_CLOCK, self.get(CHANNEL_CLOCK) | CHANNEL_BIT)
            self.put(CHANNEL, 0)
            self.put(CHANNEL_RESET, self.get(CHANNEL_RESET) & ~CHANNEL_BIT)
        if 'ep-mode' in self.start_reset:
            # 主CPUのポンプの前と同じ値を一度書いて、元へ戻す。
            self.channel_set = True
            self.enabled(1, EP_MODE, 0x85000000)
            self.enabled(1, EP_MODE, self.saved['ep_mode'])
        self.set_up_channel()
        if 'ep-reset-dma' in self.start_reset:
            # DMA のモードにした後で、EP をもう一度リセットする。
            self.reset_ep(0x00ff6000)
        self.set_system_bits()
        left = self.drain()
        if left:
            print(f'unit_path_drained bytes={len(left)}', flush=True)
        self.generation += 1
        self.buffer['ready'] = self.buffer_state()
        if self.marker:
            self.marker_written = True
            mapped_write(self.control, MARKER | 0x80000000, MARKER_RECORD)
            if mapped_read(self.control, MARKER | 0x80000000, RECORD) != MARKER_RECORD:
                raise OSError('marker record readback mismatch')
        self.put(GO, self.generation)
        print('unit_path=started', flush=True)

    def buffer_state(self):
        """The unit's buffer manager words (+0x10000..+0x100bf), as hex, for comparing starts and stops."""
        data = mapped_read(self.control, UNIT + 0x10000, 0xc0)
        return {f'{0x10000 + i:#x}': data[i:i + 4].hex() for i in range(0, len(data), 4)}

    def ring_bytes(self, offset, count):
        """Read count bytes of the capture ring from offset (wrapping), through the 0xBC bank window."""
        out = bytearray()
        offset %= self.ring_size
        while count:
            address = self.ring_cpu + offset
            size = min(count, 0x20000 - (address & 0x1ffff), self.ring_size - offset)
            out += mapped_read(self.control, address, size)
            count -= size
            offset = (offset + size) % self.ring_size
        return bytes(out)

    def stats(self):
        """Feeder counters and ring offsets, read while the path runs."""
        ring = mapped_read(self.control, RING_REGISTERS, 8)
        write, read = int.from_bytes(ring[:4], 'big'), int.from_bytes(ring[4:], 'big')
        return dict(sent=self.get(SENT), alive=self.get(ALIVE), write=write, read=read,
                    pending=(write - read) % self.ring_size)

    def pause(self):
        """Stop the feeder sending and wait for it. What it sent still reaches EP 0x81."""
        if not self.loaded or not self.get(GO):
            return True
        self.put(STOPPED, 0)
        self.put(GO, 0)
        for _ in range(POLLS):
            if self.get(STOPPED) == 1:
                return True
        return False

    def restore(self):
        """Undo start() in reverse and compare. Returns what could not be put back."""
        if self.saved is None:
            return []
        saved = self.saved
        problems = []

        # 1つの段階が失敗しても残りの段階を続け、戻せなかったものをすべて記録する。
        def step(name, action):
            try:
                action()
            except (OSError, ValueError) as error:
                problems.append(f'{name}: {error}')

        def stop_feeder():
            if not self.pause():
                problems.append('feeder did not answer the stop request')

        def system():
            for address, value in reversed(saved['system']):
                self.put(address, value, 2)

        def channel():
            self.put(CHANNEL, 0)
            self.ep_mode(False)
            self.reset_ep(saved['ep_ctrl'])
            # source_firmware.cppのStopEndpointと同じ順で、EPの語を前像へ戻す。
            self.enabled(2, EP_DMA, saved['ep_dma'])
            self.enabled(8, EP_DMA, saved['ep_dma'])
            if self.get(EP_MODE) != saved['ep_mode']:
                self.enabled(1, EP_MODE, saved['ep_mode'])
            for address, value in reversed(saved['channel']):
                self.put(address, value)
            for address, bit in ((CHANNEL_RESET, saved['channel_reset']),
                                 (CHANNEL_CLOCK, saved['channel_clock'])):
                self.put(address, (self.get(address) & ~CHANNEL_BIT) | bit)

        def unit_registers():
            # フィーダーが止まった後、コアを保持する前に、ブロックの設定を逆順に戻す。
            for offset, value in reversed(saved['registers']):
                self.put(UNIT + offset, value)

        def core():
            self.hold()
            first = self.get(ALIVE)
            time.sleep(0.01)
            if self.get(ALIVE) != first:
                problems.append('feeder still runs after the unit was held')
            mapped_write(self.control, RAM, saved['ram'])
            mapped_write(self.control, VECTOR, saved['vector'])
            if self.marker_written:
                mapped_write(self.control, MARKER | 0x80000000, saved['marker'])
            # 保持 (+0 と +4 に 0xffffffff) のままでは、+4 が 0d8f7ff3 と読め、電源投入直後の 01000000 に戻らない
            # (Rev.01 の実機)。source_firmware.cpp の終了処理と同じく、保存したリセットとクロックの語を書き戻す。
            self.put(UNIT, int.from_bytes(saved['unit'][:4], 'big'))
            self.put(UNIT + 4, int.from_bytes(saved['unit'][4:], 'big'))

        def compare():
            # 戻した値を読み、違うものを記録する。違いが残る場合は抜き差しが必要。
            checks = [(f'system {address:#x}', self.get(address, 2), value)
                      for address, value in saved['system']]
            checks += [('EP_DMA', self.get(EP_DMA), saved['ep_dma']), ('EP_MODE', self.get(EP_MODE), saved['ep_mode'])]
            checks += [(f'channel {address:#x}', self.get(address), value) for address, value in saved['channel']]
            checks += [(f'unit +{offset:#x}', self.get(UNIT + offset), value)
                       for offset, value in saved['registers']]
            checks += [('unit +0x404', self.get(UNIT + 0x404), saved['clock'])]
            problems.extend(f'{name}: expected {expected:08x}, observed {observed:08x}'
                            for name, observed, expected in checks if observed != expected)
            if self.marker_written and mapped_read(self.control, MARKER | 0x80000000, RECORD) != saved['marker']:
                problems.append('SDRAM under the marker record differs from its preimage')
            if mapped_read(self.control, RAM, RAM_SIZE) != saved['ram']:
                problems.append('unit RAM differs from its preimage')
            if mapped_read(self.control, VECTOR, 4) != saved['vector']:
                problems.append('unit reset vector differs from its preimage')
            unit = mapped_read(self.control, UNIT, 8)
            if unit != saved['unit']:
                problems.append(f'unit 0x016 control state {unit.hex()} differs from {saved["unit"].hex()}')

        if self.loaded:
            step('feeder stop', stop_feeder)
        if self.system_set:
            step('system bits', system)
        if self.channel_set:
            step('channel and EP', channel)
        if self.unit_set:
            step('unit registers', unit_registers)
        if self.loaded:
            step('unit core', core)
        if self.unit_set:
            step('unit clock', lambda: self.put(UNIT + 0x404, saved['clock']))
        step('comparison', compare)
        (self.evidence / 'unit-path-restore.json').write_text(json.dumps(dict(problems=problems), indent=2) + '\n')
        self.saved = None
        self.loaded = self.unit_set = self.channel_set = self.system_set = self.marker_written = False
        print('unit_path_restore=' + ('verified' if not problems else 'MISMATCH (USB replug required)'),
              flush=True)
        return problems
