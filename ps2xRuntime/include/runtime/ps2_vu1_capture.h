#ifndef PS2_VU1_CAPTURE_H
#define PS2_VU1_CAPTURE_H

#include <cstdint>

class GS;

// Record and replay of VU1 microprogram runs, for proving that a faster execution path gives the same results
// as the reference interpreter.
//
// Recording (in the game): PS2X_VU1_CAPTURE=<file> writes VU1Interpreter::execute() calls of VU1 to <file>:
// the registers, the microprogram and the data memory before the run, and after it the registers, the cycle
// count, a hash of the data memory and a hash of everything sent to the GS by XGKICK.
//   PS2X_VU1_CAPTURE_AFTER=<seconds>  start this long after the first VU1 run (default 0)
//   PS2X_VU1_CAPTURE_COUNT=<n>        number of runs to record (default 3000)
//   PS2X_VU1_CAPTURE_EVERY=<n>        record every n-th run (default 1)
//   PS2X_VU1_CAPTURE_PER_START=<n>   keep at most n runs of every program and start address, spread over time
//   PS2X_VU1_CAPTURE_UNFINISHED=1    keep only runs that the compiled kernel did not finish
// execute() starts from a reset scheduler, so a recorded run does not depend on anything else.
//
// Replay: vu1ReplayCapture() runs every recorded call again and compares all of the above.
struct Vu1ReplayResult
{
    bool opened = false;
    uint64_t runs = 0;
    uint64_t mismatches = 0;
    uint64_t firstMismatch = ~0ull; // index of the first run that differed
    uint32_t firstMismatchWhat = 0; // bit 0 registers, bit 1 cycles, bit 2 data memory, bit 3 GS output
    uint64_t cycles = 0;            // VU cycles executed in total
    uint64_t gsBytes = 0;           // bytes sent to the GS in total
    uint64_t programs = 0;          // distinct microprogram images in the file
    uint64_t eagerRuns = 0;         // runs that used the eager register path (mode 1)
    double executeSeconds = 0.0;    // time spent inside execute() only (no file reading, no comparing)
};

// mode 0: the reference interpreter.
// mode 1: the eager register path (see "Eager VF / ACC writes" in ps2_vu1_core.cpp), where a program allows it.
// mode 2: eager registers with the block timing cache.
// mode 3: local ahead-of-time kernels with reference fallback. Check [vu1-aot] for actual coverage.
Vu1ReplayResult vu1ReplayCapture(const char *path, GS &gs, unsigned mode = 0);

// Print the optional PS2X_VU1_AOT_REPORT counters before the runner calls _Exit.
void vu1ReportAotCoverage();

#endif
