import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from media import romdir, check_digest


class MediaTests(unittest.TestCase):
    def test_truncated_last_file(self):
        row = struct.Struct("<10sHI").pack
        data = row(b"RESET", 0, 0) + row(b"ROMDIR", 0, 80) + row(b"EXTINFO", 0, 0)
        data += row(b"TEST", 0, 4) + bytes(16)
        with self.assertRaisesRegex(ValueError, "extent"):
            romdir(data)
        self.assertEqual(romdir(data + bytes(4))["TEST"], (80, 4))

    def test_changed_digest(self):
        with self.assertRaisesRegex(ValueError, "digest"):
            check_digest(b"edited", "0" * 64)

    def test_select_only_whole_known_images(self):
        empty = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
        choices = ("0" * 64, empty)
        self.assertEqual(check_digest(b"", *choices), empty)
        with self.assertRaisesRegex(ValueError, "digest"):
            check_digest(b"edited", *choices)
