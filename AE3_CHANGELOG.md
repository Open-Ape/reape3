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

- **Reverb.** `ps2xIOP/src/emulator/devices/iop_spu2.{h,cpp}`: each core's reverb unit now runs. Voices routed
  to the effect mix (and, on core 1, the external input) go through the documented reverb formula in the
  core's effect area of sound RAM, at half the sample rate with the 39-tap resampling filter, and come back
  scaled by EVOL. Formula and filter are from the psx-spx documentation. Three details it leaves open are my
  choices and are not checked against a console: the output gain after upsampling, which side is computed on
  which sample, and the register order of one address pair (dLDIFF / dRDIFF). ATTR bit 7 gates only the
  writes to the effect area.
  Tests: two new cases in `ps2xTest/src/ps2_iop_spu2_tests.cpp`; the expected values come from
  `ps2xTest/reference/spu2_reverb_reference.py`, a separate model I wrote from the same documentation (a
  cross-check, not an independent reference).
  Checked in my game build: the same automated run behaved as before, 73 seconds of audio without clipping,
  and I can hear the reverb in the recording.
- **Sound output** (roadmap item 2, first version). Three changes; the second and third are emulation faults
  that silence had been hiding.
  - `ps2xIOP/src/emulator/devices/iop_spu2.{h,cpp}`: the SPU2 model now produces audio. One sample per 768
    IOP cycles for both cores: SPU-ADPCM decoding, pitch counter with 4-point Gaussian interpolation, pitch
    modulation, noise, ADSR envelopes, voice and master volumes (direct and sweep), the dry mix, and core 0
    feeding core 1. Sample decoding, the Gaussian table, the envelope and the noise generator follow the
    hardware behaviour documented in the [psx-spx documentation](https://github.com/psx-spx/psx-spx.github.io) (Sound Processing Unit page); the
    table itself is in `iop_spu2_gauss.inc`. The output goes to a sink (`ps2xIOP/include/ps2x/iop/iop_audio.h`),
    which the runtime plays through raylib (`ps2xRuntime/src/lib/ps2_runtime.cpp`), and optionally to a WAV file
    (`PS2X_AUDIO_WAV=<file>`). `PS2X_AUDIO_OUT=0` turns playback off.
    Not modelled: reverb (the game enables it), core sound input (AutoDMA), the SPU2 interrupt, the key-on
    delay, capture buffers, S/PDIF; ATTR bit 14 (mute) is not applied.
    Tests: four new cases in `ps2xTest/src/ps2_iop_spu2_tests.cpp`. Their expected values come from a separate
    small model I wrote from the same documentation, so they cross-check the implementation; they are not an
    independent reference.
  - `ps2xIOP/src/emulator/core/iop_kernel.{h,cpp}`, `services/iop_rpc.cpp`: an RPC handler now runs at the
    priority of the server thread that sleeps in `sceSifRpcLoop`, as on the console, instead of a fixed low
    priority. With the fixed priority the sound driver's worker thread pre-empted the driver's own set-up and
    left the master volume at zero. Test in `ps2xTest/src/ps2_iop_rpc_loopstack_tests.cpp`; it failed before
    the change and passes after it.
  - `ps2xIOP/src/emulator/core/iop_memory.{h,cpp}`, `services/iop_module_loader.cpp`: the IOP heap can use the
    space between the last loaded module and the heap base once the heap proper is full. Without it the game's
    stream buffer requests failed, and its audio data and command packets both went to IOP address 0, which
    gave a click every 1.2 seconds. Two new cases in `ps2xTest/src/ps2_iop_alloc_sif_tests.cpp`.
  - Still open: the game's SIF command packets are written to IOP address 0, because it is never given an IOP
    command buffer address.
  - Opt-in diagnostics added: thread and pc on SPU2 register traces, `PS2X_SIF_DMA_TRACE=1`
    (`ps2xRuntime/src/lib/Kernel/Stubs/SIF.cpp`).
  - Checked in my game build: an automated run of boot, loading a save, the hub and the Data Desk menu behaved
    as before; its 73 seconds of recorded audio have no clipping, and I listened to the recording and it
    sounds correct. Reverb is missing. Live playback is in bursts because the game runs at 12 to 30% speed.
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
