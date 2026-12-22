"""Direct C++ bodies. Every covered guest PC is an independent resume point."""
from irx import words


def lower(word, fix=False):
    op, r, t = word >> 26, word >> 21 & 31, word >> 16 & 31
    d, shift, fn = word >> 11 & 31, word >> 6 & 31, word & 63
    a, b = f"m.cpu.r[{r}]", f"m.cpu.r[{t}]"
    u = "(m.operand & 65535u)" if fix else f"{word & 65535}u"
    s = f"sx16({u})"

    def write(reg, expr):
        return f"m.write({reg}, {expr});"

    if op == 0 and fn in (8, 9):
        return f"m.branch(true, {a}, {d if fn == 9 else 0});"
    if op in (2, 3):
        index = "(m.operand & 0x3ffffffu)" if fix else f"{word & 0x3ffffff}u"
        return f"m.branch(true, ((m.cpu.pc + 4) & 0xf0000000u) | ({index} << 2), {31 if op == 3 else 0});"
    if op == 1 and t in (0, 1, 16, 17):
        cond = ">=" if t & 1 else "<"
        return f"m.branch(signed32({a}) {cond} 0, m.cpu.pc + 4 + ({s} << 2), {31 if t & 16 else 0});"
    if op in (4, 5, 6, 7):
        cond = {4: f"{a} == {b}", 5: f"{a} != {b}", 6: f"signed32({a}) <= 0",
                7: f"signed32({a}) > 0"}[op]
        return f"m.branch({cond}, m.cpu.pc + 4 + ({s} << 2));"
    if not op:
        if fn in (0, 2, 3, 4, 6, 7):
            count = f"({a} & 31)" if fn & 4 else shift
            if fn & 3 == 3:
                return write(d, f"Word(signed32({b}) >> {count})")
            return write(d, f"{b} {'>>' if fn & 2 else '<<'} {count}")
        if fn in (16, 18):
            return write(d, "m.cpu.hi" if fn == 16 else "m.cpu.lo")
        if fn in (17, 19):
            return ("m.cpu.hi" if fn == 17 else "m.cpu.lo") + f" = {a};"
        if fn in (24, 25, 26, 27):
            method = "multiply" if fn < 26 else "divide"
            return f"m.{method}({a}, {b}, {'false' if fn & 1 else 'true'});"
        if fn in (32, 34):
            return f"m.checked({d}, {a}, {b}, {'true' if fn == 34 else 'false'});"
        exprs = {33: f"{a} + {b}", 35: f"{a} - {b}", 36: f"{a} & {b}",
                 37: f"{a} | {b}", 38: f"{a} ^ {b}", 39: f"~({a} | {b})",
                 42: f"signed32({a}) < signed32({b})", 43: f"{a} < {b}"}
        if fn in exprs:
            return write(d, exprs[fn])
    if op == 8:
        return f"m.checked({t}, {a}, {s}, false);"
    if 9 <= op <= 15:
        return write(t, {9: f"{a} + {s}", 10: f"signed32({a}) < signed32({s})",
                         11: f"{a} < {s}", 12: f"{a} & {u}", 13: f"{a} | {u}",
                         14: f"{a} ^ {u}", 15: f"{u} << 16"}[op])
    if not op and fn in (12, 13):
        return f"m.fault({fn - 4}, 0);"
    if word == 0x42000010:
        return "m.rfe();"
    if op == 16 and r in (0, 4):
        return f"m.queue({t}, m.cpu.cop[{d}]);" if r == 0 else f"m.mtc0({d}, {b});"
    if op in (17, 18, 19):
        return f"m.coprocessorFault({op-16});"
    if op == 63:
        return "m.fault(10, 0);"
    addr = f"{a} + {s}"
    if op in (32, 33, 35, 36, 37):
        size = {0: 1, 1: 2, 3: 4}[op & 3]
        return f"m.load({t}, {addr}, {size}, {'true' if op < 35 else 'false'});"
    if op in (40, 41, 43):
        return f"m.store({addr}, {b}, {op - 39});"
    if op in (34, 38):
        return f"m.mergeLoad({t}, {addr}, {'true' if op == 34 else 'false'});"
    if op in (42, 46):
        return f"m.mergeStore({addr}, {b}, {'true' if op == 42 else 'false'});"
    raise ValueError("unsupported operation")


def emit(module, name, key):
    data = module.payload
    entries, patches, symbols, metadata = [], [], [], []
    hidden, jumps = set(), set()
    kinds = {2: "pointer", 4: "jump", 5: "upper", 6: "lower"}
    locations = list(module.rel)
    for i, (pos, kind) in enumerate(module.rel.items()):
        low = locations[i+1] if kind == 5 else 0
        patches.append(f"{{{pos}, Fix::{kinds[kind]}, {low}}}")
    for lib in module.libraries:
        identity = int.from_bytes(lib.name, "little")
        start = lib.offset + 20
        hidden.update(range(lib.offset, start, 4))
        metadata.extend([str(lib.offset+4), str(lib.offset+8)])
        for index, value in enumerate(lib.slots):
            if lib.imports:
                pc, ordinal, table = start+8*index, value, 0
                jumps.add(pc)
            else:
                pc, ordinal, table = value, index, start+4*index
                hidden.add(table)
            symbols.append(f"{{{identity}ull, {lib.version}, {ordinal}, {pc}, {table}, {lib.offset}, "
                           + ("true}" if lib.imports else "false}"))
        end = start + len(lib.slots) * (8 if lib.imports else 4)
        hidden.add(end)
        if lib.imports:
            hidden.add(end+4)
    for pc in range(0, module.code, 4):
        if pc in hidden or (module.executable is not None and pc not in module.executable):
            entries.append("nullptr")
            continue
        word, = words(data, pc)
        if pc in jumps:
            body = lower(2 << 26, True)
        else:
            try:
                body = lower(word, pc in module.rel)
            except ValueError:
                raise ValueError(f"{name} unsupported operation at +{pc:x}") from None
        entries.append("[](Machine& m) { " + body + " }")
    lines = ['#include "machine.hpp"', 'namespace iop {']
    def table(kind, suffix, seq):
        if not seq:
            return "{}"
        label = f"{name}_{suffix}"
        lines.append(f"static constexpr {kind} {label}[] = {{")
        lines.extend("    " + element + "," for element in seq)
        lines.append("};")
        return label
    authored = module.source.group == "test"
    source = [f"{x}u" for x in words(data, 0, len(data)//4)] if authored else []
    guest_name = module.source.name if module.source.group == "update" else name
    fields = [f'"{key}"', table("Entry", "entries", entries), f'"{guest_name}"',
              str(module.entry), str(len(data)//4), table("Patch", "patches", patches),
              table("Symbol", "symbols", symbols), table("Word", "metadata", metadata),
              table("Word", "fixture", source)]
    lines.append(f'extern const Image {name}{{' + ', '.join(fields) + '};')
    return '\n'.join([*lines, '}', ''])
