#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run unit_feeder.s in the limited FR model with a modelled reader 2 and engine.

読み出し器2とエンジンは、開始の書き込みを受けた時点で完了する最小の模型で、
転送の内容、所要時間、バスの競合は再現しない。合格はフィーダーの順序と折り返しの
確認であり、ユニット0x016の上で動くことを示すものではない。
--binaryにGNU asで作ったunit_feeder.binを渡すと、限定アセンブラーの結果と
バイト単位で一致することも確認する。
"""
import argparse
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fr_asm import assemble  # noqa: E402
from fr_model import Machine  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
ENTRY = 0x000a2d00
RING_SIZE = 0x600000
GO, SENT, STOPPED, ALIVE = 0x000a3f00, 0x000a3f40, 0x000a3f80, 0x000a3fc0
RING_WRITE, RING_READ = 0x01902028, 0x0190202c
RD2_BASE, RD2_START, RD2_END, RD2_LEN, RD2_GO = 0x1018, 0x1048, 0x1038, 0x1078, 0x1068
MARKER, RING_BASE = 0x0198ec00, 0x0138ec00
BUF2_WRITE, BUF2_READ = 0x00010058, 0x00010068
ENG_LEN, ENG_CMD = 0x2004, 0x2000
BINARY = None


class Unit(Machine):
    """FR model plus the two blocks the feeder starts; each finishes at once."""

    def __init__(self, code, write=0, read=0, go=1):
        self.mmio = {0x1000: bytearray(0x100), 0x2000: bytearray(0x10), 0x10000: bytearray(0x100),
                     0x000a3f00: bytearray(0x100), RING_WRITE: bytearray(8)}
        super().__init__({ENTRY: code}, self.mmio)
        self.reads = []
        self.sends = []
        self.bases = []
        self.on_sent = None  # 送出数を書いた時点で呼ぶ。ホストの途中の書き込みを模す。
        self.poke(RING_WRITE, write)
        self.poke(RING_READ, read)
        self.poke(GO, go)
        self.poke(BUF2_WRITE, 0x00001234)

    def poke(self, address, value):
        for base, data in self.mmio.items():
            if base <= address < base + len(data):
                data[address - base:address - base + 4] = value.to_bytes(4, 'big')
                return
        raise KeyError(hex(address))

    def peek(self, address):
        return self.load(address, 4)

    def store(self, address, value, size=4):
        super().store(address, value, size)
        if address == RD2_GO:
            if value != 0x01000000:
                raise AssertionError(f'unexpected reader 2 command {value:#x}')
            self.reads.append((self.peek(RD2_START), self.peek(RD2_END), self.peek(RD2_LEN)))
            self.bases.append(self.peek(RD2_BASE))
            self.poke(RD2_GO, 0)
        elif address == ENG_CMD:
            if value != 0x0d000041:
                raise AssertionError(f'unexpected engine command {value:#x}')
            self.sends.append((self.peek(BUF2_READ), self.peek(ENG_LEN)))
            self.poke(ENG_CMD, 0)
        elif address == SENT and self.on_sent:
            self.on_sent(value)
        elif address not in (RD2_BASE, RD2_START, RD2_END, RD2_LEN, BUF2_READ, ENG_LEN, RING_READ,
                             SENT, STOPPED, ALIVE):
            raise AssertionError(f'feeder wrote an unexpected address {address:#x}')

    def go(self, steps=20000):
        try:
            self.run(ENTRY, steps)
        except AssertionError as error:
            # フィーダーは止まらずに周回するため、命令数の上限で打ち切る。
            if str(error) != 'finite instruction budget exceeded':
                raise
        return self


def code(defines=None):
    source = (ROOT / 'unit_feeder.s').read_text(encoding='utf-8')
    data, _ = assemble(source, ENTRY, defines)
    return data


def marker_code():
    return code(dict(MARKER_BASE=MARKER, RING_BASE=RING_BASE))


class FeederTests(unittest.TestCase):
    def test_sends_each_whole_record_in_order(self):
        unit = Unit(code(), write=3 * 192).go()
        self.assertEqual(unit.reads, [(0, 192, 192), (192, 384, 192), (384, 576, 192)])
        # エンジンは読み出し器2の格納先の先頭から、長さ - 1 = 191で送る。
        self.assertEqual(unit.sends, [(0x1234, 191)] * 3)
        self.assertEqual(unit.peek(RING_READ), 576)
        self.assertEqual(unit.peek(SENT), 3)
        self.assertGreater(unit.peek(ALIVE), 3)

    def test_waits_for_a_whole_record(self):
        unit = Unit(code(), write=191).go()
        self.assertEqual(unit.reads, [])
        self.assertEqual(unit.peek(RING_READ), 0)

    def test_wraps_at_the_ring_end(self):
        unit = Unit(code(), write=192, read=RING_SIZE - 192).go()
        self.assertEqual(unit.reads, [(RING_SIZE - 192, 0, 192), (0, 192, 192)])
        self.assertEqual(unit.peek(RING_READ), 192)
        self.assertEqual(unit.peek(SENT), 2)

    def test_stopped_feeder_answers_and_sends_nothing(self):
        unit = Unit(code(), write=4 * 192, go=0).go()
        self.assertEqual(unit.reads, [])
        self.assertEqual(unit.peek(STOPPED), 1)
        self.assertEqual(unit.peek(RING_READ), 0)

    def test_new_generation_starts_at_the_host_read_offset(self):
        unit = Unit(code(), write=2 * 192)

        def host(sent):
            # 2件目の後に、ホストが読み出し位置を設定し直して新しい世代を書く。
            if sent == 2 and unit.peek(GO) == 1:
                unit.poke(RING_READ, 10 * 192)
                unit.poke(RING_WRITE, 11 * 192)
                unit.poke(GO, 2)

        unit.on_sent = host
        unit.go()
        self.assertEqual(unit.reads, [(0, 192, 192), (192, 384, 192), (10 * 192, 11 * 192, 192)])
        self.assertEqual(unit.peek(SENT), 1)
        self.assertEqual(unit.peek(RING_READ), 11 * 192)

    def test_same_generation_keeps_its_own_offset(self):
        unit = Unit(code(), write=3 * 192)

        def host(sent):
            # 世代を変えずに読み出し位置だけが変わっても、フィーダーは自分の位置で続ける。
            if sent == 1:
                unit.poke(RING_READ, 100 * 192)

        unit.on_sent = host
        unit.go()
        self.assertEqual([start for start, _, _ in unit.reads], [0, 192, 384])
        self.assertEqual(unit.peek(SENT), 3)

    def test_marker_build_sends_the_marker_first_and_restores_the_base(self):
        unit = Unit(marker_code(), write=2 * 192)
        unit.poke(RD2_BASE, RING_BASE)
        unit.go()
        # 目印は読み出し器2の基点を目印の位置へ移して 1 件、その後は基点をリングへ戻して通常どおり。
        self.assertEqual(unit.reads, [(0, 192, 192), (0, 192, 192), (192, 384, 192)])
        self.assertEqual(unit.bases, [MARKER, RING_BASE, RING_BASE])
        self.assertEqual(len(unit.sends), 3)
        self.assertEqual(unit.peek(RD2_BASE), RING_BASE)
        # 目印はリングの送出数に数えない。
        self.assertEqual(unit.peek(SENT), 2)
        self.assertEqual(unit.peek(RING_READ), 384)

    def test_marker_build_waits_for_go_and_keeps_the_heartbeat(self):
        unit = Unit(marker_code(), write=2 * 192, go=0).go()
        self.assertEqual(unit.reads, [])
        self.assertGreater(unit.peek(ALIVE), 10)

    def test_default_build_has_no_marker(self):
        self.assertNotEqual(code(), marker_code())
        unit = Unit(code(), write=192).go()
        self.assertEqual(unit.bases, [0])

    def test_fits_before_the_mailbox(self):
        self.assertLessEqual(ENTRY + len(code()), GO)
        self.assertLessEqual(ENTRY + len(marker_code()), GO)

    def test_matches_the_gnu_build(self):
        # デコレーターは引数の解析より前に評価されるため、実行時に判定する。
        if BINARY is None:
            self.skipTest('pass --binary with a GNU as build')
        self.assertEqual(BINARY.read_bytes(), code())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, help='unit_feeder.bin from build_unit_feeder.py')
    args, remaining = parser.parse_known_args()
    BINARY = args.binary
    unittest.main(argv=[sys.argv[0]] + remaining)
