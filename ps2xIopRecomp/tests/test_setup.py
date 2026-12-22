"""Strict setup must never invoke the compatibility runner or modify media."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

CLI = Path(__file__).resolve().parents[1] / "offline.py"


class SetupTests(unittest.TestCase):
    def test_missing_disc(self):
        with tempfile.TemporaryDirectory() as folder:
            rom = Path(folder) / "rom"
            rom.write_bytes(b"untouched")
            result = subprocess.run([sys.executable, CLI, "inventory", rom, rom.with_name("absent")],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("select a readable disc", result.stderr)
            self.assertEqual(list(rom.parent.iterdir()), [rom])
            self.assertEqual(rom.read_bytes(), b"untouched")
