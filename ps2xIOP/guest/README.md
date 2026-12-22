# Development card resident

This guest implements the card-only SECRMAN 1.3 contract for SCUS_975.01
on the Windows interpreter. It registers fourteen entries. Only ordinals
4, 5 and 6 support title operations. The other entries and the three
MODLOAD callbacks fault. There is no content loader or ROM0 file. The
strict boot graph does not link this resident. The disc-update EESYNC
size probe and full reboot remain unqualified.

The guest calls the installed MCMAN handler with a fresh PIO descriptor
for each frame and uses CDVDMAN for the drive. It requires a 55 terminator
even where an earlier resident tolerated a malformed frame. Each poll
allows 32 attempts. One exchange owns the drive across both sockets.
The private ARC1 record following the export terminator contains two
callback pointers, the active physical port and an invalidation flag.
The interpreter signals removal or owner unload through that record.
Only the guest advances the exchange. Validation stays in the two devices.

## Build and test

Normal builds include `resident.inc`. To regenerate it, put GNU MIPS
`as` and `ld` on PATH under a supported prefix or set
`IOP_BINUTILS_PREFIX` to the full tool prefix including the trailing
hyphen. From the repository root run

```sh
python ps2xIOP/guest/build.py
python ps2xIOP/guest/build.py --check
```

The builder links one little-endian MIPS I o32 section, checks the export
fixups and emits an IOP-relative ELF. With `PS2X_IOP_BUILD_TESTS=ON`
the interpreter tests load the committed image even without binutils.
The rebuild test reports a skip if the tools are absent.

For the Windows guest integration test, set `PS2X_TEST_IOP_MODULES` to
your own title's extracted IOP module directory, containing `sio2man.irx`,
`mcman.irx` and `mcserv.irx`. Run `card_guest_tests` without arguments.
It uses two new disposable images, checks rejection, formats and exercises
guest file I/O on each socket, then launches a fresh process for cold
readback. With no module directory configured the test reports a skip.
For manual title testing, `card_guest_tests --format-new PROFILE` creates
a new private profile with two empty formatted cards. The absolute
destination must not exist. It is retained for that test.

## Provenance

Written independently from a behavior specification and the project's
own loader, interpreter and virtual device interfaces. No console BIOS,
original SECRMAN binary, disassembly or other SECRMAN implementation was
consulted to write this resident. This includes PS2SDK, FMCB and replacement
BIOS projects. The checked-in image is assembled from the adjacent source.
The disc drivers are private test inputs only. This is a record of the
implementation process and makes no claim of certified clean-room status.
