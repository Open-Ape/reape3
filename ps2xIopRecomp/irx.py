"""Checked ELF32/IOP module inventory. No guest linking happens here."""
from dataclasses import dataclass
from struct import unpack_from
from media import SLIM, Source, require


def words(buf, pos, n=1):
    require(0 <= pos <= len(buf) - n * 4, "truncated word")
    return unpack_from(f"<{n}I", buf, pos)


@dataclass(frozen=True)
class Library:
    name: bytes
    version: int
    flags: int
    offset: int
    imports: bool
    slots: tuple[int, ...]


def tables(buf, rel, text):
    result = []
    for pos in range(0, len(buf) - 3, 4):
        magic, = words(buf, pos)
        if magic not in (0x41e00000, 0x41c00000):
            continue
        _, link, abi = words(buf, pos, 3)
        name = buf[pos+12:pos+20]
        require(not link and len(name) == 8 and name[0], "bad library header")
        imports = magic == 0x41e00000
        slots = []
        p = pos + 20
        if imports:
            while True:
                jump, delay = words(buf, p, 2)
                if not (jump or delay):
                    break
                require(jump == 0x03e00008 and delay >> 16 == 0x2400 and p+8 <= text,
                        "bad import pair")
                slots.append(delay & 65535)
                p += 8
        else:
            while True:
                target, = words(buf, p)
                if not target and p not in rel:
                    break
                require(rel.get(p) == 2 and target < text and not target % 4, "bad export")
                slots.append(target)
                p += 4
        result.append(Library(name, abi & 65535, abi >> 16, pos, imports, tuple(slots)))
    return result


def resolves(lib, name, version, ordinal):
    return (not lib.imports and lib.name == name and lib.version >> 8 == version >> 8
            and lib.version >= version and 0 <= ordinal < len(lib.slots))


@dataclass
class Module:
    source: Source
    identity: bytes
    version: int
    entry: int
    gp: int
    load: int
    initialized: int
    memory: int
    text: int
    code: int
    readonly: tuple[int, int]
    rel: dict[int, int]
    libraries: list[Library]
    executable: set[int] | None = None

    @property
    def payload(self):
        return self.source.data[self.load:self.load+self.initialized]


def parse(source):
    b = source.data
    require(52 <= len(b) <= 0x200000 and b[:7] == b"\x7fELF\1\1\1", "bad ELF identity")
    kind, cpu, revision, entry, ph, sh, _, eh, ps, pn, ss, sn, names = unpack_from("<HH5I6H", b, 16)
    require((kind, cpu, revision, eh, ps, pn, ss) == (0xff80, 8, 1, 52, 32, 2, 40)
            and ph % 4 == sh % 4 == 0 and 52 <= ph <= len(b)-64
            and 0 < names < sn <= 256 and 52 <= sh <= len(b)-sn*40, "bad IRX headers")
    tag, h, _, _, hn, _, _, _ = words(b, ph, 8)
    typ, t, va, _, n, mem, _, align = words(b, ph+32, 8)
    require(tag == 0x70000080 and h % 4 == 0 and hn >= 27 and h+hn <= len(b)
            and typ == 1 and va == 0 and 0 < n <= mem <= 0x200000
            and align in (4, 16) and t % align == 0 and t+n <= len(b), "bad IRX segments")
    _, start, gp, text, data, bss = words(b, h, 6)
    require(start == entry and entry % 4 == 0 and entry < text and text+data == n
            and n+bss == mem and not text % 4, "inconsistent IOPMOD sizes")
    version, = unpack_from("<H", b, h+24)
    identity = b[h+26:h+hn]
    require(identity.endswith(b"\0"), "unterminated module ID")
    sections = [words(b, sh+i*40, 10) for i in range(sn)]
    rel = {}
    code = 0
    readonly = (0, 0)
    for _, ty, flags, addr, off, size, link, info, alignment, stride in sections:
        require(link < sn and (ty == 8 or off+size <= len(b))
                and (not alignment or (alignment <= 4096 and alignment & (alignment-1) == 0
                                       and addr % alignment == 0)), "bad section")
        if flags & 2:
            require(addr+size <= mem and (ty == 8 or off == t+addr), "bad loaded section")
        if ty == 1 and flags == 6:
            require(not addr and not code and size <= text and not size % 4, "bad text")
            code = size
        if ty == 1 and flags == 2:
            readonly = addr, size
        if ty == 9:
            require(stride == 8 and size % 8 == off % 4 == 0 and sections[link][1] == 2
                    and 0 < info < sn and sections[info][2] & 2, "bad REL section")
            lo, span = sections[info][3], sections[info][5]
            pending = False
            for p in range(off, off+size, 8):
                loc, op = words(b, p, 2)
                require(not loc % 4 and lo <= loc <= min(n, lo+span)-4
                        and loc not in rel and op in (2, 4, 5, 6), "bad relocation")
                require((op == 6) == pending, "unpaired HI16/LO16")
                pending = op == 5
                rel[loc] = op
            require(not pending, "missing LO16")
    require(entry < code, "entry outside .text")
    return Module(source, identity[:-1], version, entry, gp, t, n, mem, text, code, readonly,
                  rel, tables(b[t:t+n], rel, code))


def graph(modules):
    providers = [lib for m in modules for lib in m.libraries if not lib.imports]
    requests = [(m.source.name, lib) for m in modules for lib in m.libraries if lib.imports]
    missing = [(client, req.name, slot) for client, req in requests for slot in req.slots
               if not any(resolves(lib, req.name, req.version, slot) for lib in providers)]
    return len(requests), sum(len(lib.slots) for _, lib in requests), missing


def check_profile(images, identity):
    # The slim EECONF imports one more library, sysclib, for ordinal 14.
    extra = int(identity == SLIM)
    modules = [parse(src) for src in images if src.name not in ("IOPBOOT", "RESET", "KERNEL", "RDRAM")]
    cold = {m.source.name: m for m in modules if m.source.group == "rom"
            and m.source.name not in ("ADDDRV", "UDNL", "MCMAN", "SIO2MAN")}
    update = {m.source.name: m for m in modules if m.source.group == "update"}
    game = [m for m in modules if m.source.group == "data" and m.source.name not in ("PADMAN", "DS2O")]
    reboot = [m for m in modules if m.source.group == "rom" and m.source.name not in
              ("EECONF", "SIFCMD", "REBOOT", "LOADFILE", "CDVDFSV", "SIFINIT", "FILEIO", "EESYNC")]
    updated = list((cold | update).values())
    archive = [m for m in modules if m.source.group == "data"]
    require(graph(list(cold.values())) == (118+extra, 366+extra, []) and graph(reboot) == (98, 254, [])
            and graph(updated) == (132+extra, 475+extra, [])
            and graph(updated + archive) == (232+extra, 826+extra, []),
            "G0 phase mismatch")
    raw = graph(list(cold.values()) + game)
    full = graph(updated + game)
    require(full == (211+extra, 747+extra, []) and len(raw[2]) == 95
            and all(("FILE3", b"modload\0", i) in raw[2] for i in (26, 27)), "G0 graph mismatch")
    return modules
