#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check unit_path.py against a fake PIX-DT295 register space.

偽の機器は0xBCのバンク窓、ユニット0x016のリセット語、フィーダーの応答、EPのリセットの
完了だけを模す。開始と復元の手順、前像の照合、復元の網羅を確かめるもので、
レジスターの意味や実機での動作を確かめるものではない。
"""
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import build_unit_feeder  # noqa: E402
import ts_ring  # noqa: E402
import unit_path as up  # noqa: E402

WRITE_BANK, READ_BANK = 0xea3d8, 0xe9ebc
STOCK_BANK = 0x00f00000
ACKS = {up.UNIT + offset for offset, _, restore in up.UNIT_SETUP if not restore and offset != 4}
FEEDER = bytes(range(64))
HELD_CLOCK = bytes.fromhex('0d8f7ff3')


def timeout():
    # Windowsの121 (ERROR_SEM_TIMEOUT) と同じ形の例外。
    return OSError(None, 'pipe timeout', None, 121)


class Fake:
    def __init__(self):
        self.memory = {}
        self.writes = []
        self.bulk_data = []
        self.running = False
        self.ep_stuck = False
        self.cold = up.COLD_UNIT
        self.held = False
        for address, value in ((WRITE_BANK, STOCK_BANK), (READ_BANK, STOCK_BANK), (up.BYTE_ENABLE, 0xf),
                               (up.EP_DMA, 0x00000002), (up.EP_CTRL, 0x00ff6000), (up.CHANNEL_CLOCK, 0x10),
                               (up.CHANNEL_RESET, 0x00010000), (up.UNIT + 0x404, 0x00040000)):
            self.set(address, value)
        for address, value in ((0xf1010c, 1), (0xf10130, 0x2000), (0xf10128, 0x0001)):
            self.set(address, value, 2)
        # ユニットの設定の前像は、戻したかどうかが分かるように番地ごとに違う値にする。
        for offset, _, _ in up.UNIT_SETUP:
            self.set(up.UNIT + offset, 0x5a000000 | offset)
        for index in range(0, up.RAM_SIZE, 4):
            self.set(up.RAM + index, 0xa5000000 | index)
        self.initial = dict(self.memory)

    def set(self, address, value, size=4):
        for index, byte in enumerate(value.to_bytes(size, 'big')):
            self.memory[address + index] = byte

    def value(self, address, size=4):
        return int.from_bytes(bytes(self.memory.get(address + i, 0) for i in range(size)), 'big')

    def resolve(self, address, writing):
        if 0x80000 <= address < 0xa0000:
            return self.value(WRITE_BANK if writing else READ_BANK) + address - 0x80000
        return address

    def __call__(self, address, data, selector=0):
        if isinstance(data, int):
            target = self.resolve(address, False)
            out = bytearray()
            for offset in range(0, data, 4):
                word = target + offset
                size = min(4, data - offset)
                if word == up.ALIVE and self.running:
                    self.set(word, self.value(word) + 1)
                if word == up.EP_CTRL and not self.ep_stuck:
                    self.set(word, self.value(word) & ~1)
                if up.UNIT <= word < up.UNIT + 8:
                    # 実機の Rev.01 では、保持 (+4 に 0xffffffff) の間 +4 が 0d8f7ff3 と読める。
                    state = self.cold[:4] + (HELD_CLOCK if self.held else self.cold[4:])
                    out += state[word - up.UNIT:word - up.UNIT + size]
                    continue
                out += self.value(word, size).to_bytes(size, 'big')
            return bytes(out)
        target = self.resolve(address, True)
        self.writes.append((target, bytes(data)))
        for index, byte in enumerate(data):
            self.memory[target + index] = byte
        if len(data) == 4:
            value = int.from_bytes(data, 'big')
            if target == up.UNIT:
                self.running = value == 0
            elif target == up.UNIT + 4:
                self.held = value == 0xffffffff
            elif target == up.GO and value == 0 and self.running:
                self.set(up.STOPPED, 1)
        return b''

    def bulk(self, size):
        if self.bulk_data:
            return self.bulk_data.pop(0)
        raise timeout()


class UnitPathTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.evidence = Path(self.directory.name)
        self.fake = Fake()
        self.path = up.UnitPath(self.fake, FEEDER, ts_ring.RING, ts_ring.RING_SIZE, self.evidence)

    def tearDown(self):
        self.directory.cleanup()

    def changed(self):
        """Addresses whose final value differs from the start, apart from write-only ones."""
        ignore = ACKS | {up.EP_STATUS}
        ignore |= {up.UNIT + i for i in range(8)}
        return sorted({address & ~3 for address, byte in self.fake.memory.items()
                       if self.fake.initial.get(address, 0) != byte and (address & ~3) not in ignore})

    def test_start_opens_the_path_and_restore_puts_everything_back(self):
        self.fake.bulk_data = [b'x' * 512]
        self.path.prepare()
        self.path.start()
        fake = self.fake
        self.assertTrue(fake.value(up.EP_DMA) & 1 << 17)
        self.assertFalse(fake.value(up.EP_DMA) & 1 << 1)
        self.assertEqual(fake.value(up.UNIT + 0x1018), ts_ring.RING & 0x07ffffe0)
        self.assertEqual(fake.value(up.UNIT + 0x1028), ts_ring.RING_SIZE)
        self.assertEqual(fake.value(up.CHANNEL + 4), up.CHANNEL_CONF)
        self.assertEqual(fake.value(up.CHANNEL), 2)
        for address, bit in up.SYSTEM_BITS:
            self.assertTrue(fake.value(address, 2) & bit)
        self.assertEqual(fake.value(up.GO), 1)
        self.assertEqual(bytes(fake.memory[up.UNIT + up.ENTRY + i] for i in range(len(FEEDER))), FEEDER)
        self.assertEqual(self.path.restore(), [])
        self.assertEqual(self.changed(), [])
        self.assertFalse(fake.running)
        report = json.loads((self.evidence / 'unit-path-restore.json').read_text())
        self.assertEqual(report['problems'], [])

    def test_usb_stop_bit_is_never_set(self):
        self.path.prepare()
        self.path.start()
        self.path.restore()
        for address, data in self.fake.writes:
            if address == 0xf1010c:
                self.assertFalse(int.from_bytes(data[:2], 'big') & 0x0008)

    def test_refuses_a_unit_that_is_not_in_its_power_on_state(self):
        self.fake.cold = bytes.fromhex('000200ff00800000')
        with self.assertRaises(ValueError):
            self.path.prepare()
        touched = {address for address, _ in self.fake.writes} - {WRITE_BANK, READ_BANK}
        self.assertEqual(touched, set())

    def test_refuses_an_endpoint_already_in_dma_mode(self):
        self.fake.set(up.EP_DMA, 1 << 17)
        with self.assertRaises(ValueError):
            self.path.prepare()

    def test_feeder_that_does_not_start_is_undone(self):
        self.path.prepare()
        original = self.fake.__call__

        def silent(address, data, selector=0):
            result = original(address, data, selector)
            self.fake.running = False  # コアが動かない機器
            return result

        self.fake.__call__ = silent
        path = up.UnitPath(silent, FEEDER, ts_ring.RING, ts_ring.RING_SIZE, self.evidence)
        path.prepare()
        with self.assertRaisesRegex(OSError, 'did not start'):
            path.start()
        silent.bulk = self.fake.bulk
        self.assertEqual(path.restore(), [])
        self.assertEqual(self.changed(), [])

    def test_restore_continues_past_a_failed_step(self):
        self.path.prepare()
        self.fake.ep_stuck = True
        with self.assertRaisesRegex(OSError, 'EP 0x81 reset'):
            self.path.start()
        problems = self.path.restore()
        self.assertTrue(any(problem.startswith('channel and EP') for problem in problems))
        # EPを戻せなくても、ユニットのRAM、ベクター、設定とシステムのビットは戻す。
        self.assertEqual(bytes(self.fake.memory[up.RAM + i] for i in range(16)),
                         bytes(self.fake.initial[up.RAM + i] for i in range(16)))
        for offset, _, restore in up.UNIT_SETUP:
            if restore:
                self.assertEqual(self.fake.value(up.UNIT + offset), 0x5a000000 | offset)
        for address, _ in up.SYSTEM_BITS:
            self.assertEqual(self.fake.value(address, 2), int.from_bytes(
                bytes(self.fake.initial[address + i] for i in range(2)), 'big'))

    def test_drain_returns_what_the_endpoint_held(self):
        self.fake.bulk_data = [b'a' * 512, b'b' * 100, b'']
        self.assertEqual(self.path.drain(), b'a' * 512 + b'b' * 100)

    def test_marker_is_written_before_go_and_restored(self):
        cpu = up.MARKER | 0x80000000
        for i in range(up.RECORD):
            self.fake.memory[cpu + i] = 0x3c
        path = up.UnitPath(self.fake, FEEDER, ts_ring.RING, ts_ring.RING_SIZE, self.evidence, marker=True)
        path.prepare()
        path.start()
        self.assertEqual(bytes(self.fake.memory[cpu + i] for i in range(up.RECORD)), up.MARKER_RECORD)
        # 目印は go の語より前に書く。
        marker_write = max(i for i, (address, _) in enumerate(self.fake.writes)
                           if 0x80000 <= address < 0xa0000 or address >= cpu and address < cpu + up.RECORD)
        go_write = max(i for i, (address, _) in enumerate(self.fake.writes) if address == up.GO)
        self.assertLess(marker_write, go_write)
        self.assertEqual(path.restore(), [])
        self.assertEqual(bytes(self.fake.memory[cpu + i] for i in range(up.RECORD)), bytes([0x3c]) * up.RECORD)

    def test_ring_bytes_wrap_and_cross_banks(self):
        cpu = ts_ring.RING | 0x80000000
        size = ts_ring.RING_SIZE
        # 128 KiB のバンクの境界をまたぐ位置と、リングの終わりから先頭へ折り返す位置。
        bank_end = 0x20000 - (cpu & 0x1ffff)
        for offset in (bank_end - 4, size - 4, 0):
            for i in range(8):
                self.fake.memory[cpu + (offset + i) % size] = (offset + i) % size & 0xff
        self.assertEqual(self.path.ring_bytes(bank_end - 4, 8), bytes((bank_end - 4 + i) & 0xff for i in range(8)))
        self.assertEqual(self.path.ring_bytes(size - 4, 8), bytes((size - 4 + i) % size & 0xff for i in range(8)))
        self.assertEqual(self.path.ring_bytes(-4, 8), self.path.ring_bytes(size - 4, 8))

    def test_ring_constants_match_the_capture(self):
        self.assertEqual((build_unit_feeder.RING, build_unit_feeder.RING_SIZE), (ts_ring.RING, ts_ring.RING_SIZE))
        source = (ROOT / 'unit_feeder.s').read_text(encoding='utf-8')
        self.assertIn(f'.equ RING_SIZE, {ts_ring.RING_SIZE:#x}', source)

    def test_image_requires_a_feeder_built_for_this_ring(self):
        build = self.evidence / 'build'
        build.mkdir()
        data = bytes(range(10))
        (build / 'unit_feeder.bin').write_bytes(data)
        import hashlib
        manifest = dict(target='PIX-DT295 unit feeder FR', deployable=False, entry='0x000a2d00',
                        ring_base=f'{ts_ring.RING & 0x7fffffff:#010x}', ring_size=f'{ts_ring.RING_SIZE:#x}',
                        binary=dict(file='unit_feeder.bin', bytes=10, sha256=hashlib.sha256(data).hexdigest()))
        (build / 'manifest.json').write_text(json.dumps(manifest))
        self.assertEqual(up.image(build, ts_ring.RING, ts_ring.RING_SIZE), data + bytes(2))
        manifest['ring_size'] = '0x30000'  # 以前のts_ring.pyの192 KiBで作ったイメージは受け付けない
        (build / 'manifest.json').write_text(json.dumps(manifest))
        with self.assertRaises(ValueError):
            up.image(build, ts_ring.RING, ts_ring.RING_SIZE)


if __name__ == '__main__':
    unittest.main()
