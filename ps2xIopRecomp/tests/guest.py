"""Small independently authored, relocatable ELF/IOP inputs."""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from emit import emit
from irx import parse
from media import Source


def irx(code, rel=(), bss=0, entry=0):
    text = struct.pack(f"<{len(code)}I", *code)
    t = 160
    records = b"".join(struct.pack("<II", *record) for record in rel)
    sh = t + len(text) + len(records)
    buf = bytearray(sh + 6*40)
    buf[:7] = b"\x7fELF\1\1\1"
    struct.pack_into("<HH5I6H", buf, 16, 0xff80, 8, 1, entry, 52, sh, 0, 52, 32, 2, 40, 6, 5)
    struct.pack_into("<8I", buf, 52, 0x70000080, 116, 0, 0, 33, 0, 4, 4)
    struct.pack_into("<8I", buf, 84, 1, t, 0, 0, len(text), len(text)+bss, 7, 16)
    struct.pack_into("<6IH7s", buf, 116, 0xffffffff, entry, 0, len(text), 0, bss, 0x101, b"sample")
    buf[t:sh] = text + records
    struct.pack_into("<10I", buf, sh+40, 0, 0x70000080, 0, 0, 116, 33, 0, 0, 4, 0)
    struct.pack_into("<10I", buf, sh+80, 0, 1, 6, 0, t, len(text), 0, 0, 4, 0)
    struct.pack_into("<10I", buf, sh+120, 0, 9, 0, 0, t+len(text), len(records), 4, 2, 4, 8)
    struct.pack_into("<10I", buf, sh+160, 0, 2, 0, 0, sh, 0, 5, 0, 4, 16)
    struct.pack_into("<10I", buf, sh+200, 0, 3, 0, 0, sh, 0, 0, 0, 1, 0)
    return Source("test", "sample", 0, bytes(buf))


if __name__ == "__main__":
    import ee
    # Save and reload a 64-bit link, annul a store, then write MSFLG in the return slot.
    program = struct.pack("<10I", 0xffbffff8, 0xdfa3fff8, 0x2404ffff, 0x3c08b000,
                          0x3508f220, 0x54000001, 0xad040000, 0x3c090001, 0x03e00008, 0xad090000)
    # LQ / SQ, byte and halfword lanes, then signed remainder and conditional move.
    program += struct.pack("<11I", 0x78020100, 0x7c020110, 0x9003011f, 0x9404011c,
                           0xa0030111, 0xa4040112, 0x00a6001a, 0x00003810,
                           0x00e0400a, 0x03e00008, 0)
    # A syscall and a minimal exception handler that advances EPC and returns.
    program = program.ljust(0x80, b"\0") + struct.pack("<3I", 0x0000000c, 0x03e00008, 0)
    program = program.ljust(0x180, b"\0") + struct.pack(
        "<5I", 0x40037000, 0x24630004, 0x40837000, 0x0000000f, 0x42000018)
    # POR v1,a0,a1, SRA a2,a1,1, SLTI a3,a2,0, DSLL t0,a0,4, TLBWI
    program = program.ljust(0x200, b"\0") + struct.pack(
        "<7I", 0x70851c28, 0x00053043, 0x28c70000, 0x00044138, 0x42000002, 0x03e00008, 0)
    # Authored return with an unmapped word load in the slot.
    program = program.ljust(0x240, b"\0") + struct.pack("<2I", 0x03e00008, 0x8c850000)
    # Synthetic sign poll on t2. Clear it in the slot, then copy to t4.
    program = program.ljust(0x280, b"\0") + struct.pack(
        "<10I", 0x8d6a0000, 0, 0, 0, 0, 0x0540fffa, 0x240a0000, 0x01406025, 0x03e00008, 0)
    scalar = ee.emit(program, [0, 40, 0x80, 0x180, 0x200, 0x240, 0x280], polls={0x280}) + """
namespace iop::ee {
static constexpr unsigned char bytes[] = {""" + ",".join(map(str, program)) + """};
extern const Program fixture{bytes, execute};
}
"""
    sample = irx([0x2402002a])
    transfer = irx([0x0080f809, 0x24050009, 0])  # jalr a0, set a1 in the delay slot
    probe = irx([0x8c820000, 0])  # lw v0, 0(a0) followed by a load delay slot
    arithmetic = irx([0x24000001, 0x2402fffe, 0x24030003, 0x00430018, 0x00002012, 0x00002810,
                      0x0040001a, 0x00003012, 0x3c078000, 0x2408ffff, 0x00e8001a, 0x00004812])
    branches = irx([0x10000002, 0x2404002a, 0x24040001, 0x14000002, 0x24050003,
                    0x00c03009, 0x24070004, 0x24070006])
    memory = irx([0xac010000, 0xac020004, 0x8c030000, 0x00602021, 0x00602821,
                  0x88060004, 0x98060001, 0, 0xa801000a, 0xb801000d,
                  0x8c030004, 0x24030009, 0x8c070000, 0x8c070004, 0x00e04021, 0])
    traps = irx([0x40027800, 0x14000001, 0x8c030001, 0x42000010, 0x0000000c, 0x0000000d,
                 0x20230001, 0xac010001, 0x48000000, 0xffffffff, 0x8c050000, 0x0000000c])
    caller = irx([0, 0x41e00000, 0, 0x101, 0x74736574, 0, 0x03e00008, 0x24000001, 0, 0])
    provider = irx([0, 0x2402002a, 0x41c00000, 0, 0x101, 0x74736574, 0, 0, 4, 0],
                   [(28, 2), (32, 2)])
    Path(sys.argv[1]).write_text(emit(parse(caller), "caller", "test-v1") +
                                 emit(parse(transfer), "transfer", "test-v1") +
                                 emit(parse(probe), "probe", "test-v1") +
                                 emit(parse(provider), "provider", "test-v1") +
                                 emit(parse(traps), "traps", "test-v1") +
                                 emit(parse(memory), "memory", "test-v1") +
                                 emit(parse(branches), "branches", "test-v1") +
                                 emit(parse(arithmetic), "arithmetic", "test-v1") +
                                 emit(parse(sample), "sample", "test-v1") + scalar)
