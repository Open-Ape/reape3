"""Generate only statically reachable raw ROM entries for this pinned revision."""
from irx import Module, words
from media import require
from emit import lower


def raw(source, roots, limit):
    require(0 < limit <= len(source.data) and limit % 4 == 0, "bad raw text extent")
    # Follow direct edges including delay slots. Indirect destinations must
    # be separately identified and admitted at setup.
    todo = [(pc, False) for pc in roots]
    reached = set()
    while todo:
        pc, slot = todo.pop()
        if pc < 0 or pc >= limit or pc % 4 or (pc, slot) in reached:
            continue
        w, = words(source.data, pc)
        try:
            lower(w)
        except ValueError:
            continue  # e.g. EE-only paths in the shared RESET image
        reached.add((pc, slot))
        if slot:
            continue
        op = w >> 26
        if op in (2, 3):
            todo.append((((w & 0x3ffffff) * 4) - 0xfc00000 - source.offset, False))
            if op == 3:
                todo.append((pc+8, False))
        elif 1 <= op <= 7:
            todo.append((pc + 4 + 4 * (((w & 65535) ^ 32768) - 32768), False))
            if w >> 16 != 0x1000:
                todo.append((pc+8, False))
        elif not op and (w & 63) in (8, 9):
            if w & 1:
                todo.append((pc+8, False))
        else:
            todo.append((pc+4, False))
            continue
        todo.append((pc+4, True))
    module = Module(source, b"", 0, 0, 0, 0, limit, limit, limit, limit, (0, 0), {}, [])
    module.executable = {pc for pc, _ in reached}
    require(all(pc in module.executable for pc in roots), "missing raw entry")
    return module


def profile(images, modules):
    rom = {s.name: s for s in images if s.group == "rom"}
    # RESET dispatches by PRId to +2000. IOPBOOT has five table
    # destinations for relocation and an uncached cache-flush continuation.
    from dataclasses import replace
    from boot import bootstrap
    from clients import exercise, copy_probe, dma_client, disc_client
    from irx import parse
    resident = {m.source.name: m for m in modules if m.source.group == "rom"}
    fixture = bootstrap(resident["SYSMEM"], resident["LOADCORE"])
    return [parse(replace(fixture, name="FIXTURE")), parse(replace(exercise(), name="WORKERS")),
            parse(replace(copy_probe(), name="COPYTEST")),
            parse(replace(dma_client(), name="DMATEST")),
            parse(replace(disc_client(), name="DISCTEST")),
            raw(rom["RESET"], [0, 0x180, 0x2000], len(rom["RESET"].data)),
            raw(rom["IOPBOOT"], [0, 0xb48, 0xb68, 0xb7c, 0xbb0, 0xc0c, 0xef0], 0x1120),
            *(m for m in modules if m.source.group == "rom" and m.source.name in
              """SYSMEM LOADCORE EXCEPMAN INTRMANP INTRMANI SSBUSC DMACMAN
               TIMEMANP TIMEMANI SYSCLIB HEAPLIB EECONF THREADMAN VBLANK IOMAN
               MODLOAD ROMDRV STDIO SIFMAN IGREETING SIFCMD ADDDRV REBOOT LOADFILE
               CDVDMAN CDVDFSV SIFINIT FILEIO SECRMAN EESYNC SIO2MAN MCMAN UDNL""".split()),
            *(m for m in modules if m.source.group == "update")]


def vectors(excepman):
    # The installer substitutes the exception table displacement in two loads.
    from dataclasses import replace
    from struct import pack_into
    text = bytearray(excepman.payload[0x5a0:0x618])
    for pc in (0x28, 0x68):
        require(words(text, pc)[0] >> 26 == 35, "unexpected vector operand")
        pack_into("<H", text, pc, 0x440)
    return replace(excepman, source=replace(excepman.source, data=bytes(text)),
                   code=len(text), initialized=len(text), load=0, rel={}, libraries=[])
