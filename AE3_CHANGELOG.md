# Changelog: reape3 (Open-Ape)

Updates to the project, newest first. The tag `baseline-2026-11-29` is the baseline.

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

### 2026-12-23

**What you notice when playing** (my own build; what a checkout gives you is explained in the [README](README.md)):

- **The movies are the game's own work now.** Until now FFmpeg decoded them through a small hook. Now Sony's movie library, which is part of
  the game, does it on a complete model of the console's picture chip. All 22 movies of the disc were compared with an exact decoder: no
  brightness or colour value is more than one step away.
- **A freeze is gone.** The game could stand still at any time, with a frozen picture. It was possible in every build so far, and I only found it by
  playing back a recorded session. The program interrupted the game in moments in which the game forbids it.
- **Sound and picture are exactly as long as each other.** The part of the console that makes the sound ran 2 to 4 % fast. The sound could
  come up to a second late, and small pieces of it were thrown away. Both are repaired, and the delay can no longer grow.
- **The controller is read once in every field, at the same moment.** Before, that moment wandered, and a movement could arrive one field
  earlier or later. While the game works with a memory card it is still a little later.
- **Loading and saving take their time**, about two seconds for a save and three quarters of a second to read the saved games. They used to take the game no time at all. As on the console, do not close the
  game while it says that it is saving: the file that it is writing would be lost.
- **It needs less than half of the processor time** for the game's own code. With other programs running at the same time the game stays closer to
  full speed. My build now needs a processor with AVX2 (Intel since 2013, AMD since 2015).
- **If you want the console's numbers down to the last bit, you can have them.** A PlayStation 2 rounds differently from a PC. A second build does it
  exactly the same way. It is slower, so it is a choice.

**For programmers.** [AE3_NOTES_2026-12.md](AE3_NOTES_2026-12.md) has the details, the measurements and the credits for each item.

- **IPU** (`ps2xRuntime/src/lib/ipu/`): every command, both DMA channels with their chains, and the three interrupts as levels.
- **Interrupts** (`EeScheduler`): no handler and no thread switch while the guest has interrupts off; a handler runs to its end before the next
  one, before the end of a time slice and before a thread that it has woken; lists of handlers in the order that ps2autotests recorded on consoles.
- **One clock for both processors:** remote calls and module starts run on the IOP beside the EE, and the calling thread sleeps until the packet that ends
  the call has come. IOP time is EE time divided by eight. The vertical blank comes from one signal.
- **Controllers and memory cards** are read at the speed that the driver sets for their bus. Before, every byte took 32 microseconds.
- **Sound output:** the buffer in front of the device plays a little faster when it runs full, as it already played slower when it ran low.
  `PS2X_AUDIO_OUT=null` runs all of it without a device.
- **Speed:** loads and stores with one comparison, the program counter stored only where something can see it, checkpoints that only count between two
  events of the console, and my build compiled with clang and a recorded profile.
- **Exact arithmetic** (`ps2_exact_simd.h`, `PS2X_EE_EXACT`, `PS2X_VU_EXACT=1`) after ps2float.
- **IOP:** LWR takes the word that the LWL in front of it is still loading.
- **Recordings of play from before this version go another way** when they are played back, because all these times have changed.
  `PS2X_INPUT_REPLAY_CARD_WAITS=1` lets an old recording wait while the game waits for a memory card.
- **An automatic check on GitHub:** Linux with GCC and clang, Windows with Microsoft's compiler, and all tests that need no game file.

Borrowed, with thanks: the registers and commands of the picture chip from ps2tek (PSI) and from reading PCSX2, whose IPU is based on mpeg2dec
(Aaron Holtzman, Michel Lespinasse); rules of the kernel's interrupt handling from Play! (Jean-Philip Desjardins); the rules of the float units from
ps2float (PCSX2 Dev Team, by way of parallel-ps2); console recordings from ps2autotests (unknownbrackets and contributors); how one thread serves
a queue of calls, and what the registers of the bus for controllers and cards mean, from the PS2SDK; times on that bus from psx-spx. No code was
taken except the arithmetic rules in `ps2_exact_simd.h`, which has ps2float's licence.

### 2026-12-22

Three weeks of work, published as one update. [AE3_NOTES_2026-12.md](AE3_NOTES_2026-12.md) has the details,
the measurements and the credits for each item.

- **Speed.** VU1 and VU0 programs can be translated ahead of time (`tools/vu_aot.py`), VIF1 work overlaps the game's
  own code, and the GS worker does far less copying. My build went from about a quarter of full speed to 60 fields
  per second in most scenes. The generated VU code comes from the game and is not included.
- **Correct EE timing.** A loop used to cost a flat 32 cycles per pass. Each basic block now adds its own cost at the
  PCSX2 team's per-instruction rates. This shortens loads and removes the sudden bursts of speed after them.
- **Instruction fixes**, most of them found by a differential checker: float compares in PS2 order (the monkey cars
  now drive), MIN.S/MAX.S, CVT.S.W, LQ/SQ alignment, PINTEH, PHMADH, MTSA/MFSA, VCLIPw (swimming), VCALLMSR and the
  VU0 random number instructions (effects in the right place).
- **Memory cards** are real devices on the SIO2 port. The game's own card modules run unchanged and need no
  console BIOS. The card authentication uses made-up keys; no Sony keys are included.
- **Fixes in the game:** Monkepedia no longer breaks the 3D graphics, Fortune Telling loads and shows the right date.
- **480p / 480i lock** (`PS2X_VIDEO_OUTPUT`), switched during play with F8.
- **Ten fixes from upstream PS2Recomp**, each credited to its author.
- **Tools:** controller recording and replay, a slowdown log, a session health log and a reference trace.
- **Opt-in tests** that run the retail IOP boot from your own BIOS and disc files (`ps2xIopRecomp`). No firmware is
  included, and the normal build does not use them.

### 2026-12-03

- **reape3 is now a research tool.** The PC version of Ape Escape 3 will be a native port built from the
  decompilation (github.com/Open-Ape/ae3-decomp), the way OpenGOAL and OpenRAC brought their games to PC. reape3
  stays as a recompilation for tracing and checking how the real game behaves. README intro updated. No code change.

### 2026-11-30

- **README brought up to date before going public.** The status table has the 2026-11-30 speed (about 28 % of
  PS2 speed in the menus, 25 % in the first stage), the roadmap describes the speed work done so far and the started
  decompilation (github.com/Open-Ape/ae3-decomp), and the related-projects section now explains plainly how my
  approach differs from Yuukii-i/ApeEscape3_Recomp and points players to that project for now. No code change.
- **New home and names.** The repository moved from `Enroobs/Open-Ape` to the new Open-Ape organization
  and is now called **reape3** (`github.com/Open-Ape/reape3`; GitHub redirects the old address). Open-Ape is the
  umbrella name, and the launcher will carry it; reape3 is the Ape Escape 3 recompilation. No code change.
- **VU1 eager path: stores in their own list, idle cycles skipped at program end** (`ps2_vu1_core.cpp`, with
  `PS2X_VU1_EAGER=1`). Stores now wait in a small list of their own and become visible at the same cycle
  boundary as before (issue + 1, before PATH1 reads its next quadword), without the general store pipeline's slot
  search and commit bookkeeping. When a program ends with nothing queued and no PATH1 transfer running, only the
  latency of eagerly applied writes and lazy flag entries is left; those cycles have no per-cycle work, so the
  flush moves the clock straight to the last of them instead of stepping each one (same final cycle count).
  Evidence: the three VU1 captures replay with 0 mismatches in all three modes; with the block cache (mode 2)
  37.1 / 33.5 / 38.7 -> 39.1 / 33.9 / 40.3 M VU cycles/s. One scripted game run (boot, hub, Warp Pad, first stage,
  threaded settings): 6,144 deferred jobs, 0 mismatches, no errors, about 0.5-1.5 points faster.
- **VIF1 / VU1 work on a worker thread, with the guest's view unchanged** (opt-in: `PS2X_VIF1_DEFER=1`, and
  `PS2X_VIF1_THREAD=1` for the thread). New `ps2xRuntime/src/lib/ps2_vif1_deferred.h`; implementation in
  `ps2_vif1_interpreter.cpp`; hooks in `ps2_memory.cpp`, `ps2_runtime.cpp`, `Kernel/Stubs/GS.cpp`,
  `Kernel/Stubs/Helpers/Support.h`.
  The rule (from a review in a second session): the guest must see exactly what it sees today, so nothing it
  can read may depend on host timing. At a channel 1 chain kick the chain is copied (as before) and the VIF1
  parser runs once in a registers-only pass, which produces every guest-visible value (VIF1 registers,
  the PATH3 mask, the INTC latch) without touching VU memory, running VU1 or sending GS data. The DMA then
  completes at once, as before. The full pass runs later from the saved parser state, on the EE thread or
  on a worker, and must end with exactly the registers the guest was shown; the guest's VIF1 register writes
  made in between are recorded and replayed after it, and the result must equal the guest's view again.
  The EE waits for the job at every access to what the job produces or consumes: VU1 memory, the VIF1 and
  GIF FIFOs, GS privileged registers, GIF register writes, the next channel 1 or 2 kick, every `sceGs*`
  library function, and a VIF1 reset while PATH3 is masked. Reads of VIF1 / GIF / channel registers are
  answered from the guest's view.
  How the design was chosen: a measurement mode (`PS2X_VIF1_OVERLAP=1`) showed that after each kick the game
  first reads VIF1_MARK, writes VIF1_FBRST, then polls D1_CHCR and VIF1_STAT, and only then (about 15-26 ms
  later in the hub) touches the GS CSR; so predicting those registers is what makes overlap possible at all.
  Found on the way: `VU1Interpreter::run` reset the VU1 block cache's state at the start of every run of
  either vector unit; with VU0 on the EE thread and VU1 on the worker that cleared VU1's record mid-run
  (crash during the intro movie in the first threaded run). It is now done for VU1 only. Queued jobs are
  bound to their PS2Memory (run before it is set up again, dropped when it is destroyed).
  Evidence (my game build): about 6,100 jobs per run, the comparisons above found no difference; boot, hub,
  Warp Pad and first stage played by a script without errors. Speed against the same build without the
  worker, one run each: menus 24.6 -> 27.8 %, first stage 20.8 -> 24.1 % of PS2 speed.
  Tests: every suite gives the same results as before in the default (synchronous) mode. With deferral on,
  suite PS2Memory stops in a test that inspects a GIF callback directly after a kick, from host code that no
  guest access orders: such host-side checks assume the synchronous mode, which stays the default.
- **VU1 block timing cache** (opt-in, `PS2X_VU1_BLOCKS=1` together with `PS2X_VU1_EAGER=1`).
  `ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp`, struct `Vu1Blocks`. When an instruction pair has to wait depends
  only on which registers and units are still busy, never on values. So for a straight run of pairs entered
  in a given timing situation, the wait before each pair is a constant. The first time a block is entered in
  a situation the reference loop runs it and records the waits; afterwards it is played with those waits and
  the per-pair ready-cycle bookkeeping is skipped. The instructions, the per-cycle commits and XGKICK run as
  before. Blocks end at taken branches, before XGKICK (its wait depends on data and is done dynamically), at
  the end of the program and after 64 pairs. The cache is bound to the interpreter and its decode cache.
  It keeps one record set per program image: games swap microprograms, and a returning program is
  recognised by comparing the whole image.
  Measured first: across three recordings, 71 / 11 / 67 block starts are entered in 85 / 11 / 79 distinct
  timing situations over 150,000-250,000 entries each (`PS2X_VU1_BLOCKSTATS=1` prints this).
  Evidence (the recordings are game-derived and not in this repository): replay mode 2 of my three captures
  (18,000 runs, boot, hub, first stage) gives identical registers, cycle counts, data memory and GS output;
  23.8 to 26.8 M VU cycles per second against 17 to 20 M for the eager path alone and 12.5 to 16.2 M for the
  reference path. In my game build one scripted run (boot, hub, Warp Pad, first stage) had no errors and
  correct frames; speed against the eager-only build, one run each: menus 18.5 -> 21.8 %, first stage
  14.9 -> 18.1 % of PS2 speed.
  Test: suite PS2VU1 run with `PS2X_VU1_EAGER=1 PS2X_VU1_BLOCKS=1` gives the same results as with
  `PS2X_VU1_EAGER=1` alone. Before I bound the cache to the interpreter it failed 3 more cases (a new
  PS2Memory can reuse an old one's address and code generation, so records were reused for another
  program); that cannot happen in the game, which has one of each, but it was a real hole.
- **Correction about the eager path (2026-11-29).** I described it as exact. It is exact for completed
  programs, which is what the replays check. Suite PS2VU1 with `PS2X_VU1_EAGER=1` fails 6 cases, all of which
  stop a program after 1 to 3 cycles and check that a result is not yet visible: eager writes VF / ACC at
  issue. In the game each VU1 run gets a budget of 65,536 cycles and the recorded programs finish in about
  450 to 4,000, so a run should not be cut off; that is not proven for every scene. It stays opt-in.
- **Three stale tests corrected.** I had not re-run every suite after the handler-stack move (2026-11-29) and
  the IPU model (2026-11-30), and both had been pushed with a test each still asserting the old behaviour:
  suite PS2GS "sceGsSyncVCallback runs as a scheduler invocation on its callback stack" expected the handler
  stack above 0x01F00000 (it is in kernel RAM now), and two PS2RuntimeExpansion tests of `sceIpuInit` expected
  the IPU reset bit to read back (the modelled unit clears it; they now check the latched IPU interrupt and
  that the unit is idle). With these, every suite passes when run alone except the two old failures noted
  below (one recompiler test, the crash in PS2SifRpc).
- **Automatic mipmap addresses (TEX1.MTBA)** (fixes missing / miscoloured windmill spokes and sails in the
  first stage with the GPU renderer). `ps2xRuntime/src/lib/gs/gs_frontend.cpp`: with MTBA set, a TEX0 write
  makes the GS compute the base addresses of mipmap levels 1 to 3 itself. The front end never did, so
  MIPTBP1 stayed stale. The CPU renderer has no mipmapping and always samples level 0, so it looked right;
  the GPU renderer (parallel-gs) samples the smaller levels for distant objects and read them from the
  stale addresses. `gs_gpu_backend.cpp` now sends TEX1 before TEX0 and re-sends MIPTBP1 after every TEX0
  write, because parallel-gs regenerates its own table on that write.
  The rule is the one PCSX2 implements (taken from a description of its source, no code copied): only the
  texture width counts, widths 32 to 1024 texels (512 for 32-bit formats), not depth formats, not on TEX2.
  It is not checked against a console. `PS2X_GS_MTBA=0` switches it off.
  Test: suite PS2GS, "TEX0 write with TEX1.MTBA generates the mipmap base addresses"; it passes, and
  fails with `PS2X_GS_MTBA=0`.
  How it was found: the user saw the windmills wrong. Running both renderers side by side on the same
  commands and texture memory showed a draw-side fault in the GPU path. I first suspected palettes; an
  audit and an experiment switch ruled that out. Printing the draw state of everything in the windmill's
  screen area showed mipmapped textures with MTBA set.
  Checked in my game build: brown spokes and white sails in four frames over 50 seconds, the same as the
  CPU renderer; the user confirmed it looks fine. Other distant objects and other stages were not checked.
  Diagnostics added on the way (GPU renderer, all opt-in): `PS2X_GS_GPU_VERIFY_DUMP_EVERY` /
  `PS2X_GS_GPU_VERIFY_DUMP_DIR`, `PS2X_GS_GPU_CLUT_AUDIT`, `PS2X_GS_GPU_CLUT_INDEXED_ONLY`, `PS2X_GS_GPU_BOX`.
- **Image Processing Unit (IPU) model** (fixes a white screen after choosing a stage at the Warp Pad).
  `ps2xRuntime/include/runtime/ps2_ipu.h` (new), glue in `ps2xRuntime/src/lib/ps2_memory.cpp`, interrupt
  delivery in `ps2_runtime.cpp`. The runtime used to store the IPU's registers and do nothing else. Ape
  Escape 3 decodes MPEG-compressed pictures with the IPU while warping to a stage and waits for the unit's
  interrupt, so the game sat on a white screen forever.
  Modelled: BCLR, IDEC, BDEC (intra macroblocks), FDEC, SETIQ, SETVQ, CSC, SETTH, the two FIFOs, DMA
  channels 3 and 4, INTC 8. Not modelled: VDEC, PACK, non-intra BDEC, dithering, scratchpad transfers; each
  prints a `NOT MODELLED` line and ends the command with the error flag.
  Written from the MPEG-2 specification and the public description of the IPU. PCSX2's source was not
  copied.
  Afterwards I compared the model with a description of what PCSX2 does and aligned three details (BCLR and
  a reset raise the IPU interrupt; a pixel below the first threshold becomes zero; the SGN bit). Four
  deliberate differences remain and are listed at the top of `ps2_ipu.h`; neither side is proven against a
  console.
  Test: `ps2xTest/src/ps2_ipu_reference_test.cpp`, driven by `ps2xTest/reference/ipu_reference.py`. FFmpeg
  encodes a synthetic noisy picture eleven ways (MPEG-2 coefficient tables B-14 and B-15, linear and
  non-linear quantiser scale, alternate scan with field DCT, 10-bit DC precision, a custom matrix, MPEG-1)
  and decodes it again; the test decodes the same streams macroblock by macroblock with BDEC and compares
  every sample. Worst difference: 1 (two different inverse DCTs). IDEC output equals BDEC + CSC. A control
  run with the matrix loaded in the wrong order fails, as it must.
  Limits of that evidence: nothing was compared with a console. The game uses IDEC, which the test checks
  against FFmpeg only through the BDEC + CSC equality. The colour conversion constants, the inverse DCT
  rounding and several edge behaviours follow public documentation (list at the top of `ps2_ipu.h`). The
  test streams use at most 80 of the 113 codes of table B-14 and 71 of table B-15.
  Checked in my game build: a scripted run walks to the Warp Pad and confirms; the warp sequence plays and
  the first stage loads. Nothing in the stage was played.
  Diagnostics: `PS2X_IPU_TRACE=1`, `PS2X_IPU_DUMP=<dir>`.

### 2026-11-29 (after finding Yuukii-i/ApeEscape3_Recomp)

- **Handler stacks no longer live in game memory** (fixes a black screen when entering the hub's shopping
  area). `ps2xRuntime/src/lib/ps2_runtime.cpp`: the stacks the runtime runs guest interrupt and callback
  handlers on were carved out of the game's memory, just below the root thread's stack. The game keeps its
  2 MiB disc streaming buffer exactly there, so handler frames overwrote a few dozen bytes of whatever file
  was streaming through it. The shopping area's pack is large enough to pass through those bytes: its
  compressed data was damaged, the game's in-place unpacking came out 94 bytes short, and the texture list
  ran off its end. The stacks are now in kernel RAM below the game image (0x000A0000 to 0x00100000, 24
  stacks), where the console keeps its own.
  Test: `ps2xTest/src/async_stack_regression.cpp` (target `ps2x_stack_regression`), rewritten for the new
  placement; it fails before the change and passes after it. The earlier version of that test asserted the
  old placement.
  How it was found: I ran into the black screen while playing. The route was then scripted, the compressed
  file captured as delivered together with a memory snapshot, the file unpacked with zlib on the host, and
  the two compared.
  The disc data and the game's unpacker were both correct; the streaming buffer differed from the delivered
  data in two places, each holding handler stack frames. I first suspected the 64-bit branch fix and then
  the timing of the disc reads; a run of the pre-fix build and an ordered event log ruled both out.
  Checked in my game build: the scripted route now enters the shopping area. Nothing beyond its first text
  box was played.
- **VU1 record / replay harness and a first exact speed-up.**
  `ps2xRuntime/include/runtime/ps2_vu1_capture.h`, `ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp`:
  `PS2X_VU1_CAPTURE=<file>` records VU1 microprogram runs (registers, program, data memory before; registers,
  cycle count, data-memory hash and a hash of the GS output after); `vu1ReplayCapture()` re-runs them and
  compares everything. `PS2X_VU1_REPLAY=<file>` makes the runner replay a capture, print timing and exit.
  With that in place, `PS2X_VU1_EAGER=1` enables an alternative register path: VF / ACC writes are applied
  at once instead of being queued, and flag writes are applied lazily, while stall timing, stores, integer
  registers and Q / P stay on the exact path. Programs containing the one instruction form that reads VF
  lanes it does not declare stay on the reference path. On my two captures (12,000 runs, 3 programs) the
  eager path gives identical registers, cycle counts, data memory and GS output, and is 27 to 41% faster in
  replay; in the game the hub went from about 13.6% to 16.5% of real speed. It is off by default. The
  captures are game-derived and are not in this repository, so the replay test only runs when
  `PS2X_VU1_REPLAY` points at a capture.
- Smaller items: `PS2X_HOST_CONTROLLER_OFF=1` makes a run ignore physical controllers (`ps2_pad.cpp`; a
  controller is read by every running copy of the game, which steered an unattended test run once);
  `PS2X_TEST_SUITE=<name>` runs one test suite (`ps2xTest/include/MiniTest.h`); diagnostics
  `PS2X_AE3_CALLDUMP`, `PS2X_DUMP_RAM`, `PS2X_DUMP_IOP_WRITES`, a per-frame integrity check for
  `PS2X_WRITE_WATCH`, and two switches that turn the IOP heap and RPC priority changes back off
  (`PS2X_IOP_HEAP_GAP=0`, `PS2X_IOP_RPC_PRIORITY=0`).
- Found by running each test suite on its own: the full test program crashes in one old RPC test, so the
  suites sorted after it had not been running in full runs. Run alone, every suite passes except that test
  and one old recompiler test.
- In my game build only (not in this repository): 1,388 game functions that the function map lacked were
  recovered from the unmapped stretches of the game's code, after a pause-menu entry jumped to one of them.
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
