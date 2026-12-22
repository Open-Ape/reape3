"""Private build guardrails, with no selected firmware or game files."""
import sys
import unittest
from dataclasses import replace
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from private import audit, generate, retail_names
from irx import parse
from guest import irx


class MapTests(unittest.TestCase):
    def test_rom_and_updated_loader_have_distinct_objects_and_the_same_role(self):
        loaders = [parse(replace(irx([0]), group=group, name="LOADCORE"))
                   for group in ("rom", "update")]
        with TemporaryDirectory() as folder:
            files = generate(Path(folder), loaders, "key", retail_names(loaders), "rom")
            self.assertEqual([file.stem for file in files], ["LOADCORE", "UPD_LOADCORE"])
            for file in files:
                self.assertIn('"LOADCORE"', file.read_text())

    def test_unexpected_object_invalidates_proof(self):
        listing = " 0001:0001 name 1400 f machine.obj\n 0001:0002 std 1402 f MSVCRT:startup.obj\n"
        audit(listing, {"machine.obj"})
        for obj in ("iop_rpc.obj", "extra.obj", "unlisted:support.obj"):
            with self.assertRaises(ValueError):
                audit(listing + " 0001:0003 other 1404 f " + obj + "\n", {"machine.obj"})
