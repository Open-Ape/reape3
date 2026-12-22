"""Offline native EE code for verified firmware and test clients."""
from struct import unpack_from
from media import require


def read(data, pc):
    require(0 <= pc <= len(data) - 4 and not pc % 4, "EE code extent")
    return unpack_from("<I", data, pc)[0]


def target(pc, word):
    return pc + 4 + 4 * (((word & 65535) ^ 32768) - 32768)


def control(word):
    return word >> 26 in (1, 2, 3, 4, 5, 6, 7, 20, 21) or (not word >> 26 and word & 63 in (8, 9))


ERET = 0x42000018


def exception_transfer(word):
    return word == ERET or word & 0xfc00003f == 12  # SYSCALL


def reachable(data, roots, base=0x80000000, stops=()):
    """Offsets within an image. Untranslated continuations fail at dispatch."""
    todo = list(roots)
    seen, slots = set(), set()
    while todo:
        pc = todo.pop()
        if pc in seen or pc in stops:
            continue
        word = read(data, pc)
        seen.add(pc)
        op = word >> 26
        if word == ERET:
            continue
        if not control(word):
            todo.append(pc + 4)
            continue
        slot = read(data, pc + 4)
        require(not control(slot) and not exception_transfer(slot),
                "unsupported EE control transfer in delay slot")
        slots.add(pc + 4)
        if op == 2:
            # Nonreturning tail destinations need their own declared root.
            continue
        if op == 3:
            dest = ((base + pc + 4) & 0xf0000000) | (word & 0x3ffffff) * 4
            todo.append(dest - base)
        elif op:
            todo.append(target(pc, word))
        if op == 4 and word >> 21 & 31 == word >> 16 & 31:
            continue
        if op or word & 63 == 9:
            todo.append(pc + 8)
    return seen | slots


def lower(pc, word, polls=()):
    op, rs, rt = word >> 26, word >> 21 & 31, word >> 16 & 31
    rd, shift, fn = word >> 11 & 31, word >> 6 & 31, word & 63
    a, b = f"m.read({rs})", f"m.read({rt})"
    imm = word & 65535
    disp = f"{((imm ^ 32768) - 32768) & 0xffffffff}u"
    if not word:
        return ""
    if not op and fn == 12:
        return "return m.syscall();"
    if word == ERET:
        return "return m.eret();"
    if word == 0x42000002:
        return "m.tlbwi();"
    if op == 16 and rs == 0 and rd in (9, 12, 13, 14, 15) and not word & 0x7ff:
        return f"m.write({rt}, extend(s.cop[{rd}]));"
    if op == 16 and rs == 4 and rd in (0, 2, 3, 5, 6, 9, 10, 11, 12, 14, 16) and not word & 0x7ff:
        if rd == 11:
            return f"s.cop[11] = Word({b}); s.cop[13] &= ~0x8000u;"
        return f"s.cop[{rd}] = Word({b});"
    if op == 28 and fn == 40 and shift == 16:  # POR, both 64-bit lanes
        return (f"m.write({rd}, {a} | {b}); s.upper[{rd}] = s.upper[{rs}] | s.upper[{rt}];"
                if rd else "")
    if not op and fn == 15:
        return ""  # SYNC, previous operations already visible on the single-owner bus
    if not op and fn in (8, 9):
        link = f" m.write({rd}, extend(s.pc + 8));" if fn == 9 else ""
        return f"m.branch(true, Word({a}));" + link
    if not op and fn in (0, 2):
        return f"m.write({rd}, extend(Word({b}) {'>>' if fn else '<<'} {shift}));"
    if not op and fn == 3:
        return f"m.write({rd}, extend(Word(std::int32_t({b}) >> {shift})));"
    if not op and fn == 56:
        return f"m.write({rd}, {b} << {shift});"
    if not op and fn in (60, 62, 63):
        value = {60: f"{b} << {shift+32}", 62: f"{b} >> {shift+32}",
                 63: f"Scalar(std::int64_t({b}) >> {shift+32})"}[fn]
        return f"m.write({rd}, {value});"
    if not op and fn in (10, 11):
        return f"if ({'!' if fn == 10 else ''}{b}) m.write({rd}, {a});"
    if not op and fn == 13:
        return 'throw std::runtime_error("EE kernel BREAK");'
    if not op and fn == 24:
        return f"m.multiply({rd}, Word({a}), Word({b}));"
    if not op and fn == 27:
        return f"m.divideUnsigned(Word({a}), Word({b}));"
    if op in (0, 28) and fn == 26:
        return f"m.divide(Word({a}), Word({b}), {'true' if op else 'false'});"
    if op == 28 and fn == 18:
        return f"m.write({rd}, s.lo1);"
    if not op and fn in (16, 18):
        return f"m.write({rd}, s.{'hi' if fn == 16 else 'lo'});"
    if not op and fn in (33, 35, 36, 37, 42, 43, 45):
        value = {33: f"extend(Word({a} + {b}))", 35: f"extend(Word({a} - {b}))",
                 36: f"{a} & {b}", 37: f"{a} | {b}", 42: f"std::int64_t({a}) < std::int64_t({b})",
                 43: f"{a} < {b}", 45: f"{a} + {b}"}[fn]
        return f"m.write({rd}, {value});"
    if op in (2, 3):
        dest = 4 * (word & 0x3ffffff)
        link = "m.write(31, extend(s.pc + 8)); " if op == 3 else ""
        return link + f"m.branch(true, ((s.pc + 4) & 0xf0000000u) | {dest}u);"
    if op in (4, 5, 6, 7, 20, 21) or (op == 1 and rt in (0, 1, 2, 3)):
        if pc - 20 in polls:
            a = f"m.pollOperand({rs})"
        cond = {1: f"std::int64_t({a}) {'>=' if rt & 1 else '<'} 0", 4: f"{a} == {b}", 5: f"{a} != {b}",
                6: f"std::int64_t({a}) <= 0", 7: f"std::int64_t({a}) > 0"}[op & 15]
        likely = op in (20, 21) or (op == 1 and rt >= 2)
        distance = (target(pc, word) - pc) & 0xffffffff
        return f"m.branch({cond}, s.pc + {distance}u, {str(likely).lower()});"
    if op in (9, 10, 11, 12, 13, 15):
        value = {9: f"extend(Word({a}) + {disp})", 10: f"std::int64_t({a}) < std::int32_t({disp})",
                 11: f"{a} < extend({disp})",
                 12: f"{a} & {imm}u", 13: f"{a} | {imm}u", 15: f"extend({imm << 16}u)"}[op]
        return f"m.write({rt}, {value});"
    address = f"Word({a}) + {disp}"
    if pc in polls:
        return f"m.pollWord(bus, {address}, {rt});"
    if op in (30, 31):
        return f"m.quad({address}, {rt}, {'true' if op == 31 else 'false'});"
    if op in (32, 33):
        bits = 8 if op == 32 else 16
        return f"m.write({rt}, Scalar(std::int{bits}_t(m.load<{bits//8}>(bus, {address}))));"
    if op == 57:
        return ('if (!(s.cop[12] & 0x20000000u)) throw std::runtime_error("EE COP1 disabled"); '
                f"m.store<4>(bus, {address}, s.fpr[{rt}]);")
    if op in (35, 36, 37, 55):
        size = {35: 4, 36: 1, 37: 2, 55: 8}[op]
        return f"m.write({rt}, m.load<{size}>(bus, {address}));"
    if op in (40, 41, 43, 63):
        size = {40: 1, 41: 2, 43: 4, 63: 8}[op]
        return f"m.store<{size}>(bus, {address}, {b});"
    raise ValueError(f"unsupported EE kernel operation at +{pc:x}")


def emit(data, roots, name="execute", base=0x80000000, stops=(), polls=()):
    # The slim profile and authored tests supply explicit offsets. Check for a
    # word load, four NOPs and a non-likely BLTZ to that same load.
    for pc in polls:
        load, branch = read(data, pc), read(data, pc + 20)
        reg = load >> 16 & 31
        require(load >> 26 == 35 and reg and not any(data[pc + 4:pc + 20]) and
                branch >> 16 == (1 << 10 | reg << 5) and target(pc + 20, branch) == pc,
                "invalid EE sign poll")
    cases = []
    for pc in sorted(reachable(data, roots, base, stops)):
        word = read(data, pc)
        body = lower(pc, word, polls)
        # BREAK can guard division in an annulled slot. If taken it stops the test.
        if not exception_transfer(word) and word & 0xfc00003f != 13:
            body += " return s.pc + 4;"
        cases.append(f"case {pc}u: {body}")
    return '\n'.join(['#include "ee.hpp"', 'namespace iop::ee {',
                      f'inline Word {name}(Cpu& m, [[maybe_unused]] Bus& bus) {{', '    auto& s = m.state;',
                      f'    switch (s.pc - {base}u) {{', *cases,
                      '    default: throw std::runtime_error("untranslated EE PC");',
                      '    }', '}', '}', ''])
