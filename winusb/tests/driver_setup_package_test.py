# SPDX-License-Identifier: GPL-2.0-only
import importlib.util
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("package", ROOT / "tools/generate_driver_package.py")
package = importlib.util.module_from_spec(spec)
spec.loader.exec_module(package)


class DriverSetupPackageTest(unittest.TestCase):
    def test_all_catalog_models(self):
        files = list((ROOT / "pkg/inf").glob("*.inf"))
        self.assertEqual(len(files), 24)
        for file in files:
            name, hardware_id, architectures = package.inspect_inf(file)
            self.assertTrue(name)
            self.assertTrue(hardware_id.startswith("USB\\VID_"))
            self.assertTrue(architectures & 2)
        rtl = package.inspect_inf(ROOT / "pkg/inf/RTL2838UHIDIR.inf")
        self.assertEqual(rtl[1], "USB\\VID_0BDA&PID_2838&MI_00")
        self.assertFalse(package.inspect_inf(ROOT / "pkg/inf/CECH-ZD1J.inf")[2] & 1)

    def test_signed_inf_bytes_required(self):
        source = (ROOT / "pkg/inf/PIX-DT295.inf").read_bytes()
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.inf"
            for data in (source.replace(b"\r\n", b"\n"), b"\xef\xbb\xbf" + source):
                path.write_bytes(data)
                with self.assertRaises(ValueError):
                    package.inspect_inf(path)

    def test_ambiguous_hardware_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.inf"
            raw = (ROOT / "pkg/inf/PIX-DT295.inf").read_bytes()
            path.write_bytes(raw + b"\r\nUSB\\VID_06B8&PID_103C\r\n")
            with self.assertRaises(ValueError):
                package.inspect_inf(path)

    def test_unexpected_trust_anchor_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "source"
            source.mkdir()
            for name in ("PIX-DT295.inf", "px4_drv_winusb.cat"):
                (source / name).write_bytes((ROOT / "pkg/inf" / name).read_bytes())
            (source / "px4_drv_winusb.cer").write_bytes(b"different certificate")
            with self.assertRaises(ValueError):
                package.generate(source, Path(directory) / "output")


if __name__ == "__main__":
    unittest.main()
