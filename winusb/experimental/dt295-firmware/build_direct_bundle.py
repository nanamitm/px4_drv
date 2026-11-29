# SPDX-License-Identifier: GPL-2.0-only
"""Package the main-CPU-only DT295 PIF1 build for DriverHost.

With --aux, the staged resident (build.py --direct-usb --staged) and the auxiliary-core prefetch image
(build_aux_prefetch.py) become a DTP5 bundle for the experimental direct-fr-prefetch backend.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct

from boot_contract import inspect_build


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--aux', type=Path,
                        help='build_aux_prefetch.py output; makes a DTP5 bundle from a --staged build')
    parser.add_argument('--provenance', type=Path,
                        help='also write the build manifest and bundle digest as JSON')
    args = parser.parse_args()
    # 段から読む常駐コアはDTP5だけに入れる。DTP3、DTP4へ混ざると補助コアなしで段の番地を読む版になる。
    segments = inspect_build(args.build, ['staged'] if args.aux else [])
    manifest = json.loads((args.build / 'manifest.json').read_text(encoding='utf-8'))
    if 'direct_pump.c' not in manifest['sources'] or segments['binary']['address'] != '0x000e1060':
        parser.error('build.py --direct-usb is required')
    sections = [(args.build / name).read_bytes()
                for name in ('resident.bin', 'bootstrap.bin', 'boot-hook.bin')]
    raw_ts = 'bulk_pump.c' in manifest['sources']
    aux = None
    if args.aux:
        aux = json.loads((args.aux / 'manifest.json').read_text(encoding='utf-8'))
        image = (args.aux / 'aux_prefetch.bin').read_bytes()
        if raw_ts or aux.get('target') != 'PIX-DT295 aux prefetch FR' or aux.get('entry') != '0x000a1000' or \
                aux.get('binary') != dict(file='aux_prefetch.bin', bytes=len(image),
                                          sha256=hashlib.sha256(image).hexdigest()):
            parser.error('--aux requires a 188-byte direct build and a build_aux_prefetch.py output')
        sections.append(image)
    magic = b'DTP5' if aux else b'DTP4' if raw_ts else b'DTP3'
    bundle = magic + struct.pack(f'>{len(sections)}I', *(len(section) for section in sections)) + b''.join(sections)
    digest = hashlib.sha256(bundle).hexdigest()
    with args.output.open('xb') as output:
        output.write(bundle)
    if args.provenance:
        record = dict(format=magic.decode('ascii'), bundle=dict(file=args.output.name, bytes=len(bundle), sha256=digest),
                      direct=manifest)
        if aux:
            record['aux'] = aux
        with args.provenance.open('x', encoding='utf-8', newline='\n') as output:
            output.write(json.dumps(record, indent=2) + '\n')
    print(f'SourceFirmwareSha256={digest}')


if __name__ == '__main__':
    main()
