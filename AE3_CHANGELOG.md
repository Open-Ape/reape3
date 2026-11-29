# Changelog: Ape Escape 3 original build

Updates to this branch, newest first. The tag `before-yuukii-2026-11-29` is the baseline.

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
  notes files (`ps2_runtime.cpp`, `ps2_runtime.h`, `compat/ae3_iop_responder/`) and one that named an
  unpublished test (`ae3_host_memory_card_regression.cpp`) are reworded.
- `.gitignore`: rules that keep game-derived files out.
- `AE3.md` and this file added.

## After the baseline

### 2026-11-29 (after finding Yuukii-i/ApeEscape3_Recomp)

- The project is named **Open-Ape** and gets its own repository. `README.md` is now the Open-Ape front page
  (status, what "accuracy first" means, roadmap); the upstream PS2Recomp README is kept as
  `README.PS2Recomp.md`. No code change.
- `ps2xRuntime/src/lib/ps2_runtime.cpp`: opt-in diagnostic `PS2X_AE3_FNSET=1`. Every two seconds it lists the
  game functions that started or stopped being called compared with the previous window. Written to compare
  this build with the Yuukii-i build at the hub Data Desk, where their build froze and this one opened the
  save menu. Off by default; no effect on behaviour.
