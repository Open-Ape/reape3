import unittest
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from irx import parse
from boot import client


class Boot(unittest.TestCase):
    def test_client_calls_through_relocated_stubs(self):
        mod = parse(client())
        self.assertEqual([(lib.name, lib.slots) for lib in mod.libraries],
                         [(b"sifman\0\0", (5, 21, 22, 23, 24))])
        self.assertEqual(list(mod.rel.values()), [4] * 5)
