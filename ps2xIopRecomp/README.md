# Private IOP feasibility test

Two private executables test a reduced boot (G1) and the retail reset path
through the cold SIF exchange (change 28). A third executable compares
the static path to the reference CPU. The public tests need only authored
data. No local media is included. Keep all generated objects, maps, traces,
manifests and executables private.

## Public tests

In a Windows x64 Native Tools PowerShell with MSVC, Ninja, CMake and Python
3.10 or later, run from the checkout root.

```powershell
cmake -S . -B ../build-ae3/strict -G Ninja -DREAPE3_STRICT_IOP=ON -DCMAKE_BUILD_TYPE=Release
cmake --build ../build-ae3/strict
ctest --test-dir ../build-ae3/strict --output-on-failure
```

The usual build still runs the reference interpreter. To configure those
existing targets alongside the strict tests, also set
`-DREAPE3_BUILD_IOP_REFERENCE=ON`. The comparison stays in another process.
A strict test never falls back to the interpreter.

## Local G1

Use your own US SCPH-39001 (1.60) or SCPH-77001 (2.20, 2006-02-10)
primary ROM0 and unmodified US SCUS_975.01 ISO. Rebuild the private
translations for each ROM0. The generation key and the run-time check
both include its full digest. No console name or folder selects firmware.
Set `$rom` and `$iso` to the two original file paths. The setup process leases
them for reading, checks full SHA-256 digests, inventories 61 IRXs and raw
IOPBOOT, and selects five IRXs. It writes private output beneath
`%LOCALAPPDATA%\reape3\private-builds`. Use a local unsynced directory and
local MSVC tools with remote compilation and cache uploading disabled.

```powershell
python -B ps2xIopRecomp/offline.py inventory $rom $iso
$private = python -B ps2xIopRecomp/offline.py build $rom $iso
if ($LASTEXITCODE) { throw "Private build failed" }
& "$private/reape3-strict.exe" $rom $iso *> "$private/test.log"
if ($LASTEXITCODE) { throw "G1 failed" }
Get-Content "$private/test.log" -Tail 1
```

The runner checks the build identity and hashes the selected files again
on the same read-only handles used to supply guest data. A new profile
or source revision requires an offline rebuild. The final line should read
`G1 PASS`. A failure is a stop. No card image or save is needed.

## What G1 measures

A test-only MIPS program loads and relocates SYSMEM and LOADCORE. LOADCORE
loads the remaining modules and patches imports in RAM. Every translated
entry is a native function. The dispatcher checks guest code against
the original payload and its predicted relocations. Import jumps require a
live matching export and an intact delay word. There is no runtime instruction
decoder. The trace reports hexadecimal PCs, registers and guest cycles.

The EE peer only accesses flag registers. The test checks live interrupt
registration, withheld readiness, halfword BCR, CHCR, SMFLG, flag masks,
and return to the guest caller under two placements and two budgets.
Missing INTRMANI, a failed BD6 probe, a damaged fixup, omitted SIFMAN code
and a stale input digest must prevent completion.

## Local retail boot and comparison

Use the same tools, original inputs and private output policy as G1. Run
these commands from the checkout root. Keep the logs in the private folder.

```powershell
$private = python -B ps2xIopRecomp/offline.py retail $rom $iso
if ($LASTEXITCODE) { throw "Retail build failed" }
& "$private/reape3-strict.exe" $rom $iso *> "$private/retail.log"
if ($LASTEXITCODE) { throw "Retail boot failed" }
Get-Content "$private/retail.log" -Tail 1
$comparison = python -B ps2xIopRecomp/offline.py compare $rom $iso
if ($LASTEXITCODE) { throw "Comparison build failed" }
& $comparison $rom $iso *> "$private/compare.log"
if ($LASTEXITCODE) { throw "CPU or bus mismatch" }
Get-Content "$private/compare.log" -Tail 1
```

Expect `Cold SIF handshake PASS` and `Differential PASS`. The strict link
map admits four machine units, two card device units, the test driver and
56 offline translations (RESET, IOPBOOT, 33 ROM modules, 16 update
modules and five authored test programs). The executable reads guest data from the leased media. ROM bytes,
generated sources, executables and traces must stay off Git and out of
shared build caches. There is no runtime decoder or interpreter fallback.

* **Dual RESET** starts both processors at the 77001 ROM reset vector.
  It checks the guest's scratchpad setup, Graphics Synthesizer timing
  writes, RDRAM clock measurement, four F430 poll sites and the first
  unresolved F440 data read.
  See [EE boot](#ee-boot).
* **Cold boot** starts at RESET, reaches IOPBOOT with boot info 0, runs
  EECONF, IGREETING and SIFCMD and waits in SIFMAN. The EE withholds MSFLG.
* **Cold SIF** repeats RESET with three independent EE inputs. The test
  peer can send commands to SMCOM and observe EE DMA. It cannot supply
  guest replies. With no command, EESYNC runs but no reply arrives. With
  INIT_CMD alone, the guest sends a 24-byte SET_SREG for register 0 with
  value 1. Only sending INIT_RPC as well lets CDVDFSV resume after its
  guest RPC wait. Each CPU has separate EE memory and interrupt handling.
  This covers the initial ROM exchange with an authored peer.
* **Alternate boot list** enters IOPBOOT directly with `a0=2, a1=2`. It
  reaches ADDDRV and optionally verifies the first ROM1 load.
* **Guest reset and UDNL** runs automatically with the explicit 77001 pair.
  It starts at RESET. An authored EE peer sends the two cold requests and
  the SIF reset command to the guest's command buffer. The guest selects
  IOPBTCON2, probes ROM1, starts SIO2MAN and MCMAN, and runs ROM UDNL.
  The test checks entry into all sixteen disc modules, the version and
  power-off cancel transactions, and the replacement SIFMAN's new SMCOM
  and SMFLG writes. Three new trials vary the requests after the reboot.
  Only the full exchange resumes CDVDFSV and registers nine RPC servers.
  Retail EE startup and a title-issued reboot remain open.
* **Disc read** boots an authored client through SYSMEM and LOADCORE.
  Retail CDVDMAN submits a read of logical sector 3440 and handles IRQ 2.
  The fixture verifies all 2,048 bytes against the start of IOPRP300.IMG
  on the leased ISO. The empty-drive control leaves the destination clear
  and checks the guest's no-disc error after synchronization.
* **SIO2 DMA** uses a separate authored guest. It registers virtual interrupt
  `2D` with retail INTRMAN, programs a single absent-card probe, and waits.
  The handler must observe the received word and run once. The comparison
  counts 36 words in each direction, including the transfer padding.
* **Kernel clients** use an authored bootstrap and IRX. The retail kernel
  links STDIO, schedules two workers, services interrupts, alarms and
  synchronization, manages a heap and reads ROM through IOMAN. Guest
  MODLOAD then transfers to IOPBOOT with boot info 1. That transfer retires
  previous RAM mappings and pending events. Guest code installs fresh
  vectors and reaches SIFMAN again. A separate copy test verifies a small
  IOPBOOT routine in RAM and rejects a changed word.

The comparison executable links `IopCpuCore` and supplies a second instance
of the same hardware model. Each step checks PC, GPRs, HI/LO, COP0,
pending loads, taken branches and ordered data transactions including
cycle, PC, address, direction, lanes and value. Fetches are checked by PC
and the static image verifier. A disagreement stops the run. Matching
traces establish CPU agreement on these paths. Both CPUs share the device
rules and initial conditions, so device accuracy needs independent evidence.

## DMA checks and credits

The authored tests exercise both register banks through the bus. Slice
requests move at most one word per tick. A stalled device must hold its
request until granted. The lower priority number wins, with ties going
to the higher channel. A continuous slice keeps the grant until its block
ends. Timing and contention with the CPU still need hardware measurements.
The tests include disabled starts, byte lanes, a zero block size encoding
65,536 words, cancellation and an out-of-RAM beat after a valid write.
Only the three observed zero stores at the extra slot after channel 12
are accepted. No USB transfer is implied.

**Martin "nocash" Korth and the PSX-SPX maintainers** documented the
[original channel layout](https://psx-spx.consoledev.net/dmachannels/).
We used **psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/)
for IOP address widths, slice semantics, reset DPCR and arbitration.
The [PS2SDK team's DMACMAN](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/dmacman/src/dmacman.c)
helped cross-check the channel addresses. The retail initialization
sequence was measured locally.

The interrupt tests cover both DICR banks, separate acknowledgments,
slice and end flags, global and per-channel masks, bus error and reboot.
We assume DMACINTEN starts at 1. PS2tek describes the two control bits.
The IRQ 3 rising edge and master gating follow the PSX-SPX description.
**Marcus R. Brown** and the **PS2SDK contributors** documented the
[interrupt numbers and handler ABI](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/intrman/include/intrman.h)
used by the authored guest. IRQ `27` is reserved for the DMA bus error.

The strict link reuses the project's standalone card and virtual device
code. The [existing SIO2 implementation](../ps2xIOP/src/emulator/devices/iop_sio2.cpp),
based on **TaylorNAlbarnaz**'s [controller work](https://github.com/TaylorNAlbarnaz/PS2Recomp/commit/ac9efa070638ad3b3accd284de6f898d5ab271d1),
informed SEND3 routing, padding, status and provisional serial delay.
The new path clocks one equal-length card frame with two 144-byte DMA
blocks. Tests cover absent media, an attached read-only fixture, IRQ 17,
abort and reset. Full lists, PIO, pads, authentication and guest filesystem
acceptance remain separate work. No image file is opened.

### SIF1

EE channel 6 reads the attached EE RAM in quadwords. IOP channel 10
arbitrates for the destination one word at a time. EE and IOP completion
flags are separate. The authored vectors exercise both start orders,
FIFO saturation, IRQ before end, partial last quadwords, cancellation
and address faults. Supported sends are normal and REFE, CNT, REF or END
chains without TTE. Aborting an active pair drops its pending FIFO data.

**psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/) informed
tag fields, D_STAT and the two interrupt enables. The **PCSX2 team**'s
[SIF1](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/Sif1.cpp) and
[FIFO](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/Sif.h) informed
the 128-word capacity and four-word IOP header. This profile assumes
whole EE quadwords on the wire, writes the exact declared word count,
and consumes the remaining lanes as padding. PCSX2 masks the low two
count bits. Non-quadword counts, independent tag IRQs, pair cancellation
and the provisional transfer rates still need hardware confirmation.

### SIF0

IOP channel 9 fetches each descriptor through the shared arbiter and
advances TADR by 16. EE channel 5 accepts destination tags and drains
quadwords into checked EE RAM. D_STAT bit 5 latches after the final
write. The authored tests exercise both start orders, delayed mask
enable, two chained destinations, a stalled sender and an invalid range.

The **PS2SDK contributors**' [SIFMAN](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/sifman/src/sifman.c)
informed the paired descriptor layout. We adapted the **PCSX2 team's**
[SIF0](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/Sif0.cpp) and
[FIFO](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/Sif.h) model of
padding. The EE tag occupies the first half of a quadword. Its upper
half reads the next two words, so the last descriptor needs eight
readable bytes after it. A short data quadword retains the untouched
lanes of its predecessor. This behavior still needs a hardware trace.

### EE boot

Change 40 translates the first EE instructions from the verified 77001
RESET and RDRAM images. RESET chooses its path from CP0 PRId. We used the
**Rust Console contributors**' [model field](https://rust-console.github.io/ps2-bios-book/md/2_bootloader.html),
the **PS2 Developer Wiki contributors**' [M-chassis](https://www.psdevwiki.com/ps2/Chassis_types),
[EE+GS revisions](https://www.psdevwiki.com/ps2/EE%2BGS) and [Deckard revision](https://www.psdevwiki.com/ps2/IOP),
and **SP193 and the PS2Ident contributors**' [revision decoding](https://github.com/ps2homebrew/PS2Ident/blob/master/src/ident.c#L695-L715).
The slim profile uses EE `2E42` and IOP `30`. The 39001 keeps IOP `1F`.

We adapted **wisi**'s [F500 measurements](https://www.psx-place.com/threads/request-im-collecting-info-about-ps2-consoles-revisions.23276/page-3)
as a two-bit latch. **Sony Computer Entertainment**'s
[EE Core User's Manual](https://www.scribd.com/document/784545177/EE-Core-Users-Manual)
and **psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/) informed
the scratchpad mapping, CP0 timer and ROM access checks. Only the guest's
global 16 KiB scratchpad mapping is supported. Other TLB entries stop.
Each ROM fetch is checked against its leased source. Untranslated PCs stop.
Both comparisons run the same offline EE code at eight scalar instructions
per IOP tick. Only the IOP has an independent interpreter comparison.

Change 41 follows the RDRAM program through two clock samples. We use
the **PS2SDK contributors**' [NTSC mode](https://github.com/ps2dev/ps2sdk/blob/master/ee/graph/include/graph.h),
[HBlank rate and timer fields](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/include/timer.h#L42-L55)
and **Sony Computer Entertainment**'s [EE+GS frequency](https://www.psdevwiki.com/ps2/images/5/5a/030421be.pdf#page=2).
**psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/) informed
the six GS register addresses and the timer's external clock. Both processors
receive the same nominal 15,734 HBlank edges per second in the NTSC trial.
The control withholds edges. The guest stays in its first polling loop.
Only rising edges are modeled. Pulse width and phase remain uncalibrated.

We used **PS2SDK contributors**' [halfword definitions](https://ps2dev.github.io/ps2sdk/iop__regs_8h.html)
and **PS2 Developer Wiki contributors**' [expansion notes](https://www.psdevwiki.com/ps2/ROM/Contents)
to record writes at `BF801470` and `BF801472`. The external device is
unidentified. These latches provide no readback.

Change 42 follows the serial output and TLB initialization through the
first memory-controller poll. We adapted **wisi**'s [EE SIO measurements](https://es.scribd.com/document/374688144/PS2-EE-SIO-Info)
and **Marcus R. Brown and the PS2SDK contributors**' [FIFO bits](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/include/sio.h#L55-L76)
and [baud and transmit logic](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/src/sio.c#L32-L73).
The disconnected port drains the eight-byte transmit FIFO at the modeled
8N1 frame rate. Nothing is printed or sent to a host serial port.
The guest clears and rewrites 48 TLB entries. We retain the table and
support access through direct segments and the restored scratchpad only.

**Minmei**'s [register inventory](https://www.neperos.com/article/q5ymg5047dd0981b)
helped locate the controller outputs. Change 42 stopped after four guest
writes, at the first load from `B000F430`.

### RDRAM polling and data

Change 43 uses **Sony Computer Entertainment**'s [instruction semantics](https://studylib.net/doc/28989088/ee-insns)
and [interrupt rules](https://docs.alexrp.com/mips/ee.pdf#page=74).
Only the verified slim ROM loads below can observe F430. **INFERRED**
from the firmware loops, bit 31 eventually clears. The first sample and
latency are unknown. Each LW sign-extends into bits 63..32 and preserves
bits 127..64. After four NOPs, BLTZ uses bit 63. The translator checks
that back edge. The runtime tags bits 30..0 until overwrite and rejects
any other read of the tagged register. Status stays at `70400000` with
IE and EIE clear. The reset experiment has no NMI, debugger or context
switch. An unresolved access stops before retirement.

| Load PC | Lifetime of the undefined bits |
| --- | --- |
| `9FC42A48` | The branch slot shifts v0 into v1 on both paths. |
| `9FC42AC0` | A retry replaces v1. After JR, four checked callers overwrite it at `9FC42A48`, `9FC41538` or `9FC42958`. The stack saves omit v1. The nonzero divisor annuls the BREAK slot. |
| `9FC42968` | The branch slot replaces v0 from zero on both paths. |
| `9FC42A08` | A retry replaces v0. On exit, v0 remains tagged up to the unresolved F440 load in the JR slot. |

The differential test compares every EE retirement with zero versus
all ones or alternating bits in the tagged field. At each of 0, 1 and
512 extra busy samples per loop the defined traces agree across fills.
More polls change CP0 Count, serial and HBlank timing, IOP counters and
execution progress. These are sensitivity tests. Neither bus port has
general readback.

The [PS2 Developer Wiki contributors](https://www.psdevwiki.com/ps2/DRAM)
identify Samsung K4R271669F on GH-051. We used **Samsung Electronics**'
[F-die component sheet](https://dtsheet.com/doc/304125/samsung-k4r271669f)
and [Direct RDRAM Device Operation](https://www.datasheetarchive.com/datasheet/Direct%20RDRAM/Samsung-Electronics?version=1)
v1.11, tables 24–26 and figures 28–32, to interpret the serial INIT
probe. They describe the device side. We could not establish the EE
controller's handling of the command and the six response bits the
caller compares. **psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/)
provides an emulator cross-check only. Both machines stop at `9FC42A30`
on the word read from `B000F440` with the pending return to `9FC42410`
intact. No data, RAM size or launch arguments are supplied.

### EE checkpoints

Change 31 added a second cold peer. Its first EE caller used JALR
through the selected KERNEL's own table for SifSetReg and SifGetReg.
The offline compiler follows both handlers and their direct callees
and emits native code at each reachable PC. The runner verifies each
executed word against the leased image or authored client. A missing
translation, modified instruction or unknown device access stops execution.

The caller writes MSCOM and MSFLG, polls SMFLG for CMDINIT and reads
SMCOM from the IOP. The comparator checks both EE states and all four
registers at IOP boundaries, then compares final EE memory. The fixture
starts with 2 MiB of EE RAM, an empty stack and a direct call into the
kernel. It uses eight scalar EE steps per IOP tick. The two runs share
the same EE implementation. They test the register interface and IOP
agreement. Changes 32 and 33 extend that fixture below.

**psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/) and
**NamasteJasutin**'s [BIOS layout](https://github.com/NamasteJasutin/ps2-bios-ghidra)
informed the KERNEL load address. The **PS2SDK contributors**'
[syscall numbers](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/include/syscallnr.h)
and [register IDs](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/include/sifdma.h)
identify the table slots and flags used by the caller. We located the
table through both dispatch paths in the selected ROM0.

### EE kernel DMA

Change 32 extends that caller with the kernel's SIF1 queue initializer,
SifSetDChain, SifSetDma and SifDmaStat. It constructs an INIT_CMD packet
in EE RAM and submits it to the address read from SMCOM. After the first
tag fetch, the client suspends the EE DMAC, polls the returned ID, resumes
the controller and polls to completion. The test requires pending status
0 with positive QWC, then status −1. It checks both D_STAT bits and the
guarded SIF0 SET_SREG. The second send must get a distinct ID. The client
polls and acknowledges D_STAT with the interrupt masks clear. Delivery
through the EE interrupt vector is still open.

**psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/) identifies
the two variable-direction channels and the disable registers. The US
kernel starts SIF1 with DIR clear. SIF0 and SIF1 keep fixed directions.
The 39001 retains the assumed D_ENABLER value `1201`. The 77001 uses
`4111` from the **GH-051-02 contributor**'s [January 2024 US 77001 PS2Ident report](https://www.psx-place.com/threads/request-im-collecting-info-about-ps2-consoles-revisions.23276/page-10).
The report describes a modified console with matching ROM and chip
revisions. We use it as a documented board profile. **wisi**'s
[register experiments](https://www.psx-place.com/threads/request-im-collecting-info-about-ps2-consoles-revisions.23276/page-3)
informed the writable byte at bits 23–16. Bit 16 suspends the EE channels
while the IOP can still use its FIFOs. We adapted **Marcus R. Brown** and
the **PS2SDK contributors**' [command setup](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/src/sifcmd.c)
and [descriptor layout](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/include/sifdma.h)
to an authored EE test with zero, one or two requests. The ROM kernel
builds the DMA tags and supplies the IDs and status values.

### EE syscall vector

Change 33 routes all five SIF calls through SYSCALL. The authored caller
sets v1 following the **PS2SDK contributors**' [assembly stubs](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/src/kernel.S).
We used **psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/)
for the normal exception vector, Cause, Status, EPC and ERET. At
`80000180` the selected kernel reads its own exception table. Its
syscall handler chooses the stack and service, advances EPC and returns.
The compiler uses table entries as translation roots. It never chooses
the service at run time. The peer checks EXL and Cause on entry and
requires each return to resume at EPC + 4 with EXL clear.

The SIF1 queue initializer still runs by direct call. The test rejects
nested, bootstrap and delay-slot syscalls. It covers neither the EE
interrupt vector nor startup through EELOAD and the title's entry point.
The eight-step ratio is a test schedule. Hardware timing remains open.

### Authored DMA peer

The strict hardware interface takes caller-supplied tickets and physical
EE tag addresses. The 16-entry queue reports queued, active, complete,
cancelled or faulted requests. Retiring an epoch clears old tickets.
Completion means the EE has sent the chain. IOP receipt can still be
pending. The next chain waits for acknowledgment of D_STAT bit 6.
An enabled EE interrupt yields before the next IOP instruction. The
owner services it at an EE checkpoint without re-entering guest code
from a DMA write. Ticket capacity and acknowledgment ordering are test
policies. These tickets have no guest syscall ABI. The development EE
runtime and its synchronous compatibility veneers remain separate.

For the cold test we adapted the packet descriptions in **psi-rockin**'s
[PS2tek](https://psi-rockin.github.io/ps2tek/) and the flag sequence in
**Marcus R. Brown** and the **PS2SDK contributors**'
[EE SIFCMD](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/src/sifcmd.c)
to two EE REFE chains. The [PS2SDK IOP startup](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/sifcmd/src/sifrpc.c#L43-L83)
helped explain why the retail notification precedes the RPC wait.
The tests check the guest's DMA writes, guards and return to CDVDFSV
independently of that notification.

An additional private diagnostic used **Marcus R. Brown** and the
**PS2SDK contributors**' [IOP control sequence](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/src/iopcontrol.c)
and [reset packet layout](https://github.com/ps2dev/ps2sdk/blob/master/common/include/sifcmd-common.h)
to send an authored reset request over the same DMA pair. Both CPUs
reached ROMDRV's read at `BE000000` after IOPBOOT selected boot info 2.
The retail EE launch path and reboot handshake still require separate
verification.

### Selecting ROM1 at run time

Set `$rom1` to your own complete DVD chip dump. Supply it only at run time,
after ROM0 and the disc. ROM1 is data only. The supported pairs are

| Verified US ROM0 | Required DVD ROM | Identification |
| --- | --- | --- |
| SCPH-77001 2.20 A | 4 MiB universal 3.11 | SHA-256 |
| SCPH-39001 1.60 A | 2 MiB 2.12U | SHA-1, positive private test unavailable |

```powershell
& "$private/reape3-strict.exe" $rom $iso $rom1
& $comparison $rom $iso $rom1
```

The runners verify ROM0 and the disc by SHA-256 and require the catalogued
ROM1 size and matching digest on a read-only lease. A partial filesystem dump,
a different model or a modified file fails selection. No adjacent file is
opened automatically. Omitting the third argument skips the optional
ROMDRV check. Any guest access to unmounted ROM1 stops with a diagnostic.
The test follows ADDDRV into ROMDRV and checks the first pending load
against the selected image without printing the data. ROM1 bus events
retain addresses and masks with the value field redacted.

**SP193 and the PS2Ident contributors** describe [whole-chip dumps and DEV1](https://github.com/ps2homebrew/PS2Ident).
We used the [PS2 Developer Wiki contributors' chip table](https://www.psdevwiki.com/ps2/ROM)
to pair the North American G chassis with DVD 2.12U, the
[No-Intro catalog via Spludlow](https://data.spludlow.co.uk/no-intro/no-intro/Sony%20-%20PlayStation%202%20-%20BIOS%20Images%20%28DoM%20Version%29/ps2-dvd-212u-20011022-131433)
for size and digest, and the [PCSX2 team's address map](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/Memory.cpp)
to cross-check the base. The IOP maps only the verified chip extent
at `1E000000` and its cached and uncached aliases. No mirrors are assumed.

ROM1 remains required for this reset. **SP193 and the PS2Ident contributors**'
[ROM driver](https://github.com/ps2homebrew/PS2Ident/blob/master/romdrv/src/romdrv.c#L272-L339)
helped identify the directory and EXTINFO fields. On both supported ROM0s,
ROMDRV uses the directory length to compute a guest pointer. On the slim,
the three registration words still differ at the SYSMEM handoff between
the verified DVD and an invalid directory in a private experiment.
By the updated CDVDMAN checkpoint RAM agrees, but the DVD base and delay
registers still differ. We identified them using **Wisi's**
[SSBUSC map in PS2SDK](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/ssbusc/include/ssbusc.h#L151-L156).
Even an incomplete signature can change probe timing. No absent-device
value is assumed and there is no fill option.

For the slim, we used **No-Intro** via Spludlow for the [US 2.20 A identity](https://data.spludlow.co.uk/no-intro/no-intro/Sony%20-%20PlayStation%202%20-%20BIOS%20Images%20%28DoM%20Version%29/ps2-0220a-20060210-142424)
and [DVD 3.11 model list and SHA-1](https://data.spludlow.co.uk/no-intro/no-intro/Sony%20-%20PlayStation%202%20-%20BIOS%20Images%20%28DoM%20Version%29/ps2-dvd-311-20041201-130937).
[The BIOS Database](https://biosdb.github.io/The-Bios-Database/m/sony.html)
corroborates ROM0. We measured SHA-256 on the matching complete DVD.
The slim EECONF adds one sysclib import. Its i.LINK probes follow the
[PS2 Developer Wiki EECONF notes](https://www.psdevwiki.com/ps2/index.php?title=ROM%2FContents)
and [PS2SDK register map](https://github.com/ps2dev/ps2sdk/blob/master/common/include/iop_regs.h).
We adapted **PCSX2 contributors**' [FireWire register observations](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/FW.cpp)
to a disconnected controller with immediate PHY access and idle interrupts.
The node and revision values are assumptions for this model. No physical
77001 timing or Deckard behavior is established. The slim kernel uses
syscall table +`15500`, exception table +`15900` and queue init +`63A8`.

### Optical drive

We used the **PS2SDK contributors**' [CDVDMAN ordinals](https://github.com/ps2dev/ps2sdk/blob/master/iop/cdvd/cdvdman/include/cdvdman.h)
and [disc modes and errors](https://github.com/ps2dev/ps2sdk/blob/master/common/include/libcdvd-common.h)
to write a small guest caller and check its results. The **PCSX2 team's**
[CDVD controller](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD.cpp)
and [drive definitions](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD_internal.h)
informed the byte lanes, command arguments, error codes, status flags
and nominal 675 sectors per second at 1x. The strict device exposes each
word to DMA channel 3 and waits for the arbiter. It posts the drive
interrupt one tick after the last grant. That ordering and the fixed
sector interval are provisional. Seek and rotation need calibration.

This covers N-command 06 with 2,048-byte sectors on a single read-only
PS2 DVD, volatile S-command configuration, version, clock, tray acknowledgment,
BREAK, short parameters, invalid extents and end of media. Other commands
stop. Following the PCSX2 team's controller model, status at `1F40200B`
accumulates drive states until S-command 05 acknowledges the tray state.

The reset fixture adapts the **PS2SDK contributors**'
[SifIopReboot and SifIopReset](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/src/iopcontrol.c)
for the EE input. Their [UDNL boot sequence](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/udnl/src/udnl.c)
informed the handoff check. Guest CDVDMAN requests sectors 16, 257, 261,
3440 through 3575 and the final sector again. The observer compares every
DMA word with the leased disc. It never supplies file contents to UDNL.

The **PS2SDK contributors**' [SYSMEM and LOADCORE sequence](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/udnl/src/udnl.c#L804-L845)
informed the replacement boundary. The live call at ROM UDNL +`A68` must
retire its delay slot and reach `890` with the matching link. The machine
checks every initialized word against the relocated disc SYSMEM before
retiring the old RAM mappings. It preserves the caller so the guest can
return and load LOADCORE. No host code relocates guest memory.

Expect `Guest reset through updated EESYNC PASS` in each trial. After the
disc SIFMAN publishes a command buffer and all three readiness bits, the
peer verifies that the old DMA tickets have expired. It arms a different
reply buffer in the same EE memory. With no request the buffer stays empty.
INIT_CMD alone receives SET_SREG. Only adding INIT_RPC lets disc CDVDFSV
return from initialization. The observer checks each live server descriptor
and the replacement image containing its callback.

We used **Marcus R. Brown and the PS2SDK contributors**'
[SIFCMD ordinals](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/sifcmd/include/sifcmd.h#L34-L44),
[initialization wait](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/sifcmd/src/sifrpc.c#L43-L84)
and [server registration](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/sifcmd/src/sifrpc.c#L436-L456)
to distinguish a ready notification from a completed wait. **uyjulian and
the PS2SDK contributors**' [CDVDFSV registrations](https://github.com/ps2dev/ps2sdk/blob/master/iop/cdvd/cdvdfsv/src/cdvdfsv.c#L223-L246)
helped identify the services. The guest provides the actual IDs, descriptors
and callbacks. The observer never answers an RPC.

**SP193**'s [extended CDVD interface](https://github.com/ps2dev/ps2sdk/commit/6fe21f8655dad9d262c2c40a76ad8d723a0b6bee)
and the **PS2 Developer Wiki contributors**' [command table](https://www.psdevwiki.com/ps2/S-Commands)
identify power-off cancellation. We adapted **uyjulian and the PS2SDK contributors**'
[CDVDMAN implementation](https://github.com/ps2dev/ps2sdk/pull/672).
[S-command 1B](https://github.com/ps2dev/ps2sdk/blob/master/iop/cdvd/cdvdman/src/cdvdman.c#L7290-L7296)
takes no parameters. Its sole status byte is [SCECdErNO, 00](https://github.com/ps2dev/ps2sdk/blob/master/common/include/libcdvd-common.h#L64-L68)
on success. [Startup retries](https://github.com/ps2dev/ps2sdk/blob/master/iop/cdvd/cdvdman/src/cdvdman.c#L4683-L4689)
on any nonzero status. This profile has no pending front-panel power
request. A cancel leaves it idle. The strict bus requires the verified
77001 profile and an empty input FIFO. The **PCSX2 team's** [dispatch](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD.cpp#L2466-L2469)
cross-checks only the reply length.

### Documented hardware profile for SCPH-77001

The owner approved using published data for a stock US retail console.
This identifies the hardware being modeled. It does not establish the
physical provenance of any particular dump. No MEC or NVM input is used.

**SP193 and the PS2Ident contributors** connect [SCPH-7700x, GH-051/052
and the M chassis](https://github.com/ps2homebrew/PS2Ident#readme).
Their [raw query](https://github.com/ps2homebrew/PS2Ident/blob/master/src/libcdvd_add.c#L60-L73)
sends one zero parameter to S-command 03 and reads four bytes.
**PS2SDK contributors** document [sceCdMV](https://github.com/ps2dev/ps2sdk/blob/master/common/include/libcdvd-common.h#L778-L787)
and [extract the status bit](https://github.com/ps2dev/ps2sdk/blob/master/iop/cdvd/cdvdman/src/cdvdman.c#L7154-L7172)
from the first byte. The older three-byte API omits that byte.
The **PCSX2 team's** [one-in, four-out dispatch](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD.cpp#L2277-L2282)
cross-checks the layout only.

| Wire index | Hex | Derivation |
| --- | --- | --- |
| 0 | 01 | Successful query clears bit 7. The [US MagicGate region](https://github.com/ps2homebrew/PS2Ident/blob/master/src/ident.c#L1131-L1142) is 1. |
| 1 | 06 | The [PS2 Developer Wiki contributors' Dragon table](https://www.psdevwiki.com/ps2/MechaCon) associates M boards with CXR716080-106GG, revision 060A. Major is 6. |
| 2 | 0A | Minor is decimal 10. [PS2Ident's chassis decoder](https://github.com/ps2homebrew/PS2Ident/blob/master/src/ident.c#L1567-L1577) checks this field. Retail uses the even revision. |
| 3 | 00 | [PS2Ident's system type](https://github.com/ps2homebrew/PS2Ident/blob/master/src/ident.c#L1117-L1129) and PS2SDK identify a regular PlayStation 2 as zero. |

Only the verified 77001 profile enables this response. Unknown models,
other subcommands and incorrect parameter counts stop. No answer is
inferred from the disc or from the presence of a DVD ROM.

For the preceding clock query the two CPUs share one host UTC sample
per run. S-command 08 latches the elapsed whole guest seconds at the
nominal 36,864,000 ticks per second. We used PS2SDK's
[540-minute offset](https://github.com/ps2dev/ps2sdk/blob/master/ee/kernel/src/osd_config.c#L452-L465)
and [clock fields](https://github.com/ps2dev/ps2sdk/blob/master/common/include/libcdvd-common.h#L175-L194).
A running battery-backed clock is assumed. We adapted the PCSX2 team's
[empty data port](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD.cpp#L1570-L1583)
and [BCD clock layout](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD.cpp#L2338-L2347).
Empty reads leave the ready flag unchanged. The guest clock advances
independently of host execution speed.

## Reset profile and credits

Both US firmware tests use these original 39001 machine assumptions. No console
measurement is available. Values identified as assumptions are test inputs.

| State | Basis and use |
| --- | --- |
| `PC=BFC00000`, bootstrap exception `BFC00180`, ordinary exception `80000080` | Martin "nocash" Korth and the PSX-SPX maintainers document the [map](https://psx-spx.consoledev.net/memorymap/) and [R3000A exception rules](https://psx-spx.consoledev.net/cpuspecifications/). RESET reaches the [PS2tek](https://psi-rockin.github.io/ps2tek/) IOPBOOT address `BFC4A000`. EXCEPMAN installs both RAM vectors. |
| `Status=00400000` (BEV), `PRId=1F`, remaining registers zero | The [PCSX2 reset profile](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/R3000A.cpp#L34-L39) supplies deterministic initial values. Other undefined register contents and zero-filled RAM are assumptions. |
| INTC status, mask and control initially clear, no asserted external lines | Assumed idle state. **psi-rockin**'s [PS2tek](https://psi-rockin.github.io/ps2tek/) describes INTC. [PS2SDK INTRMAN](https://github.com/ps2dev/ps2sdk/blob/master/iop/system/intrman/src/intrman.c) and retail guest behavior inform the test. The guest enables `Status=0401`. Use IP2 (`0400`) for the external line. |
| Zero count and target, mode `0400`, blanking low | Deterministic idle assumptions. [PSX-SPX timers](https://psx-spx.consoledev.net/timers/) informed the mode and gate rules and [PCSX2 counters](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/IopCounters.cpp#L628-L660) the extended prescalers. |
| `CTRL` read bits `F0000002`, `BD6=0`, flags clear, `BF801450` bit 3 clear | [PCSX2 IOP memory](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/IopMem.cpp) informed the SIF probes. An idle peer and PS2 mode are assumed. |
| CDVD ready `4C`, empty read-only volatile configuration | [PCSX2 status bits](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD_internal.h#L81-L86), [group sizes](https://github.com/PCSX2/pcsx2/blob/master/pcsx2/CDVD/CDVD.cpp#L296-L318) and [PS2tek](https://psi-rockin.github.io/ps2tek/) informed the ports. This fixture assumes a ready controller and 4/2/7 blank blocks. EECONF uses commands `40/41/43`. No NVM or BIOS sidecar is opened. |
| Expansion bay `30` at `1F80146E`, optional `1F803204` clear, `1600000A` disconnected | **Wisi**'s [DEV9 notes archived by uyjulian](https://gist.github.com/uyjulian/f3220a7f55110f05c3664cb40f64b02c) and [PS2 Dev Wiki ROM notes](https://www.psdevwiki.com/ps2/index.php?title=ROM%2FContents) informed these profile assumptions. |

One step costs one clock unit, including exception entry. HI/LO stalls,
interrupt latency, external video edges and cache timing remain uncalibrated.
DMA payloads, complete disc and reboot flows, RPC, gameplay and strict card
acceptance are outside checkpoint 22. See the [implementation credits](../AE3_NOTES_2026-12.md#retail-iop-boot-and-kernel-checkpoint-22).
