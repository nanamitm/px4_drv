# SPDX-License-Identifier: GPL-2.0-only
"""Check the committed source-built PIX-DT295 bundles against their sources. No hardware is opened.

The DTP3, DTP4 and DTP5 bundles are generated with the FR30 toolchain and committed so that Windows builds do not
need that toolchain. This check fails when a firmware source changed without regenerating the
bundle, or when the bundle no longer matches the manifests recorded at generation time.
DTP5 (direct-fr-prefetch, experimental) adds the auxiliary-core prefetch image as a fourth section.
"""
from pathlib import Path
import hashlib
import json
import struct

root = Path(__file__).resolve().parents[1]
firmware = root / 'pkg/DriverHost_PX4/firmware'
sources = root / 'experimental/dt295-firmware'
for backend, magic, raw_ts in (('direct-fr', 'DTP3', False), ('source-fr', 'DTP4', True),
                               ('direct-prefetch', 'DTP5', False)):
    stem = f'dt295-{backend}'
    record = json.loads((firmware / f'{stem}.json').read_text(encoding='utf-8'))
    bundle = (firmware / f'{stem}.bin').read_bytes()
    digest = hashlib.sha256(bundle).hexdigest()
    staged = magic == 'DTP5'
    count = 4 if staged else 3
    if len(bundle) < 4 + 4 * count or record['format'] != magic or bundle[:4] != magic.encode('ascii'):
        raise SystemExit(f'{stem}.bin must be a {magic} bundle')
    if record['bundle'] != dict(file=f'{stem}.bin', bytes=len(bundle), sha256=digest):
        raise SystemExit(f'{stem}.bin differs from {stem}.json')
    manifest = record['direct']
    sizes = struct.unpack_from(f'>{count}I', bundle, 4)
    offset = 4 + 4 * count
    expected = [manifest['binary'], manifest['bootstrap'], manifest['hook']]
    limits = [0xfa0, 0x60, 8]
    if staged:
        # 補助コアのイメージは0x000a1000から、メールボックスの手前の0x000a3000まで。
        aux = record['aux']
        expected.append(dict(size=aux['binary']['bytes'], sha256=aux['binary']['sha256']))
        limits.append(0x2000)
    for key, limit, size, section_record in zip(('binary', 'bootstrap', 'hook', 'aux'), limits, sizes, expected):
        section = bundle[offset:offset + size]
        if not 0 < size <= limit or size != section_record['size'] or len(section) != size or \
                hashlib.sha256(section).hexdigest() != section_record['sha256']:
            raise SystemExit(f'{stem} section differs from its manifest: {key}')
        offset += size
    if offset != len(bundle):
        raise SystemExit(f'{magic} section sizes do not cover the bundle')
    files = manifest['sources']
    if ('direct_pump.c' not in files or ('bulk_pump.c' in files) != raw_ts
            or manifest['entry'] != '0x000e1060' or manifest.get('features', []) != (['staged'] if staged else [])):
        raise SystemExit(f'{stem} has the wrong main-CPU build configuration')
    files = dict(files)
    if staged:
        if (aux.get('target') != 'PIX-DT295 aux prefetch FR' or aux.get('entry') != '0x000a1000'
                or aux.get('mailbox') != '0x000a3c00' or aux.get('stage_area') != '0x000a0000'
                or aux.get('ring_base') != '0x0138ec00' or aux.get('ring_size') != '0x600000'):
            raise SystemExit(f'{stem} has the wrong auxiliary-core build configuration')
        files.update(aux['sources'])
    for name, sha in files.items():
        if hashlib.sha256((sources / name).read_bytes()).hexdigest() != sha:
            raise SystemExit(f'Firmware source changed; regenerate {stem}.bin: {name}')
    print(f'PASS DT295 {backend} bundle {digest} matches its sources and manifest.')
