"""Guest EE fixture. Enter the selected retail vector for each SIF syscall."""
from struct import pack
from ee import emit, read
from media import ROM, SLIM
from boot import constant, i, r

# Kernel offsets for the two syscall dispatch paths, general exception table
# and SIF1 queue initializer called by kernel startup.
LAYOUT = {ROM: (0x14d00, 0x15100, 0x63b0), SLIM: (0x15500, 0x15900, 0x63a8)}
SET, GET = 0x79, 0x7a
STAT, SEND, CHAIN = 0x76, 0x77, 0x78
BASE = 0x80080000


def call(number, argument):
    return [argument, i(9, 0, 3, number), r(12, 0, 0)]


def move(dest, src):
    return r(45, dest, src)


def submit(id_reg):
    # a1 = count, a0 = descriptor, save the returned transfer ID.
    return [i(9, 0, 5, 1)] + call(SEND, i(9, 19, 4, 32)) + [move(id_reg, 2)]


def packet():
    # s3 points at a 20-byte packet in initially clear RAM. Its descriptor
    # at +32 uses the IOP's own command buffer and ERT | INT_O.
    return [i(15, 0, 19, 0x10), i(9, 0, 8, 20), i(43, 19, 8, 0),
            *constant(9, 0x80000002), i(43, 19, 9, 8),
            i(15, 0, 10, 0x11), i(43, 19, 10, 16),
            i(43, 19, 19, 32), i(43, 19, 16, 36), i(43, 19, 8, 40),
            i(9, 0, 9, 0x44), i(43, 19, 9, 44)]


def caller(init_source):
    def loop(at, op, rs, rt=0, delay=0):
        words.extend([i(op, rs, rt, at - len(words) - 1), delay])

    words = [i(15, 0, 5, 0x11)]  # main buffer at 0x110000
    words += call(SET, i(9, 0, 4, 1))
    words += [i(15, 0, 5, 1)] + call(SET, i(9, 0, 4, 3))  # MSFLG SIFINIT
    words += [i(15, 0, 20, 2)]
    poll = len(words)
    words += call(GET, i(9, 0, 4, 4)) + [r(36, 9, 2, 20)]
    loop(poll, 4, 9, delay=move(17, 2))  # save SMFLG when CMDINIT is set
    words += call(GET, i(9, 0, 4, 2)) + [move(16, 2)]  # save SMCOM
    register_only = len(words)
    words += [i(4, 23, 0, 0), move(30, 23)]
    words += constant(25, 0x80000000 + init_source) + [r(9, 31, 25), 0]
    words += call(CHAIN, i(9, 0, 4, 0))
    words += [i(15, 0, 5, 2)] + call(SET, i(9, 0, 4, 3))  # CMDINIT
    words += packet() + submit(21)

    # Enable DMA, then suspend it after the first tag fetch. Poll the
    # kernel with a live chain and the same ID again after resume.
    words += [i(15, 0, 20, 0xb001), i(35, 20, 8, 0xf520), i(15, 0, 9, 1), r(37, 9, 8, 9),
              i(35, 20, 10, 0xc430), i(9, 0, 12, 1), i(43, 20, 12, 0xe000)]
    wait = len(words)
    words += [i(35, 20, 11, 0xc430)]
    loop(wait, 4, 10, 11)
    words += [i(43, 20, 9, 0xf590)]
    words += call(STAT, move(4, 21)) + [move(22, 2)]
    words += [i(35, 20, 8, 0xf520), i(12, 8, 8, 0xffff), i(43, 20, 8, 0xf590)]
    wait = len(words)
    words += call(STAT, move(4, 21))
    loop(wait, 1, 2, 1)  # bgez v0, wait
    words += [move(23, 2)]  # final status
    wait = len(words)
    words += [i(35, 20, 8, 0xe010), i(12, 8, 8, 0x20)]  # D_STAT, SIF0 completion
    loop(wait, 4, 8)
    words += [i(9, 0, 8, 0x60), i(43, 20, 8, 0xe010)]  # acknowledge both channels
    words += [i(9, 30, 30, -1)]
    command_only = len(words)
    words += [i(4, 30, 0, 0), 0]
    wait = len(words)
    words += call(GET, i(9, 0, 4, 3)) + [i(15, 0, 8, 2), r(36, 8, 2, 8)]
    loop(wait, 5, 8)  # wait for MSFLG CMDINIT to clear
    words += [i(9, 0, 8, 1), i(43, 19, 8, 12)]  # INIT_RPC in the same guest packet
    words += submit(30)
    wait = len(words)
    words += [i(35, 20, 8, 0xe010), i(12, 8, 8, 0x40)]
    loop(wait, 4, 8)
    words += [i(43, 20, 8, 0xe010)]
    for branch in (register_only, command_only):
        words[branch] |= len(words) - branch - 1
    words += [r(8, 0, 0), 0]  # jr zero, observed test exit
    return pack(f"<{len(words)}I", *words)


def boot_test(firmware, identity):
    # RESET dispatches through PRId, then jumps indirectly to the EE path.
    # RDRAM uses a bounded indirect jump table for diagnostic formatting.
    body, entries = [], []
    if identity == SLIM:
        for name, segment, roots, stops in (
                ("RESET", 0xbfc00000, [0, 0x800], {0x89c}),
                ("RDRAM", 0x9fc00000, [0], {0x584, 0x1170, 0x1260, 0x1414, 0x1b68, 0x1fe8, 0x20b4})):
            image = firmware[name]
            base = segment + image.offset
            polls = ()
            if name == "RDRAM":
                polls = (0x1a48, 0x1ac0, 0x1968, 0x1a08)
                roots.extend(read(image.data, 0x2f20 + 4 * n) - base for n in range(0x49))
            body.append(emit(image.data, roots, "run" + name, base, stops, polls))
            entries.append(f"{{rom.subspan({image.offset}, {len(image.data)}), run{name}, {base}u}}")
    body.append(f"""
namespace iop::ee {{
inline std::vector<Program> bootPrograms([[maybe_unused]] std::span<const unsigned char> rom) {{
    return {{{', '.join(entries)}}};
}}
}}
""")
    return "".join(body)


def kernel_test(firmware, identity):
    kernel = firmware["KERNEL"]
    table, exceptions, init_source = LAYOUT[identity]
    roots = [read(kernel.data, table + n * 4) - 0x80000000 for n in (SET, GET, STAT, SEND, CHAIN)]
    roots.extend([init_source, 0x180, read(kernel.data, exceptions + 8 * 4) - 0x80000000])
    client = caller(init_source)
    return (emit(kernel.data, roots) + boot_test(firmware, identity) + emit(client, [0], "runClient", BASE) + f"""
namespace iop::ee {{
inline constexpr Word kernelOffset = {kernel.offset}, kernelSize = {len(kernel.data)};
inline constexpr unsigned char clientBytes[] = {{{','.join(map(str, client))}}};
inline constexpr Program client{{clientBytes, runClient, {BASE}u}};
}}
""")
