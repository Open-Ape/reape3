# Open-Ape

An accuracy-first static recompilation of **Ape Escape 3** (PlayStation 2, NTSC-U `SCUS_975.01`) for PC.

The goal is behaviour identical to a real PS2. It is not there yet: see the status below before expecting a
playable game.

Open-Ape is unaffiliated with Sony. **It contains no game files**, and you need your own legally obtained disc.
Ape Escape is the property of Sony Interactive Entertainment.

## Status

| Area | State |
|---|---|
| Boot, logos, opening movies (picture) | Works |
| Title, name entry, character select, tutorial stage, hub | Reached and played |
| Saving and loading (memory card) | Works: the game's own card code runs; saving at the hub and loading back were verified |
| Controller | Tested with a PS5 DualSense; follows the controller that was last used |
| Sound | **No audio output yet.** The game's sound driver runs, but nothing is decoded or played |
| Speed | **Slow:** about 12% of real PS2 speed in the hub, about 30% at the character select |
| Rest of the game | Not tested |

Figures were measured on the machine described in [AE3.md](AE3.md), which also lists the changes made on top
of the upstream runtime.

**You cannot build a playable game from this repository alone.** The recompiled game code is derived from the
game and is not published, and neither are the scripts that produced it. What is here is the runtime: the part
that stands in for the console.

## What "accuracy first" means here

- The game's own code runs wherever possible, instead of hand-written replacements. The memory card is an
  example: the game's card library runs unmodified and is answered at the driver level.
- Emulated hardware is kept exact before it is made fast. The vector-unit interpreter models the PS2's pipeline
  timing, and every optimisation so far has been checked to give bit-identical results.
- Every fix comes with a test that fails before the fix and passes after it.
- Claims are limited to what was measured. "Works" in the table above means it was observed working on the
  test machine, not that it is finished.

## Roadmap

1. **Known accuracy bugs in the generated code**, starting with sign-test branches that compare 32 bits where
   the PS2's CPU compares 64.
2. **Sound**: decode and play what the game's sound driver already produces.
3. **Speed**: generated native code for the vector unit, verified bit-identical against the exact interpreter.
4. **Launcher**: choose your own disc image and play. New code, written for this project.
5. **Later**: Ape Escape 2 and Ape Escape: Pumped & Primed, reusing the console-side runtime.

No dates are promised. Progress is recorded in [AE3_CHANGELOG.md](AE3_CHANGELOG.md).

## History

This repository starts from my own build as it stood on 2026-11-29. The tag `before-yuukii-2026-11-29` marks
that state; [AE3.md](AE3.md) and the changelog explain how it was fixed and why the commit dates are later.

## Related projects

- [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors is the recompiler and runtime
  Open-Ape is built on. Its original README is kept as [README.PS2Recomp.md](README.PS2Recomp.md).
- [Yuukii-i/ApeEscape3_Recomp](https://github.com/Yuukii-i/ApeEscape3_Recomp) is a separate recompilation of the
  same game that runs at full speed with sound today. Open-Ape is independent of it and takes a different,
  accuracy-first route; it uses none of that project's files. Comparing the two builds taught me things that
  are credited in the changelog where they are used.
- OpenRAC is the inspiration for the "bring your own disc, press play" launcher goal.

## Building

A checkout configures with CMake's default options. The runtime library, the IOP emulator and the tests that
need no game code build with Visual Studio 2026 (MSVC, x64); three of those tests (memory card, controller
backend, dispatcher) were built from a clean checkout and pass. Other targets were not built from a clean
checkout. See [README.PS2Recomp.md](README.PS2Recomp.md) for the upstream build instructions.

## Licence and credits

GPL-3.0, the same as PS2Recomp. See [LICENSE](LICENSE).

- PS2Recomp by ran-j and contributors.
- SIO2 / DualShock 2 device files adapted from TaylorNAlbarnaz's PS2Recomp fork (noted in the file headers).
- parallel-gs by Hans-Kristian Arntzen (LGPL-3.0-or-later) and Granite (MIT), used through their public API for
  the optional GPU renderer.
- FFmpeg for MPEG-2 decoding; raylib, Dear ImGui and the other libraries upstream already uses.
- Most of the analysis and implementation was done with Claude Code (Anthropic), using the Claude Fable 5.2 and
  Claude Opus 5.5 models, directed and play-tested by me.
