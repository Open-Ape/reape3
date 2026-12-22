import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from irx import tables, resolves


class Tables(unittest.TestCase):
    def test_elf_extents(self):
        from dataclasses import replace
        from guest import irx
        from irx import parse
        module = irx([0x2402002a])
        for length in (0, 51, 115, 159, len(module.data)-1):
            with self.assertRaises(ValueError):
                parse(replace(module, data=module.data[:length]))
        oversized = bytearray(module.data)
        struct.pack_into("<I", oversized, 104, 0xffffffff)
        with self.assertRaises(ValueError):
            parse(replace(module, data=bytes(oversized)))

    def test_bad_relocation_pairs(self):
        from guest import irx
        from irx import parse
        for rel in [[(0, 5)], [(0, 6)], [(0, 5), (0, 6)], [(0, 7)], [(4, 2)]]:
            with self.assertRaises(ValueError):
                parse(irx([0x3c020001], rel))

    def test_relocated_zero_is_first_export(self):
        buf = struct.pack("<IIHH8sII", 0x41c00000, 0, 0x101, 0, b"resident", 0, 0)
        lib, = tables(buf, {20: 2}, 4)
        self.assertTrue(resolves(lib, b"resident", 0x101, 0))
        self.assertFalse(resolves(lib, b"resident", 0x101, 1))
        self.assertFalse(resolves(lib, b"resident", 0x102, 0))

    def test_missing_import_terminator(self):
        buf = struct.pack("<IIHH8sII", 0x41e00000, 0, 0x101, 0, b"client", 0x03e00008, 0x24000004)
        with self.assertRaises(ValueError):
            tables(buf, {}, len(buf))
