"""Test-only MIPS bootstrap. The first two images are copied and relocated by
guest instructions. LOADCORE owns the entire remaining list and every link."""
from guest import irx
from irx import words


def i(op, rs, rt, imm):
    return op << 26 | rs << 21 | rt << 16 | (imm & 65535)


def r(fn, rd, rs, rt=0, shift=0):
    return rs << 21 | rt << 16 | rd << 11 | shift << 6 | fn


def constant(reg, value):
    return [i(15, 0, reg, value >> 16), i(13, reg, reg, value)]


def load_guest(module, index):
    # s0 is the text address, s1 points at the boot parameters.
    # The file pointer comes from the guest's module list.
    code = [i(35, 17, 8, 28), 0, i(35, 8, 8, 4*index), r(33, 9, 16),
            i(9, 8, 8, module.load), i(9, 16, 10, module.initialized),
            i(35, 8, 11, 0), i(9, 8, 8, 4), i(43, 9, 11, 0),
            i(9, 9, 9, 4), i(5, 9, 10, -5), 0]
    if module.memory > module.initialized:
        code += [i(9, 16, 10, module.memory), i(43, 9, 0, 0), i(9, 9, 9, 4),
                 i(5, 9, 10, -3), 0]
    # Unroll the two verified REL lists into a guest loader. No patched
    # words or addresses are computed by the host.
    code += [r(2, 12, 0, 16, 2)]
    for pos, kind in module.rel.items():
        if kind == 5:
            high = pos
            continue
        if kind == 6:
            code += [i(37, 16, 8, high), i(33, 16, 9, pos), r(0, 8, 0, 8, 16),
                     r(33, 8, 8, 9), r(33, 8, 8, 16), i(41, 16, 8, pos),
                     r(3, 9, 0, 8, 15), i(9, 9, 9, 1), r(2, 9, 0, 9, 1),
                     i(41, 16, 9, high)]
        else:
            code += [i(35, 16, 8, pos), 0, r(33, 8, 8, 12 if kind == 4 else 16),
                     i(43, 16, 8, pos)]
    # ModuleInfo at text - 0x30. Read name and version via relocated module ID.
    mod_id = words(module.source.data, 116)[0]
    code += [i(35, 16, 8, mod_id), i(37, 16, 9, mod_id+4),
             i(43, 16, 8, -44), i(41, 16, 9, -40)]
    code += constant(28, module.gp) + [r(33, 28, 28, 16), i(9, 16, 25, module.entry),
              i(43, 16, 25, -32), i(43, 16, 28, -28), i(43, 16, 16, -24)]
    for j, n in enumerate((module.text, module.initialized-module.text, module.memory-module.initialized)):
        code += [i(9, 0, 8, n), i(43, 16, 8, -20 + 4*j)]
    return code


def bootstrap(sysmem, loadcore):
    code = load_guest(sysmem, 0)
    code += [i(43, 17, 16, 12), i(15, 0, 4, 32), r(9, 31, 25), 0, i(9, 2, 16, 48)]
    code += load_guest(loadcore, 1)
    code += [r(8, 0, 25), r(33, 4, 17)]
    return irx(code)


def client():
    # Preserve the caller's RA. Record the observable flag results on this
    # client's stack so the fixture can verify them at the real return.
    code = [i(9, 29, 29, -48), i(43, 29, 31, 44)]
    calls = []
    for index, arg in enumerate((0, 0, 0x20, 0, 0x400)):
        code.append(i(9, 0, 4, arg))
        calls.append(len(code))
        code.extend([0, 0, i(43, 29, 2, 16+4*index)])
    code.extend([i(35, 29, 31, 44), i(9, 0, 2, 0), r(8, 0, 31), i(9, 29, 29, 48)])
    code.extend([0x41e00000, 0, 0x101, 0x6d666973, 0x00006e61])
    for pc, ordinal in zip(calls, (5, 21, 22, 23, 24), strict=True):
        code[pc] = 0x0c000000 | len(code)
        code.extend([r(8, 0, 31), i(9, 0, 0, ordinal)])
    code.extend([0, 0])
    return irx(code, [(pc * 4, 4) for pc in calls])
