#!/usr/bin/env python3
"""Check exception and stack evidence from a synthetic Wine AMD64 minidump."""
import io
from pathlib import Path
import runpy
import struct
import unittest


report = runpy.run_path(str(Path(__file__).with_name("xs-fault-report.py")))


def make_dump():
    data = bytearray(2048)
    streams = [(7, 56, 128), (3, 52, 192), (4, 112, 256), (0xfff0, 112, 384), (6, 168, 512)]
    struct.pack_into("<4sIIIIIQ", data, 0, b"MDMP", 0xa793, len(streams), 32, 0, 1000, 0)
    for i, record in enumerate(streams):
        struct.pack_into("<III", data, 32 + 12 * i, *record)
    struct.pack_into("<H", data, 128, 9)
    struct.pack_into("<II20xQII", data, 192, 1, 0x44, 0x5000, 184, 1280)
    for rva, image, name, addr in [(256, 0x10000, r"C:\test\pe.dll", 1100), (384, 0x20000, "/lib/native.so", 1150)]:
        struct.pack_into("<IQI8xI", data, rva, 1, image, 0x1000, addr)
        text = name.encode("utf-16le")
        struct.pack_into("<I", data, addr, len(text))
        data[addr + 4:addr + 4 + len(text)] = text
    struct.pack_into("<I4xI12xQI4xQQ", data, 512, 0x44, 0xc0000005, 0x20444, 2, 1, 0x1234)
    struct.pack_into("<II", data, 672, 256, 768)
    struct.pack_into("<I", data, 816, 0x100001)
    struct.pack_into("<Q", data, 920, 0x5008)
    # A pointer before the exception RSP and two values outside the images.
    struct.pack_into("<23Q", data, 1280, 0x10001, 0x11000, 0x9876, *range(0x10050, 0x10064))
    return data


class DumpTest(unittest.TestCase):
    def setUp(self):
        self.data = make_dump()

    def read(self):
        return report["dump_exception"](io.BytesIO(self.data))

    def test_stack(self):
        result = self.read()
        self.assertEqual(result["location"], dict(native=True, module="native.so", rva="0x444"))
        self.assertEqual((result["thread"], result["access"], result["fault_address"]), ("0x44", "write", "0x1234"))
        self.assertEqual(len(result["stack_candidates"]), 16)
        self.assertEqual(result["stack_candidates"][0], dict(stack_offset="0x10", native=False,
                                                            module="pe.dll", rva="0x50"))

    def test_unknown(self):
        struct.pack_into("<QI", self.data, 536, 0x30000, 1)
        struct.pack_into("<Q", self.data, 920, 0x7000)
        result = self.read()
        self.assertIsNone(result["location"])
        self.assertNotIn("access", result)
        self.assertNotIn("stack_candidates", result)

    def test_no_context(self):
        struct.pack_into("<I", self.data, 816, 0)
        self.assertNotIn("stack_candidates", self.read())

    def test_short(self):
        del self.data[700:]
        with self.assertRaises(ValueError):
            self.read()

    def test_bad_list(self):
        struct.pack_into("<I", self.data, 384, 0xffffffff)
        with self.assertRaises(ValueError):
            self.read()


if __name__ == "__main__":
    unittest.main()
