"""Audit a private SCUS runner and fill only empty slots using offline EE codegen.

Run 'symbols' in the matching decomp checkout. The JSON, generated C++ and
ranges are private build products. See tools/ee_resume.md for build steps.
"""
import argparse
import collections
import filecmp
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile

# Offsets of .text and .ctors through .sdata are specific to this verified ELF.
SHA1 = "475f5225b1be4890e114063ece0578baa3dce89d"
BASE, END = 0x100000, 0x628258
ROOT = Path(__file__).resolve().parents[1] / "ps2xRuntime"
RUNNER = ROOT / "src/runner"


def symbols(assembly, output):
    names = {}
    with assembly.open() as lines:
        for line in lines:
            if line.startswith("glabel "):
                name = line.split()[1]
                first = next(line for line in lines if "/*" in line)
                pc = int(first.split()[2], 16)
                if pc in names or not BASE <= pc < END or pc % 4:
                    raise ValueError(f"invalid function start {name} at {pc:#x}")
                names[pc] = name
    if not names:
        raise ValueError("no glabels in assembly")
    output.write_text(json.dumps(names))
    print(f"{len(names)} function boundaries")


def entries():
    source = (RUNNER / "register_functions.cpp").read_text()
    end = int(re.search(r"FunctionTableEnd = 0x(\w+)u;", source)[1], 16)
    slots = int(re.search(r"FunctionTableSlotCount = (\d+)u;", source)[1])
    if f"FunctionTableBase = 0x{BASE:x}u;" not in source or BASE + 4 * slots != end:
        raise ValueError("unexpected dense table bounds")
    table = {}
    # Apply assignments in initializer order, including previously recovered
    # families. Do not infer registrations from comments or filenames.
    for line in source.split("GeneratedFunctionTableInitializer() {", 1)[1].splitlines():
        line = line.strip()
        if line.startswith("g_ps2RecompiledFunctionTable["):
            slot, name = re.fullmatch(r"\w+\[(.+?)\] = (\w+);.*", line).groups()
            if slot.isdecimal():
                pc = BASE + 4 * int(slot)
            else:
                pc = int(re.fullmatch(r"\(0x(\w+)u-0x100000u\)/4u", slot)[1], 16)
            table[pc] = name
        elif line.startswith('#include "'):
            include = ROOT / "include" / line.split('"')[1]
            for row in include.read_text().splitlines():
                if row.startswith("AE3_"):
                    kind, pc, name = re.match(r"(AE3_\w+)\(0x(\w+)u(?:,\s*(\w+))?", row).groups()
                    if kind == "AE3_REALLOC_ENTRY":
                        name = re.search(r"#define AE3_REALLOC_ENTRY.* = (\w+);", source)[1]
                    if not name:
                        raise ValueError(f"unknown registration in {include.name}")
                    table[int(pc, 16)] = name
    if any(pc % 4 or not BASE <= pc < END for pc in table):
        raise ValueError("registration outside verified text")
    # Recovered includes can extend past the last original table entry.
    # Change both exported constants and the backing array before *any*
    # initializer runs. A larger lookup limit alone would still corrupt memory.
    overflow = sorted(pc for pc in table if pc >= end)
    print("out-of-bounds assignments:", [hex(pc) for pc in overflow])
    size = (END - BASE) // 4
    for old, new in ((f"FunctionTableEnd = 0x{end:x}u", f"FunctionTableEnd = 0x{END:x}u"),
                     (f"FunctionTableSlotCount = {slots}u", f"FunctionTableSlotCount = {size}u"),
                     (f"FunctionTable[{slots}u] = {{}}", f"FunctionTable[{size}u] = {{}}")):
        if source.count(old) != 1:
            raise ValueError(f"unexpected table declaration: {old}")
        source = source.replace(old, new)
    return table, source, overflow


def verify_sources(table, words):
    owners = collections.defaultdict(set)
    for pc, name in table.items():
        owners[name].add(pc)
    folders = [RUNNER, *RUNNER.parent.glob("recovered-*")]
    for folder in folders:
        for path in folder.glob("*_0x*.cpp"):
            if path.stem not in owners:
                continue
            code = path.read_bytes()
            start = int(path.stem.rsplit("_0x", 1)[1], 16)
            if b"void " + path.stem.encode() + b"(" not in code:
                raise ValueError(f"missing definition for {path.stem}")
            if b"throw std::runtime_error(\"Unhandled" in code:
                raise ValueError(f"unsupported instruction in {path.stem}")
            for pc, value in re.findall(rb"// 0x(\w+): 0x(\w+)\s", code):
                address = int(pc, 16)
                if (not BASE <= address < END or address % 4 or
                        words[(address - BASE) // 4] != int(value, 16)):
                    raise ValueError(f"ELF mismatch in {path.stem} at {pc.decode()}")
            labels = set(re.findall(rb"^label_([0-9a-f]+):", code, re.M))
            cases = re.findall(rb"case 0x([0-9a-f]+)u: goto label_(\w+);", code.split(b"default:", 1)[0])
            valid = {int(x, 16) for x, y in cases if x == y and y in labels}
            missing = owners.pop(path.stem) - valid - {start}
            if missing:
                raise ValueError(f"{path.stem} cannot resume {min(missing):#x}")
    if owners:
        raise ValueError(f"missing generated source for {next(iter(owners))}")


def targets(words, data, starts):
    edges = collections.defaultdict(list)
    edges["functions"].extend(starts)
    delays = set()
    for index, word in enumerate(words):
        pc = BASE + index * 4
        op, rt = word >> 26, (word >> 16) & 31
        regimm = op == 1 and rt in (0, 1, 2, 3, 16, 17, 18, 19)
        cop = op in (16, 17, 18) and (word >> 21) & 31 == 8
        if op in (2, 3):
            dest = (word & 0x3ffffff) << 2
            if dest:
                edges["jal" if op == 3 else "j"].append(dest)
            else:
                # A weak, unlinked symbol is not guest code. Never map PC zero.
                print(f"external null transfer at {pc:#x}")
            if op == 3:
                edges["jal returns"].append(pc + 8)
        elif word & 0xfc00003f in (8, 9):
            if word & 63 == 9:
                edges["jalr returns"].append(pc + 8)
        elif op in (4, 5, 6, 7, 20, 21, 22, 23) or regimm or cop:
            offset = ((word & 0xffff) ^ 0x8000) - 0x8000
            edges["branches"].append(pc + 4 + offset * 4)
            if regimm and rt >= 16:
                edges["link returns"].append(pc + 8)
        else:
            if word & 0xfc00003f == 12:
                edges["syscall resumes"].append(pc + 4)
            continue
        delays.add(pc + 4)
    # A conservative superset of function pointers, vtables and jump tables.
    # Never rely on a minimum table length or on a function prologue pattern.
    edges["data candidates"].extend(value for (value,) in struct.iter_unpack("<I", data)
                                    if BASE <= value < END and not value % 4)
    return edges, delays


def ranges(missing, known, delays):
    for start in sorted(missing):
        # A range can start on a delay instruction as an independent entry.
        # A range containing the preceding branch must also include its slot.
        end = start + 4
        while end in delays or end not in known:
            if end >= END:
                raise ValueError(f"no successor for {start:#x}")
            end += 4
        yield start, end


def registration(source, starts):
    # One translation unit gives the two initializers a defined order.
    index = [source, "\n"]
    for start in starts:
        index.append(f"void resume_{start}(uint8_t*, R5900Context*, PS2Runtime*);\n")
    index.append("namespace {\nstruct ResumeEntries {\n    ResumeEntries() {\n")
    for start in starts:
        index.append(f"        g_ps2RecompiledFunctionTable[{(start - BASE) // 4}] = resume_{start};\n")
    index.append("    }\n};\nconst ResumeEntries resumeEntries;\n}\n")
    return "".join(index)


def check_bounds(path):
    table, source, overflow = entries()
    if not path.is_file():
        if overflow:
            raise ValueError("unsafe original registry, generate the private sources per tools/ee_resume.md")
        return
    actual = path.read_text()
    extra = [int(x) for x in re.findall(r"^void resume_(\d+)\(", actual, re.M)]
    if (sorted(set(extra)) != extra or any(pc % 4 or not BASE <= pc < END or pc in table for pc in extra)
            or actual != registration(source, extra)):
        raise ValueError("stale or invalid registry, regenerate per tools/ee_resume.md")
    print(f"{len(table) + len(extra)} bounded static entries")


def emit(compiler, out, blocks, words, source):
    out.mkdir(parents=True, exist_ok=True)
    if any(out.glob("resume_*.cpp")) or (out / "registration.cpp").exists():
        raise ValueError("use a fresh output directory")
    with tempfile.TemporaryDirectory(dir=out) as temp:
        part = Path(temp) / "ranges.txt"
        for i in range(0, len(blocks), 512):
            batch = blocks[i:i + 512]
            with part.open("w") as f:
                for start, end in batch:
                    body = words[(start - BASE) // 4:(end - BASE) // 4]
                    print(f"{start:x} {end:x}", *(f"{word:x}" for word in body), file=f)
            dest = out / f"resume_{i // 512:03}.cpp"
            subprocess.run([compiler, part, dest], check=True)
            actual = re.findall(r"^void resume_(\d+)\([^;\n]*\{", dest.read_text(), re.M)  # definitions, not declarations
            if list(map(int, actual)) != [start for start, _ in batch]:
                raise ValueError(f"incomplete generated batch {dest.name}")
    (out / "registration.cpp").write_text(registration(source, [start for start, _ in blocks]))


def verify(compiler, out, blocks, words, source):
    with tempfile.TemporaryDirectory() as temp:
        fresh = Path(temp)
        emit(compiler, fresh, blocks, words, source)
        names = {x.name for x in fresh.glob("*.cpp")}
        if names != {x.name for x in out.glob("*.cpp")}:
            raise ValueError("unexpected or missing generated files")
        for name in sorted(names):
            if not filecmp.cmp(fresh / name, out / name, shallow=False):
                raise ValueError(f"stale generated file: {name}")
        print(f"{len(names)} generated files match")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    export = commands.add_parser("symbols")
    export.add_argument("assembly", type=Path)
    export.add_argument("output", type=Path)
    bounds = commands.add_parser("bounds")
    bounds.add_argument("registry", type=Path)
    for action in ("audit", "generate", "verify"):
        cmd = commands.add_parser(action)
        cmd.add_argument("elf", type=Path)
        cmd.add_argument("symbols", type=Path)
        if action != "audit":
            cmd.add_argument("compiler", type=Path)
            cmd.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.action == "symbols":
        symbols(args.assembly, args.output)
        return
    if args.action == "bounds":
        check_bounds(args.registry)
        return

    elf = args.elf.read_bytes()
    if hashlib.sha1(elf).hexdigest() != SHA1:
        raise ValueError("unexpected SCUS executable")
    words = [w for w, in struct.iter_unpack("<I", elf[0x1000:0x529258])]
    starts = {int(pc): name for pc, name in json.loads(args.symbols.read_text()).items()}
    if not starts or any(pc % 4 or not BASE <= pc < END for pc in starts):
        raise ValueError("invalid function boundary list")
    table, source, overflow = entries()
    verify_sources(table, words)
    edges, delays = targets(words, elf[0x52f660:0x62d600], starts)
    required = set()
    for kind, addresses in edges.items():
        unique = set(addresses)
        print(f"{kind}: {len(addresses)} references, {len(unique)} unique, {len(unique - table.keys())} absent")
        required.update(unique)
    missing = required - table.keys()
    if any(pc % 4 or not BASE <= pc < END for pc in missing):
        raise ValueError("a target lies outside the dense table")
    print(f"{len(table)} verified slots, {len(required)} required addresses, {len(missing)} missing")
    if args.action == "audit":
        raise SystemExit(int(bool(missing or overflow)))
    blocks = list(ranges(missing, table.keys() | missing, delays))
    operation = emit if args.action == "generate" else verify
    operation(args.compiler.resolve(), args.output, blocks, words, source)
    print(f"{len(blocks)} additional static entries, {len(table) + len(blocks)} total")


if __name__ == "__main__":
    main()
