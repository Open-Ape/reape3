# Ape Escape 3 (SCUS-97501) on PS2Recomp: my original build

This branch holds my own work on a static recompilation of **Ape Escape 3** (NTSC-U, `SCUS_975.01`), built on
[PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors (base commit `eb8688b`).

It is the project as it stood on **2026-11-29, before I came across
[Yuukii-i/ApeEscape3_Recomp](https://github.com/Yuukii-i/ApeEscape3_Recomp)**, another recompilation of the same
game. The tag `before-yuukii-2026-11-29` marks that state. Everything after it is listed in
[AE3_CHANGELOG.md](AE3_CHANGELOG.md).

The git commit dates are the publication date, because this tree was never committed while I worked on it. The
state itself is what the tag says; see the changelog for how the before/after split was made.

## No game files, and not a reproducible game build

Nothing here contains game data. In particular the recompiled game code (the `runner/` and `recovered-*`
sources and their address tables) is **not** in this repository: it is derived from the game.
`ae3-functions.csv` and `ae3-config.toml` are the function map and recompiler configuration I used (addresses,
names and sizes only).

Running the recompiler with those two files is not enough to rebuild the game as I tested it. Three things I
used are not in this branch: the scripts and manual steps that recovered the game functions the first function
map missed and wrote the tables that register them, a small hand-written hook that connects the FFmpeg movie
decoder to the game's movie player, and a script that applies the VU0 flag fix to seven generated functions
after every regeneration (the recompiler itself still emits the old form). About fifty regression tests that
link recompiled game functions are left out for the same reason.

This branch is a record of the runtime work. From a clean checkout it configures with the default options, and
I built the runtime library, the IOP emulator and three of the tests that need no game code (memory card,
controller backend, dispatcher) and they pass. I did not build the remaining targets from this copy.

## What this build did (on my PC, 2026-11-29)

- Boots the disc, plays the logos and opening movies with picture, and reaches the title, name entry, character
  select, the tutorial stage and the hub.
- Sound: no audio output. The game's own sound driver runs on the emulated IOP against an SPU2 register and
  voice-position model, so voices are keyed, music streams refill and movies advance on their audio clock, but
  nothing is decoded or sent to the host audio device.
- Memory card: the game's own card code runs and is answered at the driver level from a host folder. Saving at
  the hub and loading the save back were verified.
- Controller: tested with a PS5 DualSense (all 16 buttons reached the game). Other pads that raylib recognises
  (PS4, Xbox) should work but were not tested. The game follows the controller that was last used.
- Speed, with the GPU renderer and the GS render thread: about 12% of real PS2 speed in the hub and about 30%
  at the character select (about 25% there with the CPU renderer). A profile in the hub shows the VU1
  interpreter taking about 88% of the emulation thread.

## Test machine

All figures and test results above come from this PC:

| Part | Detail |
|---|---|
| CPU | Intel Core i9-14900K (24 cores / 32 threads), P-core multiplier capped at 57x for stability |
| Graphics | NVIDIA GeForce RTX 4090, 24 GB, driver 621.35 |
| Memory | 96 GB DDR5-4800 (2 modules) |
| Motherboard | ASUS ROG Maximus Z790 Dark Hero |
| System | Windows 11 Pro 64-bit, build 26300 |
| Compiler | Visual Studio 2026 (MSVC), Release, x64 |
| Controller | Sony DualSense |

I have not measured the build on any other machine.

## Main changes on top of upstream

- **Memory card** served from a host folder at the MCSERV RPC level (`ps2xIOP/src/modules/mcserv.cpp`,
  `ps2xIOP/src/iop_subsystem.cpp`, `ps2xRuntime/src/lib/ps2_iop_host.cpp`).
- **Dispatcher fix** for random crashes: a scheduler yield whose resume address equals the callee's entry was
  taken for a function return (`ps2xRuntime/src/lib/ps2_runtime.cpp`, test
  `ps2xTest/src/ps2x_dispatch_yield_regression.cpp`).
- **SIF RPC packets read in place** instead of being staged in the game's own heap
  (`ps2xRuntime/src/lib/Kernel/Stubs/SIF.cpp`).
- **Controller selection** by last use (`ps2xRuntime/src/lib/ps2_pad.cpp`), plus an optional XInput reader.
- **VIF / DMA fixes**: VIF UNPACK fill mode, destination-chain DMA from the scratchpad.
- **VU0 macro-mode flags**: a helper that computes the MAC / status flags for COP2 arithmetic
  (`ps2xRuntime/include/ps2_vu0_macro_flags.h`). In my build a post-processing script applied it to seven
  generated game functions and removed their writes to vf0. That script and the generated code are not here,
  and the recompiler does not emit the helper yet, so nothing in this repository calls it.
- **VU1 interpreter optimisations** that keep results bit-identical (commit hints, SSE2 flag path).
- **GS**: a render thread and an optional GPU backend through parallel-gs (`ps2xRuntime/gs_gpu/`,
  `ps2xRuntime/src/lib/gs/gs_gpu_backend.cpp`).
- **MPEG-2 movie decoding** through FFmpeg (`MpegRaw8Decoder.inl`; decoder only, the game-specific hook that
  feeds it is not included), an **SPU2** register and voice-position model in the IOP
  (`ps2xIOP/src/emulator/devices/iop_spu2.cpp`; it produces no audio), and the SIO2 / DualShock 2 device model.
- **Recompiler fixes** (`ps2xRecomp/src/lib/`, shuffle macros in `ps2xRuntime/include/ps2_runtime_macros.h`):
  SQRT.S operand, CVT.W.S saturation, MOVZ/MOVN 64-bit width, PMFHL.LW, the MMI exchange/rotate shuffles
  (PEXEH, PEXCH, PEXEW, PEXCW, PROT3W), function table emission order.

## Credits

- [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors: the recompiler and runtime this
  extends. GPL-3.0, as is this branch.
- SIO2 / DualShock 2 device files are adapted from TaylorNAlbarnaz's PS2Recomp fork (noted in the file headers).
- [parallel-gs](https://github.com/Arntzen-Software/parallel-gs) by Hans-Kristian Arntzen (LGPL-3.0-or-later)
  and Granite (MIT), used through their public API for the optional GPU renderer.
- FFmpeg (LGPL build) for MPEG-2 decoding; raylib, Dear ImGui and the other libraries upstream already uses.
- The EE Core Instruction Set Manual and PCSX2's source were consulted as references for instruction semantics.
- Most of the analysis and implementation was done with Claude Code (Anthropic), using the Claude Fable 5.2 and
  Claude Opus 5.5 models, directed and play-tested by me.
- Ape Escape 3 is the property of Sony Interactive Entertainment. This project is unaffiliated.

## Where the work continues

This build is the starting point of **Open-Ape** (see [README.md](README.md)). After finding Yuukii-i's
project, which runs the game at full speed, I compared the two and decided to keep developing my own build,
accuracy first. One small fix of mine was also ported to their runtime; it is on the `ae3-fixes` branch of
`github.com/Enroobs/PS2Recomp`.
