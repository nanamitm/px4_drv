#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run aux_prefetch.s in the limited FR model against a modelled ring and mailbox.

リングは 12 塊 (6 KiB) に縮めて折り返しを短い命令数で確かめる。取り込みの書き込み位置は
試験が置く値のままで、取り込みの DMA、バスの競合、主CPUとの同時の書き込みは再現しない。
合格は塊の順序、段の満杯と空、折り返し、世代の切り替え、書き込む番地の範囲の確認であり、
補助コアの上で動くことを示すものではない。--binary に GNU as で作った aux_prefetch.bin を渡すと、
限定アセンブラーの結果とバイト単位で一致することも確かめる (既定の 6 MiB のリングで組む)。
"""
import argparse
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from fr_asm import assemble  # noqa: E402
from fr_model import Machine  # noqa: E402
import build_aux_prefetch  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
ENTRY = 0x000a1000
STAGE, STAGE_END = 0x000a0000, 0x000a1000
SIG, ALIVE, RUN, ACK, HEAD, TAIL = 0x000a3c00, 0x000a3c40, 0x000a3c80, 0x000a3cc0, 0x000a3d00, 0x000a3d40
RING_WRITE, RING_READ = 0x01902028, 0x0190202c
BURST = 512
RING_SIZE = 12 * BURST
RING_CPU = 0x80100000
BINARY = None


def code(defines=None):
    source = (ROOT / 'aux_prefetch.s').read_text(encoding='utf-8')
    data, _ = assemble(source, ENTRY, defines)
    return data


def small_code():
    return code(dict(RING_SIZE=RING_SIZE, RING_CPU=RING_CPU))


class Aux(Machine):
    """FR model with the stage, the mailbox, the capture's offsets and a patterned ring."""

    def __init__(self, image, write=0, read=0, run=0):
        self.ring = bytearray((i * 7 + 3) % 251 for i in range(RING_SIZE))
        self.mmio = {STAGE: bytearray(STAGE_END - STAGE), 0x000a3c00: bytearray(0x200),
                     RING_WRITE: bytearray(8), RING_CPU: self.ring}
        super().__init__({ENTRY: image}, self.mmio)
        self.on_head = None
        self.poke(RING_WRITE, write)
        self.poke(RING_READ, read)
        self.poke(RUN, run)

    def poke(self, address, value):
        for base, data in self.mmio.items():
            if base <= address < base + len(data):
                data[address - base:address - base + 4] = value.to_bytes(4, 'big')
                return
        raise KeyError(hex(address))

    def peek(self, address):
        return self.load(address, 4)

    def slot(self, n):
        return bytes(self.mmio[STAGE][n * BURST:(n + 1) * BURST])

    def burst(self, n):
        return bytes(self.ring[n * BURST:(n + 1) * BURST])

    def store(self, address, value, size=4):
        allowed = STAGE <= address < STAGE_END or address in (SIG, ALIVE, ACK, HEAD, RING_READ)
        if not allowed:
            raise AssertionError(f'prefetch wrote an unexpected address {address:#x}')
        super().store(address, value, size)
        if address == HEAD and self.on_head:
            self.on_head(value)

    def go(self, steps=60000):
        try:
            self.run(ENTRY, steps)
        except AssertionError as error:
            # 先読みは止まらずに周回するため、命令数の上限で打ち切る。
            if str(error) != 'finite instruction budget exceeded':
                raise
        return self


class PrefetchTests(unittest.TestCase):
    def test_idle_writes_its_signature_and_leaves_the_ring_alone(self):
        aux = Aux(small_code(), write=4 * BURST).go()
        self.assertEqual(aux.peek(SIG), 0x50415031)
        self.assertGreater(aux.peek(ALIVE), 3)
        self.assertEqual((aux.peek(ACK), aux.peek(HEAD), aux.peek(RING_READ)), (0, 0, 0))
        self.assertEqual(aux.slot(0), bytes(BURST))

    def test_copies_whole_bursts_in_order(self):
        aux = Aux(small_code(), write=3 * BURST + 100, run=1).go()
        self.assertEqual(aux.peek(ACK), 1)
        self.assertEqual(aux.peek(HEAD), 3)
        # 4 塊目は 100 バイトしかないため写さない。
        self.assertEqual(aux.peek(RING_READ), 3 * BURST)
        self.assertEqual([aux.slot(n) for n in range(3)], [aux.burst(n) for n in range(3)])
        self.assertEqual(aux.slot(3), bytes(BURST))

    def test_stops_when_the_stage_is_full_and_resumes_when_slots_return(self):
        aux = Aux(small_code(), write=10 * BURST, run=1)

        def host(head):
            # 段が満杯になったら、主CPUのポンプが 5 枠を送り終えたことにする。
            if head == 8:
                aux.poke(TAIL, 5)

        aux.on_head = host
        aux.go(120000)
        self.assertEqual(aux.peek(HEAD), 10)
        self.assertEqual(aux.peek(RING_READ), 10 * BURST)
        # 9 塊目と 10 塊目は、空いた枠 0 と 1 へ折り返して入る。
        self.assertEqual(aux.slot(0), aux.burst(8))
        self.assertEqual(aux.slot(1), aux.burst(9))
        self.assertEqual(aux.slot(2), aux.burst(2))

    def test_never_overruns_a_full_stage(self):
        aux = Aux(small_code(), write=11 * BURST, run=1).go(120000)
        self.assertEqual(aux.peek(HEAD), 8)
        self.assertEqual(aux.peek(RING_READ), 8 * BURST)

    def test_wraps_at_the_ring_end(self):
        aux = Aux(small_code(), write=BURST, read=RING_SIZE - BURST, run=1).go()
        self.assertEqual(aux.peek(HEAD), 2)
        self.assertEqual(aux.peek(RING_READ), BURST)
        self.assertEqual(aux.slot(0), aux.burst(11))
        self.assertEqual(aux.slot(1), aux.burst(0))

    def test_new_generation_starts_empty_at_the_host_read_offset(self):
        aux = Aux(small_code(), write=2 * BURST, run=1)

        def host(head):
            # 1 世代目が 2 塊を写した後、ホストが読み出し位置を設定し直して新しい世代を求める。
            if head == 2 and aux.peek(RUN) == 1:
                aux.poke(RING_READ, 4 * BURST)
                aux.poke(RING_WRITE, 6 * BURST)
                aux.poke(TAIL, 0)
                aux.poke(RUN, 2)

        aux.on_head = host
        aux.go(120000)
        self.assertEqual(aux.peek(ACK), 2)
        self.assertEqual(aux.peek(HEAD), 2)
        self.assertEqual(aux.peek(RING_READ), 6 * BURST)
        # 新しい世代は枠 0 から入る。
        self.assertEqual(aux.slot(0), aux.burst(4))
        self.assertEqual(aux.slot(1), aux.burst(5))

    def test_stop_request_is_answered_and_the_ring_left_alone(self):
        aux = Aux(small_code(), write=2 * BURST, run=1)

        def host(head):
            if head == 2:
                aux.poke(RUN, 0)
                aux.poke(RING_WRITE, 5 * BURST)  # 止めた後に溜まった分は写さない

        aux.on_head = host
        aux.go(120000)
        self.assertEqual(aux.peek(ACK), 0)
        self.assertEqual(aux.peek(HEAD), 2)
        self.assertEqual(aux.peek(RING_READ), 2 * BURST)

    def test_fits_its_code_window(self):
        self.assertLessEqual(ENTRY + len(code()), 0x000a3000)

    def test_constants_match_the_build_and_the_capture(self):
        sys.path.insert(0, str(ROOT))
        import ts_ring
        self.assertEqual((build_aux_prefetch.RING, build_aux_prefetch.RING_SIZE), (ts_ring.RING, ts_ring.RING_SIZE))
        self.assertEqual(build_aux_prefetch.ENTRY, ENTRY)
        source = (ROOT / 'aux_prefetch.s').read_text(encoding='utf-8')
        self.assertIn(f'.equ RING_SIZE, {ts_ring.RING_SIZE:#x}', source)
        self.assertIn(f'.equ RING_CPU, {ts_ring.RING:#x}', source)

    def test_matches_the_gnu_build(self):
        # デコレーターは引数の解析より前に評価されるため、実行時に判定する。
        if BINARY is None:
            self.skipTest('pass --binary with a GNU as build')
        expected = code(dict(RING_SIZE=build_aux_prefetch.RING_SIZE, RING_CPU=build_aux_prefetch.RING | 0x80000000))
        self.assertEqual(BINARY.read_bytes(), expected)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, help='aux_prefetch.bin from build_aux_prefetch.py')
    args, remaining = parser.parse_known_args()
    BINARY = args.binary
    unittest.main(argv=[sys.argv[0]] + remaining)
