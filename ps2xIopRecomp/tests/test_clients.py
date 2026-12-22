import sys
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from irx import parse
from clients import exercise


class Clients(unittest.TestCase):
    def test_disc_client_uses_guest_cdvdman(self):
        from clients import disc_client
        module = parse(disc_client())
        calls = {lib.name.rstrip(b"\0"): set(lib.slots) for lib in module.libraries}
        self.assertEqual(calls, {b"cdvdman": {4, 6, 8, 11}})
        self.assertGreaterEqual(module.memory, 0x1904)

    def test_dma_client_imports_guest_interrupt_handlers(self):
        from clients import dma_client
        module = parse(dma_client())
        calls = {lib.name.rstrip(b"\0"): set(lib.slots) for lib in module.libraries}
        self.assertEqual(calls, {b"intrman": {4, 6}})

    def test_uses_guest_heap_and_device_calls(self):
        module = parse(exercise())
        calls = {l.name.rstrip(b"\0"):set(l.slots) for l in module.libraries}
        self.assertTrue({4,5,6}.issubset(calls[b"ioman"]))
        self.assertTrue({4,5,6,7,8}.issubset(calls[b"heaplib"]))
        self.assertTrue({4,6}.issubset(calls[b"modload"]))

    def test_irq_producer_and_consumer(self):
        module = parse(exercise())
        calls = {l.name.rstrip(b"\0"):set(l.slots) for l in module.libraries}
        self.assertTrue({7,8,9}.issubset(calls[b"thsemap"]))
        self.assertTrue({6,10,11}.issubset(calls[b"thevent"]))
        self.assertTrue({6,8}.issubset(calls[b"thmsgbx"]))
        self.assertTrue({24,25,27,35}.issubset(calls[b"thbase"]))

    def test_client_requests_real_thread_exports(self):
        module = parse(exercise())
        lib = next(l for l in module.libraries if l.name == b"thbase\0\0")
        self.assertTrue(lib.imports)
        self.assertTrue({4, 6, 14, 16, 33}.issubset(lib.slots))
        self.assertGreaterEqual(module.memory-module.initialized, 512)
