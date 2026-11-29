#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the source-only auxiliary-core ring prefetch (diagnostic). Does not load it onto hardware."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parent
ENTRY = 0x000a1000
CODE_END = 0x000a3000
# ts_ring.pyのRING / RING_SIZEと同じ値。ts_ringはWinUSBを読み込むため、ビルドでは取り込まない。
# 一致はtests/test_aux_prefetch.pyで確認する。
RING = 0x8138ec00
RING_SIZE = 0x600000


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--assembler', default='fr30-elf-as')
    ap.add_argument('--linker', default='fr30-elf-ld')
    ap.add_argument('--objcopy', default='fr30-elf-objcopy')
    ap.add_argument('--objdump', default='fr30-elf-objdump')
    ap.add_argument('--out', type=Path, default=ROOT / 'build' / 'aux-prefetch')
    args = ap.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    # リング長はts_ring.pyが取り込みに設定する値と同じにする。異なると読み出し位置が折り返さない。
    subprocess.run([args.assembler, '--defsym', f'RING_SIZE={RING_SIZE:#x}', '--defsym', f'RING_CPU={RING | 0x80000000:#x}',
                    '-o', str(out / 'aux_prefetch.o'),
                    str(ROOT / 'aux_prefetch.s')], check=True)
    subprocess.run([args.linker, '-T', str(ROOT / 'aux_prefetch.ld'), '-Map', str(out / 'aux_prefetch.map'),
                    '-o', str(out / 'aux_prefetch.elf'), str(out / 'aux_prefetch.o')], check=True)
    subprocess.run([args.objcopy, '-O', 'binary', str(out / 'aux_prefetch.elf'), str(out / 'aux_prefetch.bin')],
                   check=True)
    with (out / 'aux_prefetch.asm').open('wb') as stream:
        subprocess.run([args.objdump, '-d', str(out / 'aux_prefetch.elf')], stdout=stream, check=True)
    data = (out / 'aux_prefetch.bin').read_bytes()
    if not 0 < len(data) <= CODE_END - ENTRY:
        raise ValueError('aux prefetch image does not fit its code window')
    digest = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
    sources = ['aux_prefetch.s', 'aux_prefetch.ld', 'build_aux_prefetch.py']
    manifest = dict(schema=1, target='PIX-DT295 aux prefetch FR', stage='diagnostic-unverified',
                    deployable=False, unit='0x017', entry=f'{ENTRY:#010x}', stage_area='0x000a0000', mailbox='0x000a3c00',
                    ring_base=f'{RING & 0x7fffffff:#010x}', ring_size=f'{RING_SIZE:#x}', record_bytes=192,
                    tools={name: subprocess.check_output([tool, '--version'], text=True).splitlines()[0]
                           for name, tool in [('as', args.assembler), ('ld', args.linker),
                                              ('objcopy', args.objcopy), ('objdump', args.objdump)]},
                    sources={name: digest(ROOT / name) for name in sources},
                    binary=dict(file='aux_prefetch.bin', bytes=len(data), sha256=digest(out / 'aux_prefetch.bin')))
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(manifest, indent=2))


if __name__ == '__main__':
    main()
