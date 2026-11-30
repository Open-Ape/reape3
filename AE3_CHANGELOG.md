# Changelog: Open-Ape

Updates to the project, newest first. The tag `before-yuukii-2026-11-29` is the baseline.

## How the baseline was made

The working tree was never committed to git while I worked on it, so the baseline is one commit made on the
publication date. It contains the tree as it was on 2026-11-29 before 11:18 local time, when the
Yuukii-i/ApeEscape3_Recomp repository first came up. File modification times show that exactly one source file
changed after that moment (`ps2xRuntime/src/lib/ps2_runtime.cpp`, 13:19); the baseline uses the saved copy of
that file from before the change. That later change is the commit after the tag and the first entry below.

Edits made only for publication. They are part of the baseline commit and do not change how the runtime
behaves:

- Left out: the recompiled game code and its address tables, the tests that link it, and the hand-written
  movie hook that lives next to it. `ps2xRuntime/src/runner/register_functions.cpp` stays at the upstream stub.
- `ps2xRuntime/CMakeLists.txt`: the one unconditional game-code library got an existence check, so a checkout
  configures without the game code.
- `ps2xTest/CMakeLists.txt`: the regression targets that need game code are removed; the five that do not are
  kept with the same link options as before.
- `ae3-config.toml`: three absolute paths of my PC replaced by relative ones.
- Comments only: a comment in `ps2xRuntime/include/ps2_vu0_macro_flags.h` that quoted three game instructions
  is paraphrased and now says the recompiler does not emit the helper; six comments that pointed at private
  notes files (in `ps2_runtime.cpp`, `ps2_runtime.h` and `compat/ae3_iop_responder/`) and one comment in
  `ps2xTest/src/ae3_host_memory_card_regression.cpp` that named an unpublished test are reworded.
- `.gitignore`: rules that keep game-derived files out.
- `AE3.md` and this file added.

## After the baseline

### 2026-11-29 (after finding Yuukii-i/ApeEscape3_Recomp)

- **Sign-test branches now compare 64 bits** (roadmap item 1). `ps2xRecomp/src/lib/control_flow_emitter.cpp`:
  BLEZ, BGTZ, BLTZ, BGEZ and their likely and link forms are emitted as a test of the full 64-bit register, as
  the R5900 does; they were emitted as 32-bit tests, unchanged from upstream PS2Recomp. New test in
  `ps2xTest/src/code_generator_tests.cpp` ("sign-test branches compare the full 64-bit register"); it failed
  before the change and passes after it. I learned that my build had this bug from the fix list in
  Yuukii-i/ApeEscape3_Recomp's README; the change here is my own and uses none of that project's code.
  In my game build (not in this repository) the 3,950 affected branches were changed the same way and the game
  code was rebuilt. An automated run of boot, loading a save, the hub and the Data Desk menu behaved as before.
  I saw no difference in behaviour and do not know of a scene where the 32-bit test gave a wrong result;
  nothing else has been played with the rebuilt game yet.
- The project is named **Open-Ape** and gets its own repository. `README.md` is now the Open-Ape front page
  (status, what "accuracy first" means, roadmap with a recompilation track and a long-term matching
  decompilation track); the upstream PS2Recomp README is kept as `README.PS2Recomp.md`. No code change.
- Learned from Yuukii-i/ApeEscape3_Recomp's fix list: the recompiler emits 32-bit sign-test branches where the
  R5900 compares 64 bits (roadmap item 1). Fixed in the entry above.
- `ps2xRuntime/src/lib/ps2_runtime.cpp`: opt-in diagnostic `PS2X_AE3_FNSET=1`. Every two seconds it lists the
  game functions that started or stopped being called compared with the previous window. Written to compare
  this build with my local build of Yuukii-i/ApeEscape3_Recomp (their commit `c1c0c10`) at the hub Data Desk.
  There the game kept running but the save menu did not open (their README lists a soft-lock at the hub save
  station); in this build the menu opened. I reported what the comparison showed to them as issue #26 of
  their repository. Off by default; no effect on behaviour.
