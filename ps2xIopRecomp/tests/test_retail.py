import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from media import Source
from retail import raw


class RawText(unittest.TestCase):
    def test_indirect_edge_needs_an_explicit_root(self):
        source = Source("rom", "probe", 0, struct.pack("<4I", 0x03e00008, 0, 42, 0))
        self.assertEqual(raw(source, [0], 16).executable, {0, 4})
        self.assertEqual(raw(source, [0, 12], 16).executable, {0, 4, 12})
        with self.assertRaises(ValueError):
            raw(source, [16], 16)
