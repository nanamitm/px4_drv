#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the source-only unit 0x016 TS feeder diagnostic. Does not load it onto hardware."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parent
ENTRY = 0x000a2d00
MAILBOX = 0x000a3f00
# ts_ring.pyのRING / RING_SIZEと同じ値。ts_ringはWinUSBを読み込むため、ビルドでは取り込まない。
# 一致はtests/test_unit_path.pyで確認する。
RING = 0x8138ec00
RING_SIZE = 0x600000
# --marker の目印のレコードの置き場所 (物理)。6 MiB のリングの終わりの直後で、リングの外にある。
# 0x0198ec00〜0x019fffff は 1 MiB のリングの受信の後も電源投入直後の模様のままだった (f9d8041)。
# ホストが前像を保存して書き、終わりに戻す。
MARKER = 0x0198ec00


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--assembler', default='fr30-elf-as')
    ap.add_argument('--linker', default='fr30-elf-ld')
    ap.add_argument('--objcopy', default='fr30-elf-objcopy')
    ap.add_argument('--objdump', default='fr30-elf-objdump')
    ap.add_argument('--out', type=Path, default=ROOT / 'build' / 'unit-feeder')
    ap.add_argument('--marker', action='store_true',
                    help='send one marker record from MARKER before the ring records (diagnostic)')
    args = ap.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    # リング長はts_ring.pyが取り込みに設定する値と同じにする。異なると読み出し位置が折り返さない。
    marker = ['--defsym', f'MARKER_BASE={MARKER:#x}', '--defsym', f'RING_BASE={RING & 0x07ffffe0:#x}'] if args.marker else []
    subprocess.run([args.assembler, '--defsym', f'RING_SIZE={RING_SIZE:#x}', *marker, '-o', str(out / 'unit_feeder.o'),
                    str(ROOT / 'unit_feeder.s')], check=True)
    subprocess.run([args.linker, '-T', str(ROOT / 'unit_feeder.ld'), '-Map', str(out / 'unit_feeder.map'),
                    '-o', str(out / 'unit_feeder.elf'), str(out / 'unit_feeder.o')], check=True)
    subprocess.run([args.objcopy, '-O', 'binary', str(out / 'unit_feeder.elf'), str(out / 'unit_feeder.bin')],
                   check=True)
    with (out / 'unit_feeder.asm').open('wb') as stream:
        subprocess.run([args.objdump, '-d', str(out / 'unit_feeder.elf')], stdout=stream, check=True)
    data = (out / 'unit_feeder.bin').read_bytes()
    if not 0 < len(data) <= MAILBOX - ENTRY:
        raise ValueError('unit feeder image does not fit before its mailbox')
    digest = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
    sources = ['unit_feeder.s', 'unit_feeder.ld', 'build_unit_feeder.py']
    manifest = dict(schema=1, target='PIX-DT295 unit feeder FR', stage='diagnostic-unverified',
                    deployable=False, unit='0x016', entry=f'{ENTRY:#010x}', mailbox=f'{MAILBOX:#010x}',
                    ring_base=f'{RING & 0x7fffffff:#010x}', ring_size=f'{RING_SIZE:#x}', record_bytes=192,
                    marker=f'{MARKER:#010x}' if args.marker else None,
                    tools={name: subprocess.check_output([tool, '--version'], text=True).splitlines()[0]
                           for name, tool in [('as', args.assembler), ('ld', args.linker),
                                              ('objcopy', args.objcopy), ('objdump', args.objdump)]},
                    sources={name: digest(ROOT / name) for name in sources},
                    binary=dict(file='unit_feeder.bin', bytes=len(data), sha256=digest(out / 'unit_feeder.bin')))
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(manifest, indent=2))


if __name__ == '__main__':
    main()
