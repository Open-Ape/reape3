"""Pinned US profiles. All offsets refer to the open, verified originals."""
import ctypes
import hashlib
import mmap
import re
import struct
from contextlib import contextmanager
from dataclasses import dataclass

ROM = "f4c948e61a291d4b3f92a141e550cf8357204287a31ff784caccbedaef910c9d"
SLIM = "c7628a01da23d7d38851aec8403e535581d0f2a781fee5b86b1c648b13a9970d"
DISC = "5b4c6272c9daf190b3f72081f124edd7ea2af3cc0dafeaef206ded97a022fd09"
SECTOR = 2048


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def check_digest(data, *accepted):
    actual = hashlib.sha256(data).hexdigest()
    require(actual in accepted, "unsupported image digest")
    return actual


@contextmanager
def lease(path, size, *accepted):
    import msvcrt
    import os
    from ctypes import wintypes as w
    create = ctypes.WinDLL("kernel32", use_last_error=True).CreateFileW
    create.argtypes = (w.LPCWSTR, w.DWORD, w.DWORD, w.LPVOID, w.DWORD, w.DWORD, w.HANDLE)
    create.restype = w.HANDLE
    handle = create(str(path), 0x80000000, 1, None, 3, 0, None)  # read, share read only
    if handle == w.HANDLE(-1).value:
        raise OSError("cannot lease read-only input")
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    except OSError:
        ctypes.windll.kernel32.CloseHandle(w.HANDLE(handle))
        raise
    with os.fdopen(fd, "rb") as f:
        require(os.fstat(fd).st_size == size, "unsupported image size")
        with mmap.mmap(fd, 0, access=mmap.ACCESS_READ) as image:
            check_digest(image, *accepted)
            yield image


def romdir(buf):
    for start in range(0, min(65536, len(buf) - 31), 16):
        if buf[start:start+6] == b"RESET\0" and buf[start+16:start+23] == b"ROMDIR\0":
            break
    else:
        raise ValueError("no primary ROMDIR")
    result = {}
    offset = ext = 0
    for i in range(start, min(start + 16384, len(buf) - 15), 16):
        name, extra, size = struct.unpack_from("<10sHI", buf, i)
        if not name[0]:
            require(not any(buf[i:i+16]) and result.get("ROMDIR") == (start, i+16-start)
                    and result.get("EXTINFO", (None, None))[1] == ext, "bad ROMDIR terminator")
            return result
        name = name.rstrip(b"\0").decode("ascii")
        require(offset + size <= len(buf) and extra % 4 == 0, "bad ROMDIR extent")
        require(name not in result or name == "-", "duplicate ROMDIR entry")
        result[name] = (offset, size)
        offset += (size + 15) & ~15
        ext += extra
    raise ValueError("unterminated ROMDIR")


def iso_files(disc):
    pvd = 16 * SECTOR
    require(disc[pvd:pvd+7] == b"\1CD001\1", "bad ISO descriptor")
    root, size = record(disc, pvd + 156)
    require(size <= 65536, "oversized ISO root")
    result = {}
    pos = root
    while pos < root + size:
        length = disc[pos]
        if not length:
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        require(length >= 34 and pos + length <= root + size and disc[pos+32] <= length - 33,
                "bad ISO record")
        name = disc[pos+33:pos+33+disc[pos+32]].split(b";")[0]
        require(name not in result, "duplicate ISO name")
        result[name] = record(disc, pos)
        pos += length
    return result


def record(disc, pos):
    lsn, be_lsn, size, be_size = struct.unpack_from("<IIII", disc, pos + 2)
    require((lsn, size) == struct.unpack(">II", struct.pack("<II", be_lsn, be_size))
            and lsn * SECTOR + size <= len(disc), "bad ISO extent")
    return lsn * SECTOR, size


@dataclass(frozen=True)
class Source:
    group: str
    name: str
    offset: int
    data: bytes

    @property
    def digest(self):
        return hashlib.sha256(self.data).hexdigest()


def inventory(rom, disc):
    files = iso_files(disc)
    update, size = files[b"IOPRP300.IMG"]
    archive, length = files[b"DATA.BIN"]
    require((update, size, archive) == (3440 * SECTOR, 278305, 3576 * SECTOR), "wrong layout")
    for group, base, image in [("rom", 0, rom), ("update", update, disc[update:update+size])]:
        directory = romdir(image)
        if group == "rom":
            names = set()
            for config in ("IOPBTCONF", "IOPBTCON2"):
                start, count = directory[config]
                names.update(re.findall(rb"(?m)^([A-Z][A-Z0-9]+)\s*$", image[start:start+count]))
            names = {name.decode() for name in names} | {"UDNL", "IOPBOOT"}
        else:
            names = directory.keys() - {"RESET", "ROMDIR", "EXTINFO"}
        require(len(names) == (34 if group == "rom" else 16), "unexpected module count")
        for name in sorted(names):
            pos, n = directory[name]
            yield Source(group, name, base + pos, image[pos:pos+n])
    entries = list(re.finditer(rb"(?i)[a-z0-9_]+[.]irx\0", disc[archive:archive+0x1f800]))
    require(len(entries) == 12, "wrong archive index")
    for item in entries:
        require(item.start() >= 8, "truncated index")
        lsn, n = struct.unpack_from("<II", disc, archive + item.start() - 8)
        pos = archive + lsn * SECTOR
        require(0 < n <= 0x200000 and pos + n <= archive + length, "bad archive extent")
        yield Source("data", item[0][:-5].decode().upper(), pos, disc[pos:pos+n])


def selected(rom, disc, *, reset=False):
    with lease(rom, 4194304, ROM, SLIM) as bios, lease(disc, 2174091264, DISC) as iso:
        images = list(inventory(bios, iso))
        identity = hashlib.sha256(bios).hexdigest()
        if reset:
            directory = romdir(bios)
            names = ["RESET", "KERNEL"]
            if identity == SLIM:
                names.append("RDRAM")
            for name in names:
                offset, size = directory[name]
                images.append(Source("rom", name, offset, bios[offset:offset+size]))
        return identity, images
