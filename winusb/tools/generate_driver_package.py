#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate the installer's model table and embedded, already-signed package.

The MSBuild target verifies the CAT before invoking this script. INF bytes must
remain unchanged: normalizing them here would invalidate the existing catalog.
"""
import argparse
import hashlib
import json
import re
from pathlib import Path

ROOT_HASH = "80dcd1c9d67938ebef2457229c24e71a82b3121a682e62bf2c98459af64c365d"


def inspect_inf(path):
    raw = path.read_bytes()
    if raw.startswith((b"\xef\xbb\xbf", b"\xff\xfe", b"\xfe\xff")):
        raise ValueError(f"BOM in {path.name}")
    if b"\n" in raw.replace(b"\r\n", b"") or b"\r" in raw.replace(b"\r\n", b""):
        raise ValueError(f"INF must retain catalog-signed CRLF bytes: {path.name}")
    text = raw.decode("ascii")
    ids = set(re.findall(r"USB\\VID_[0-9A-F]{4}&PID_[0-9A-F]{4}(?:&MI_[0-9A-F]{2})?", text, re.I))
    if len(ids) != 1:
        raise ValueError(f"Expected one exact USB hardware ID: {path.name}")
    strings = dict(re.findall(r'^\s*([\w.]+)\s*=\s*"([^"\r\n]*)"\s*$', text, re.M))
    reference = re.search(r"^\s*%([^%]+)%\s*=\s*[^,]+,\s*USB\\", text, re.M | re.I)
    if not reference or reference[1] not in strings:
        raise ValueError(f"Device description missing: {path.name}")
    platforms = 0
    for arch, bit in (("ntx86", 1), ("ntamd64", 2), ("ntarm64", 4)):
        if re.search(r"^\[[^\]\r\n]+\." + arch + r"\]", text, re.M | re.I):
            platforms |= bit
    if not platforms:
        raise ValueError(f"No supported architecture: {path.name}")
    name = strings[reference[1]]
    if path.name == "PX-MLT8PE3.inf":
        name = "PLEX PX-MLT8PE (3チューナー側)"
    elif path.name == "PX-MLT8PE5.inf":
        name = "PLEX PX-MLT8PE (5チューナー側)"
    return name, next(iter(ids)).upper(), platforms


def generate(source, output):
    infs = sorted(source.glob("*.inf"))
    if not infs:
        raise ValueError("No driver INFs")
    files = infs + [source / "px4_drv_winusb.cat", source / "px4_drv_winusb.cer"]
    if hashlib.sha256(files[-1].read_bytes()).hexdigest() != ROOT_HASH:
        raise ValueError("Unexpected driver trust certificate")
    output.mkdir(parents=True, exist_ok=True)
    header = ['// Generated from catalog-verified package; do not edit.', '#pragma once',
              'namespace installer {',
              'struct Payload { unsigned id; const wchar_t* name; const char* sha256; };',
              'struct Model { unsigned payload; const wchar_t* name; const wchar_t* hardware_id; unsigned platforms; };',
              'inline constexpr Payload payloads[] = {']
    rc = ['// Generated; original INF/CAT bytes are embedded without conversion.']
    for i, path in enumerate(files):
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        header.append(f'    {{{1000+i}, L{json.dumps(path.name)}, "{digest}"}},')
        rc.append(f'{1000+i} RCDATA {json.dumps(str(path.resolve()))}')
    header += ['};', f'inline constexpr unsigned catalog_index = {len(infs)};',
               f'inline constexpr unsigned certificate_index = {len(infs)+1};',
               'inline constexpr Model models[] = {']
    for i, path in enumerate(infs):
        name, hwid, platforms = inspect_inf(path)
        header.append(f'    {{{i}, L{json.dumps(name)}, L{json.dumps(hwid)}, {platforms}}},')
    header += ['};', '}']
    (output / "package.hpp").write_text("\n".join(header) + "\n", encoding="utf-8")
    (output / "package.rc").write_text("\n".join(rc) + "\n", encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    generate(args.source, args.output)
