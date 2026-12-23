<p align="center"><img src="https://raw.githubusercontent.com/Open-Ape/.github/main/profile/open-ape-logo.png" alt="Open-Ape" width="160"></p>

<h1 align="center">reape3</h1>

<p align="center">
<a href="https://github.com/Open-Ape/reape3/actions/workflows/build.yml"><img src="https://github.com/Open-Ape/reape3/actions/workflows/build.yml/badge.svg?branch=main" alt="Build and test"></a>
<a href="https://discord.gg/NeUzz78wzC"><img src="https://img.shields.io/badge/Discord-join%20us-5865F2?logo=discord&logoColor=white" alt="Discord"></a>
</p>

**reape3** is an experimental static recompilation of **Ape Escape 3** (PlayStation 2, NTSC-U `SCUS_975.01`),
part of [Open-Ape](https://github.com/Open-Ape), my umbrella project for the Ape Escape games on PC.

**reape3 is a research tool, not the PC version.** It runs the game's original program on a model of the console,
which makes it useful for tracing and checking how the real game behaves. The PC version is a project of its own,
[ae3-port](https://github.com/Open-Ape/ae3-port): a native port built from the decompilation
[ae3-decomp](https://github.com/Open-Ape/ae3-decomp), the way OpenGOAL and OpenRAC brought their games to PC. The game's
own code becomes a normal PC program with its own renderer, no emulation. It is in development, and recordings made
with reape3 are what it is checked against.

**You cannot build the game from this repository, even with your own disc.** The recompiled game code and the
scripts that produced it are not published, and the repository contains no prebuilt program and no game files.

My own build now plays at or close to full PS2 speed on my PC (see the status below), and its findings feed the decompilation.

reape3 and Open-Ape are unofficial projects. They are not affiliated with or endorsed by Sony Interactive Entertainment.
Ape Escape is the property of Sony Interactive Entertainment; the names Ape Escape and PlayStation are used
here only to identify the game and the console this software targets.

## Status

This table describes my own build as I tested it up to 2026-12-23, on the PC listed in [AE3.md](AE3.md).
That build includes parts that are not in this repository (see below the table), so it is not what a checkout
gives you.

| Area | State |
|---|---|
| Boot, logos, opening movies, title, name entry, tutorial, hub | Works |
| Stages | Played through the early stages and several later ones, including the race stage with the monkey cars, the TV station, the rain and snow stages and the Monkey Blue fight |
| Hub places | Monkepedia, Fortune Telling, the shopping area and the Water Net training room load and work |
| Saving and loading | Works without a console BIOS. The game's own card code runs against a virtual memory card stored as an image file, at the speed of the console's bus: a save takes about two seconds |
| Controller | Tested with a PS5 DualSense; follows the controller that was last used. The game reads it once in every field, at the same moment. A second port is a build option |
| Movies | Decoded by the game's own movie library on a model of the console's picture chip. All 22 movies of the disc were compared with FFmpeg's exact decoder: no value is more than one step away |
| Sound | Plays, and is exactly as long as the picture. The game's own sound driver runs against an emulated SPU2 |
| Speed | In a 9-minute session on 2026-12-22 the game ran at a median of 60 fields per second (full speed), and 33 of 529 seconds were below 55. In a 20-minute session with heavy compile jobs running on the same PC the median was 50. Both use the optional GPU renderer, the worker threads and the precompiled VU1 code. The build of 2026-12-23 needs less than half of the processor time for the game's own code. The first minute and a half of these sessions was played back three times while other programs kept the PC's processor 51 to 82 % busy, and it reached 52 to 58 fields per second. It was checked by playing back recorded sessions. I have played it for only two and a half minutes so far: full speed in 135 of 136 seconds, and no stop |
| Processor | My build needs one with AVX2 (Intel since 2013, AMD since 2015; some cheap Pentium and Celeron models lack it). A checkout built with the default options needs AVX2 only for exact arithmetic |
| Rest of the game | Not tested. No full playthrough has been made |

Known gaps:

- 64 of the game's library wrappers (51 kernel and SIF, 13 CD) are answered by the runtime instead of running as
  translated code.
- The game's IOP modules run on an interpreter. A static translation of them exists only as a separate test.
- My everyday build calculates like a PC, so the last bit of a float addition, multiplication, division or root can differ from the PS2.
  A second build gives exactly the console's bits. On a busy PC it cost about 1 ms per field on the main thread and 1 to 4 ms on the vector thread,
  and it did not hold full speed in every scene. Not exact in either build: the FPU's flag register, some flags of the vector instructions inside the
  main program, and an accumulator that has overflowed.
- A field takes 16.667 milliseconds here and 16.683 on the console. The time that a memory card needs to erase and write its memory is not modelled,
  so saving is still a little faster than on the console.
- Some seconds still drop below full speed, mostly in busy scenes.

**The status above cannot be reproduced from this repository.** The recompiled game code is derived from the
game and is not published, and neither are the scripts that produced it. What is here is the recompiler and the runtime
(the part that stands in for the console) with my changes, plus the function map and recompiler configuration I used.
[AE3.md](AE3.md) lists what is left out, the test machine, and the changes made on top of upstream.

## What "accuracy first" means here

These are aims. Where the project does not meet them yet, it says so.

- The game's own code is preferred over hand-written replacements. The memory card is an example: the game's
  card library runs unmodified and is answered at the driver level. The movies are another: the game's own MPEG library
  decodes them. This is not yet true everywhere: the game's CD library calls are bound to runtime handlers (see
  `ae3-config.toml`).
- Float arithmetic can be exact to the last bit. `ps2_exact_simd.h` follows the console's adder, multiplier and divider; additions and
  multiplications were compared with ps2float ten thousand million times each, divisions a thousand million times, and all of them with results recorded
  on consoles. It is a choice (`PS2X_EE_EXACT` for the whole
  build, `PS2X_VU_EXACT=1` for the vector units alone), because it is slower.
- Emulated hardware is meant to be exact before it is made fast. The vector-unit interpreter's pipeline-timing
  model comes from PS2Recomp. My speed-ups to it were written to leave its results unchanged, but only some
  were tested for that: three arithmetic rewrites were compared with the old code on very large numbers of
  inputs without a difference, using test programs that are not in this repository. The December speed-ups
  were checked by replaying recorded play sessions: each field's image checksum had to equal the one from the build
  before. That covers what those sessions show, not the whole game. The optional GPU
  renderer, which the speed figures above use, is not bit-identical to the software renderer.
- The aim is a test that fails before a fix and passes after it. The dispatcher and memory-card fixes have such
  tests in this repository (`ps2xTest/src/ps2x_dispatch_yield_regression.cpp`,
  `ps2xTest/src/ae3_host_memory_card_regression.cpp`). Not every fix has one: some earlier fixes were checked
  only by running the game, and the tests that link recompiled game code are not published.
- Claims are limited to what was measured. "Works" in the table above means it was observed working on the
  test machine, not that it is finished.

## Roadmap

There are two tracks. This repository is the first; the second lives in repositories of its own.

**Track 1: static recompilation (what this repository holds today).** The game's machine code is translated to
C++ by a tool and runs against a runtime that stands in for the console.

1. **Known accuracy bugs in the recompiler's output.** The first one is fixed: sign-test branches (BLTZ, BLEZ,
   BGTZ, BGEZ and their likely and link variants) compared 32 bits where the PS2's CPU compares 64. The
   recompiler now emits the 64-bit test, with a regression test. I found out that my build had this bug from
   the fix list of Yuukii-i/ApeEscape3_Recomp. Others will be listed here as they are found.
2. **Sound**: done as far as the game has asked for it (voices, envelopes, volumes, mixing, reverb, output).
   Not modelled: streamed sound input and the SPU2 interrupt, which the game has not used so far. Three reverb
   details that the documentation leaves open are my choices and are not checked against a console (see the
   changelog).
3. **Speed**, without giving up exactness. The vector-unit programs are now translated ahead of time by
   `tools/vu_aot.py`, with the exact interpreter as the fallback. The code it generates comes from the game, so it is
   not published. There is no JIT and no frame skipping, and the only game code replaced is what the known gaps list.
4. **Fewer stand-ins**: the movie library runs as translated game code since December 2026. The remaining library
   wrappers are next.

**Track 2: matching decompilation ([ae3-decomp](https://github.com/Open-Ape/ae3-decomp)) and native port
([ae3-port](https://github.com/Open-Ape/ae3-port)).** Source code that compiles back to the original game's code byte for
byte, so the share of the game that is reconstructed is a number anyone can check. Since December 2026 every function
matches, in the American, European and Japanese version. The PC port is built on that source; the Open-Ape launcher will start it.

**Other games**: Ape Escape 2 and Ape Escape: Pumped & Primed are ideas for later. Nothing has been done on them, and
nothing in this repository supports them.

No dates are promised. Progress is recorded in [AE3_CHANGELOG.md](AE3_CHANGELOG.md).

## History

This repository starts from my own build as it stood on 2026-11-29. The tag `baseline-2026-11-29` marks that
state (my build predates finding the other AE3 recomp mentioned below); [AE3.md](AE3.md) and the changelog explain how it was fixed and why the commit dates are later.

## Related projects

- [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors is the recompiler and runtime
  reape3 is built on. Its original README is kept as [README.PS2Recomp.md](README.PS2Recomp.md).
- [Yuukii-i/ApeEscape3_Recomp](https://github.com/Yuukii-i/ApeEscape3_Recomp) is a separate recompilation of the
  same game, also built on PS2Recomp. Built on my PC on 2026-11-29 it already ran the hub at about 60 frames per
  second, long before mine did, and unlike reape3 it can be built by others. If you want to play Ape Escape 3 on PC
  today, look at that project.
  reape3 is independent of it (my build predates finding it, see History) and uses none of its files.

  **How the two differ.** As far as I can tell from its code and documentation, much of its speed comes from
  running the game's vector-unit programs through a fast hand-written model that reproduces what those programs
  produce (the graphics data and memory they write), with the exact path as a fallback. That is a legitimate
  choice and it works. reape3 makes a different one: the vector unit stays an exact model of the hardware (every
  register, flag and cycle), and it is made faster only in ways that a recording of the original behaviour can
  prove changed nothing. The same rule applies elsewhere, for example the game's own memory-card code runs
  instead of a replacement. The matching decompilation and the port built from it (track 2) are a second route to the
  same game.

  Comparing the two builds taught me things: for example, the sign-test bug at the top of the roadmap (now fixed)
  was found by checking that project's list of fixes against my generated code. Anything learned this way is
  credited in the changelog when it is used.
- [OpenRAC](https://github.com/OpenRAC/OpenRAC), a matching decompilation and PC port of the Ratchet & Clank
  series, is the inspiration for track 2.

## Building

A checkout configures and builds with CMake's default options. On 2026-12-23 I built every default target from a
clean checkout with Visual Studio 2026 (MSVC, x64) and ran the tests that need no game code: 60 of the 61 tests
registered with CTest under `ps2xTest` passed and one was skipped because it needs modules from your own disc, and
`ps2x_tests`, started from the repository folder, had 565 passes, 1 skip and no failures. On Ubuntu 24.04 it builds with
GCC 13 and clang 18 (`-msse4.1`, without ps2xStudio), with the same result for `ps2x_tests` and 58 of 58 tests with CTest;
[.github/workflows/build.yml](.github/workflows/build.yml) has the commands. The result runs no game, because the translated game code is not
included. See [README.PS2Recomp.md](README.PS2Recomp.md) for the upstream build instructions.

## Licence and credits

The December work builds on fixes, measurements and documentation by many people. They are credited by name,
with what was adapted, in [AE3_NOTES_2026-12.md](AE3_NOTES_2026-12.md) and
[README.PS2Recomp.md](README.PS2Recomp.md#acknowledgments).

GPL-3.0, the same as PS2Recomp. See [LICENSE](LICENSE).

- PS2Recomp by ran-j and contributors.
- SIO2 / DualShock 2 device files adapted from TaylorNAlbarnaz's PS2Recomp fork (noted in the file headers).
- parallel-gs by Hans-Kristian Arntzen (LGPL-3.0-or-later) and Granite (MIT), used through their public API for
  the optional GPU renderer.
- [ps2tek](https://psi-rockin.github.io/ps2tek/) by PSI for the registers and commands of the picture chip (IPU), and
  [PCSX2](https://github.com/PCSX2/pcsx2) by the PCSX2 Dev Team (GPL-3.0-or-later), whose IPU is based on mpeg2dec by Aaron Holtzman and
  Michel Lespinasse (GPL-2.0-or-later). PCSX2's code was read and none was copied; `ps2xRuntime/src/lib/ipu/README.md` lists what was
  learned from it.
- [Play!](https://github.com/jpd002/Play-) by Jean-Philip Desjardins (BSD license) for rules of the console's kernel when it calls
  interrupt handlers. No code was taken.
- [PS2SDK](https://github.com/ps2dev/ps2sdk) by its contributors for how one thread of the second processor serves a queue of remote calls, and for what
  the registers of the bus for controllers and memory cards mean. No code was taken.
- ps2float, the software arithmetic of the PCSX2 Dev Team (LGPL-3.0-or-later, in the C version of
  [parallel-ps2](https://github.com/libretro/parallel-ps2)), for the rules of the console's float units. `ps2xRuntime/include/ps2_exact_simd.h`
  has the same licence; its text is in [COPYING.LESSER](COPYING.LESSER).
- [ps2autotests](https://github.com/unknownbrackets/ps2autotests) by unknownbrackets and contributors for results recorded on real
  consoles: float instructions, the vector unit's function unit, and the order in which the kernel calls interrupt handlers.
- LLVM/clang (Apache License 2.0 with LLVM exceptions) compiles my own build.
- FFmpeg for upstream's movie path (this game no longer uses it); raylib, Dear ImGui and the other libraries upstream already uses.
- The [psx-spx documentation](https://github.com/psx-spx/psx-spx.github.io) for the SPU's sample decoding,
  Gaussian interpolation table, envelope and noise behaviour, and for the times on the bus of controllers and cards.
- Most of the analysis and implementation was done with AI coding tools, directed and play-tested by me.
