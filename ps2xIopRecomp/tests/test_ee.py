import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ee import emit, reachable


class KernelCode(unittest.TestCase):
    def test_poll_requires_a_word_and_plain_sign_back_edge(self):
        # Authored LW t2,0(t3), gap, BLTZ t2, delay, return.
        words = [0x8d6a0000, 0, 0, 0, 0, 0x0540fffa, 0, 0x03e00008, 0]

        def translate(items):
            return emit(struct.pack("<9I", *items), [0], polls={0})

        translate(words)
        for index, replacement in [(0, 0x916a0000), (3, 0x014a5021), (5, 0x0542fffa),
                                   (5, 0x0560fffa), (5, 0x0540fffb)]:
            with self.assertRaisesRegex(ValueError, "poll"):
                translate(words[:index] + [replacement] + words[index + 1:])

    def test_rom_call_uses_virtual_segment_and_image_origin(self):
        # Call the local return stub in another segment from the RAM kernel.
        base = 0x9fc01000
        jal = 3 << 26 | ((base + 16) & 0xfffffff) >> 2
        code = struct.pack("<6I", jal, 0, 0x44000000, 0, 0x03e00008, 0)
        self.assertEqual(reachable(code, [0], base, stops={8}), {0, 4, 16, 20})
        self.assertIn("case 16u:", emit(code, [0], base=base, stops={8}))
        with self.assertRaisesRegex(ValueError, "unsupported"):
            emit(code, [0], base=base)
        with self.assertRaisesRegex(ValueError, "delay slot"):
            reachable(code[:4] * 2, [0], base, stops={4, 8})

    def test_rom_jump_across_segment_boundary(self):
        code = struct.pack("<5I", 3 << 26 | 2, 0, 0, 0x03e00008, 0)
        self.assertEqual(reachable(code, [0], 0x8ffffffc, stops={8}), {0, 4, 12, 16})

    def test_return_ends_at_delay_slot(self):
        code = struct.pack("<4I", 0x03e00008, 0x24020009, 0, 0)
        self.assertEqual(reachable(code, [0]), {0, 4})
        with self.assertRaisesRegex(ValueError, "extent"):
            reachable(code[:4], [0])

    def test_indirect_call_preserves_continuation_and_checked_slot(self):
        code = struct.pack("<4I", 0x0320f809, 0, 0x03e00008, 0)
        self.assertEqual(reachable(code, [0]), {0, 4, 8, 12})
        emit(code, [0])
        with self.assertRaisesRegex(ValueError, "delay slot"):
            reachable(code[:4] * 2, [0])
        with self.assertRaisesRegex(ValueError, "unsupported"):
            emit(code[:-4] + struct.pack("<I", 0x44000000), [0])

    def test_likely_break_guard_has_two_successors(self):
        # bnel v0,zero,+2 / nop / break / jr ra / nop
        code = struct.pack("<5I", 0x54400002, 0, 0x0000000d, 0x03e00008, 0)
        self.assertEqual(reachable(code, [0]), {0, 4, 8, 12, 16})
        emit(code, [0])

    def test_exception_return_has_no_delay_slot(self):
        self.assertEqual(reachable(struct.pack("<I", 0x42000018), [0]), {0})
        with self.assertRaisesRegex(ValueError, "delay slot"):
            reachable(struct.pack("<2I", 0x03e00008, 0x0000000c), [0])

    def test_annulled_break_slot_is_translatable(self):
        emit(struct.pack("<4I", 0x54000001, 0x0000000d, 0x03e00008, 0), [0])
