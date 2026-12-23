#include "runtime/ps2_health.h"
#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "runtime/ps2_vu1_capture.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <bit>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <filesystem>
#include <limits>
#include <tuple>
#include <type_traits>
#if defined(_M_X64) || defined(_M_AMD64) || defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <ps2_log.h>
// MSVC takes the AVX2 intrinsics without /arch:AVX2. vuExactRequested() asks the processor before anything uses them.
#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_X64) && !defined(PS2X_EXACT_AVX2)
#define PS2X_EXACT_AVX2 1
#endif
#include "ps2_exact_simd.h"

namespace
{
    bool vuExactRequested(const char *unit)
    {
        const char *value = std::getenv("PS2X_VU_EXACT");
#if PS2X_EE_EXACT
        if (!value || !*value) // a build with exact EE instructions is exact everywhere, unless PS2X_VU_EXACT says otherwise
            value = "1";
#endif
        if (!value || (std::strcmp(value, "1") != 0 && std::strcmp(value, unit) != 0))
            return false;
#if defined(_MSC_VER) && PS2X_EXACT_AVX2
        int leaf[4] = {};
        __cpuid(leaf, 1);
        const bool avx = (leaf[2] & (1 << 27)) != 0 && (leaf[2] & (1 << 28)) != 0 && (_xgetbv(0) & 6u) == 6u;
        __cpuidex(leaf, 7, 0);
        if (!avx || (leaf[1] & (1 << 5)) == 0)
        {
            std::fprintf(stderr, "[vu] PS2X_VU_EXACT needs a processor with AVX2; %s uses the ordinary arithmetic\n", unit);
            return false;
        }
#endif
        return true;
    }
}
bool g_ps2VuExact[2] = {vuExactRequested("vu0"), vuExactRequested("vu1")};

namespace
{
    // PATH1 submission can throw through either execution path. Restore the
    // calling thread's rounding mode on both normal return and stack unwind.
    // The console's arithmetic also needs denormals to be zero, as operands and as results.
    struct RestoreVuRounding
    {
        int previous;
        bool exact;
        unsigned control;
        RestoreVuRounding(int mode, bool console) : previous(mode), exact(console), control(console ? _mm_getcsr() : 0u)
        {
            if (exact)
                _mm_setcsr(control | ps2x_exact::kMxcsr);
        }
        ~RestoreVuRounding()
        {
            if (previous != -1)
                std::fesetround(previous);
            if (exact)
                _mm_setcsr((control & ~_MM_ROUND_MASK) | (_mm_getcsr() & _MM_ROUND_MASK));
        }
    };

    // ---- Record / replay of VU1 runs (runtime/ps2_vu1_capture.h) -------------------------------------------------
    // XGKICK output tap: while enabled, every packet handed to the GS is folded into a hash. Replay also
    // suppresses the hand-over itself, so a replayed run draws nothing.
    struct Vu1KickTap
    {
        bool enabled = false;
        bool suppressGs = false;
        uint64_t hash = 0;
        uint32_t packets = 0;
        uint64_t bytes = 0;
    };
    Vu1KickTap g_vu1KickTap;

    // Program image a replay is running, so the decode cache works for it as it does for the game's VU1 memory
    // (there the cache is keyed by PS2Memory's code generation counter; a replay has no PS2Memory).
    const uint8_t *g_vu1ReplayCode = nullptr;
    uint64_t g_vu1ReplayGeneration = 0;
    // Issue a distinct identity for each rebuild. Current image identity lives
    // with the decoded cache, independently of the most recently decoded VU.
    std::atomic<uint64_t> g_nextDecodeEpoch{1};

    constexpr uint64_t kFnvOffset = 0xCBF29CE484222325ull;
    constexpr uint64_t kFnvPrime = 0x100000001B3ull;
    uint64_t fnv1a(const uint8_t *data, size_t size, uint64_t hash = kFnvOffset)
    {
        for (size_t i = 0; i < size; ++i)
            hash = (hash ^ data[i]) * kFnvPrime;
        return hash;
    }

    // The registers as bytes, field by field (no padding, no cycle counter: cycles are compared as a difference).
    constexpr size_t kVu1StateBytes = 32u * 16u + 16u * 4u + 16u + 12u + 20u + 6u + 8u + 1u + 8u;
    template <typename T>
    void putValue(uint8_t *&out, const T &value)
    {
        std::memcpy(out, &value, sizeof(T));
        out += sizeof(T);
    }
    template <typename T>
    void getValue(const uint8_t *&in, T &value)
    {
        std::memcpy(&value, in, sizeof(T));
        in += sizeof(T);
    }
    void serializeVu1State(const VU1State &s, uint8_t *out)
    {
        putValue(out, s.vf);
        putValue(out, s.vi);
        putValue(out, s.acc);
        putValue(out, s.q);
        putValue(out, s.p);
        putValue(out, s.i);
        putValue(out, s.r);
        putValue(out, s.pc);
        putValue(out, s.mac);
        putValue(out, s.clip);
        putValue(out, s.status);
        for (bool flag : {s.ebit, s.haltAfterDelaySlot, s.dBitEnabled, s.tBitEnabled, s.stoppedByD, s.stoppedByT})
            *out++ = flag ? 1u : 0u;
        putValue(out, s.top);
        putValue(out, s.itop);
        *out++ = s.branchPending ? 1u : 0u;
        putValue(out, s.branchTarget);
        putValue(out, s.branchDelay);
    }
    void deserializeVu1State(VU1State &s, const uint8_t *in)
    {
        getValue(in, s.vf);
        getValue(in, s.vi);
        getValue(in, s.acc);
        getValue(in, s.q);
        getValue(in, s.p);
        getValue(in, s.i);
        getValue(in, s.r);
        getValue(in, s.pc);
        getValue(in, s.mac);
        getValue(in, s.clip);
        getValue(in, s.status);
        for (bool *flag : {&s.ebit, &s.haltAfterDelaySlot, &s.dBitEnabled, &s.tBitEnabled, &s.stoppedByD, &s.stoppedByT})
            *flag = *in++ != 0u;
        getValue(in, s.top);
        getValue(in, s.itop);
        s.branchPending = *in++ != 0u;
        getValue(in, s.branchTarget);
        getValue(in, s.branchDelay);
    }

    constexpr char kVu1CaptureMagic[8] = {'V', 'U', '1', 'C', 'A', 'P', '0', '1'};

    struct Vu1Capture
    {
        std::FILE *out = nullptr;
        bool checked = false;
        bool started = false;
        double after = 0.0;
        uint64_t count = 3000u;
        uint64_t every = 1u;
        uint64_t perStart = 0u;
        bool unfinishedOnly = false;
        uint64_t seen = 0u;
        uint64_t written = 0u;
        std::chrono::steady_clock::time_point t0;
        std::vector<uint64_t> codeHashes;
        // One program and start address, for PS2X_VU1_CAPTURE_PER_START.
        struct Start
        {
            uint64_t code;
            uint32_t pc;
            uint64_t seen, kept, next;
        };
        std::vector<Start> starts;
        // Hash of the tracked code memory, valid for one upload generation (see imageHash).
        const uint8_t *hashedCode = nullptr;
        uint64_t hashedGeneration = 0u;
        uint64_t hashedValue = 0u;
        // The run being recorded.
        bool recording = false;
        uint64_t cycleBefore = 0u;
        std::vector<uint8_t> record;

        bool wants()
        {
            if (!checked)
            {
                checked = true;
                const char *path = std::getenv("PS2X_VU1_CAPTURE");
                if (path && *path)
                {
                    if (const char *value = std::getenv("PS2X_VU1_CAPTURE_AFTER"))
                        after = std::atof(value);
                    if (const char *value = std::getenv("PS2X_VU1_CAPTURE_COUNT"))
                        count = std::strtoull(value, nullptr, 10);
                    if (const char *value = std::getenv("PS2X_VU1_CAPTURE_EVERY"))
                        every = std::max<uint64_t>(std::strtoull(value, nullptr, 10), 1u);
                    if (const char *value = std::getenv("PS2X_VU1_CAPTURE_PER_START"))
                        perStart = std::strtoull(value, nullptr, 10);
                    if (const char *value = std::getenv("PS2X_VU1_CAPTURE_UNFINISHED"))
                        unfinishedOnly = value[0] == '1';
                    out = std::fopen(path, "wb");
                    if (out)
                        std::fwrite(kVu1CaptureMagic, 1, sizeof(kVu1CaptureMagic), out);
                    else
                        std::fprintf(stderr, "[vu1-capture] cannot open the capture file\n");
                }
            }
            if (!out)
                return false;
            if (!started)
            {
                started = true;
                t0 = std::chrono::steady_clock::now();
            }
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < after)
                return false;
            return (seen++ % every) == 0u;
        }

        template <typename T>
        void add(const T &value)
        {
            const auto *bytes = reinterpret_cast<const uint8_t *>(&value);
            record.insert(record.end(), bytes, bytes + sizeof(T));
        }

        // generation is the upload counter of the tracked VU1 code memory, or null for any other buffer.
        // The tracked memory only changes together with its counter, so one hash serves every run of an upload.
        uint64_t imageHash(const uint8_t *code, uint32_t codeSize, const uint64_t *generation)
        {
            if (generation && hashedCode == code && hashedGeneration == *generation)
                return hashedValue;
            const uint64_t hash = fnv1a(code, codeSize);
            hashedCode = generation ? code : nullptr;
            hashedGeneration = generation ? *generation : 0u;
            hashedValue = hash;
            return hash;
        }

        // Keeps up to perStart runs of every program and start address, with growing distances between them.
        bool wantsStart(uint64_t code, uint32_t pc)
        {
            auto start = std::find_if(starts.begin(), starts.end(),
                                      [&](const Start &s) { return s.code == code && s.pc == pc; });
            if (start == starts.end())
                start = starts.insert(starts.end(), Start{code, pc, 0u, 0u, 0u});
            if (start->seen++ != start->next || start->kept >= perStart)
                return false;
            start->next += 1u + ++start->kept / 16u;
            return true;
        }

        void begin(const VU1State &state, uint64_t cycle, const uint8_t *code, uint32_t codeSize, const uint8_t *data,
                   uint32_t dataSize, uint32_t startPc, uint32_t top, uint32_t itop, uint32_t maxCycles,
                   const uint64_t *generation)
        {
            const uint64_t codeHash = imageHash(code, codeSize, generation);
            if (perStart != 0u && !wantsStart(codeHash, startPc))
                return;
            if (std::find(codeHashes.begin(), codeHashes.end(), codeHash) == codeHashes.end())
            {
                codeHashes.push_back(codeHash);
                std::fputc('C', out);
                std::fwrite(&codeHash, sizeof(codeHash), 1, out);
                std::fwrite(&codeSize, sizeof(codeSize), 1, out);
                std::fwrite(code, 1, codeSize, out);
            }
            record.clear();
            add(codeHash);
            add(startPc);
            add(top);
            add(itop);
            add(maxCycles);
            add(dataSize);
            uint8_t blob[kVu1StateBytes];
            serializeVu1State(state, blob);
            record.insert(record.end(), blob, blob + sizeof(blob));
            record.insert(record.end(), data, data + dataSize);
            cycleBefore = cycle;
            recording = true;
            g_vu1KickTap = Vu1KickTap{};
            g_vu1KickTap.enabled = true;
        }

        void end(const VU1State &state, uint64_t cycle, const uint8_t *data, uint32_t dataSize, bool compiled)
        {
            if (!recording)
                return;
            if (unfinishedOnly && compiled)
            {
                g_vu1KickTap.enabled = false;
                recording = false;
                return;
            }
            uint8_t blob[kVu1StateBytes];
            serializeVu1State(state, blob);
            record.insert(record.end(), blob, blob + sizeof(blob));
            add(static_cast<uint64_t>(cycle - cycleBefore));
            add(fnv1a(data, dataSize));
            add(g_vu1KickTap.hash);
            add(g_vu1KickTap.packets);
            add(g_vu1KickTap.bytes);
            g_vu1KickTap.enabled = false;
            recording = false;
            std::fputc('R', out);
            std::fwrite(record.data(), 1, record.size(), out);
            if (++written >= count)
            {
                std::fclose(out);
                out = nullptr;
                std::fprintf(stderr, "[vu1-capture] %llu runs recorded, %llu programs\n",
                             static_cast<unsigned long long>(written), static_cast<unsigned long long>(codeHashes.size()));
            }
            else if ((written & 0xFFu) == 0u)
                std::fflush(out);
        }
    };
    Vu1Capture g_vu1Capture;

    // ---- Eager VF / ACC writes (VU1 only; opt-in with PS2X_VU1_EAGER=1) ------------------------------------------
    // The reference path saves a written VF register or ACC, lets the instruction write it, puts the old value
    // back and queues the new one until its ready cycle. Nothing can observe the difference between that and
    // leaving the new value in place, as long as every reader is held back until the ready cycle: a pair does not
    // issue before m_vfReady / m_accReady of everything it declares as read (calculatePairReadyCycle), a later
    // write to the same lane replaces an earlier pending one either way, and at the end of a program every queue
    // is flushed. So the eager path keeps the new value, records only when the last such write would have
    // committed (so the end-of-program flush still takes the same number of cycles), and leaves everything else
    // on the exact path: stall timing, flags, Q/P, stores, integer registers.
    //
    // The one instruction form that reads VF lanes it does not declare is OPMULA / OPMSUB with a destination
    // mask other than xyz or none (they always read x, y and z of both operands). A program image containing
    // one is run on the reference path. Whether the eager path is equivalent for a given program is checked by
    // replaying recorded runs (runtime/ps2_vu1_capture.h, mode 1).
    //
    // Known difference: if a run stops because its cycle budget ran out (not because the program ended), VF / ACC
    // already hold values the reference path would commit a few cycles into the continued run.
    struct Vu1Eager
    {
        bool envChecked = false;
        bool envEnabled = false;
        bool replayOverride = false; // set by vu1ReplayCapture for the duration of one run
        bool replayEnabled = false;
        bool runActive = false;      // decided at execute(), kept for resume()
        uint64_t pendingUntil = 0;   // latest ready cycle of an eagerly applied write
        // Safety of the program image last looked at in the game (keyed by code generation).
        const uint8_t *scannedCode = nullptr;
        uint64_t scannedGeneration = ~0ull;
        bool scannedSafe = false;
    };
    Vu1Eager g_vu1Eager;

    // PS2X_VU1_BLOCKSTATS=1 (measurement only): counts, for every entry into a straight-line block of VU1 code,
    // the timing situation it is entered in (how many cycles each register / unit is still busy, relative to the
    // current cycle). Printed when the process ends. Tells how well a per-block timing cache would hit.
    struct Vu1BlockStats
    {
        bool enabled = false;
        uint32_t lastPc = 0xFFFFFFFFu;
        uint64_t entries = 0, pairs = 0;
        std::unordered_map<uint64_t, uint64_t> bySituation; // (pc, situation hash) -> entries
        std::unordered_map<uint32_t, uint64_t> byPc;
        Vu1BlockStats()
        {
            const char *e = std::getenv("PS2X_VU1_BLOCKSTATS");
            enabled = e != nullptr && e[0] != '0' && e[0] != 0;
        }
        ~Vu1BlockStats() { report(); }
        void report()
        {
            if (!enabled || entries == 0u)
                return;
            enabled = false;
            std::vector<uint64_t> counts;
            counts.reserve(bySituation.size());
            for (const auto &kv : bySituation)
                counts.push_back(kv.second);
            std::sort(counts.begin(), counts.end(), [](uint64_t a, uint64_t b) { return a > b; });
            uint64_t once = 0, in16 = 0, in64 = 0, in256 = 0;
            for (size_t i = 0; i < counts.size(); ++i)
            {
                once += counts[i] == 1u ? 1u : 0u;
                if (i < 16u) in16 += counts[i];
                if (i < 64u) in64 += counts[i];
                if (i < 256u) in256 += counts[i];
            }
            std::fprintf(stderr, "[vu1-blocks] entries=%llu pairs=%llu (%.1f pairs per entry) distinct-block-starts=%zu distinct-situations=%zu seen-once=%llu coverage: top16=%.1f%% top64=%.1f%% top256=%.1f%%\n",
                         static_cast<unsigned long long>(entries), static_cast<unsigned long long>(pairs),
                         static_cast<double>(pairs) / static_cast<double>(entries), byPc.size(), bySituation.size(),
                         static_cast<unsigned long long>(once), 100.0 * in16 / entries, 100.0 * in64 / entries,
                         100.0 * in256 / entries);
        }
    };
    Vu1BlockStats g_vu1BlockStats;

    // Block timing cache (PS2X_VU1_BLOCKS=1 together with PS2X_VU1_EAGER=1; replay mode 2).
    //
    // When an instruction pair has to wait depends only on which registers / units are still busy, never on
    // values. So for a straight run of pairs ("block") entered in a given timing situation, the number of cycles
    // each pair waits is a constant. The first time a block is entered in a situation, the reference loop runs it
    // and the waits are recorded; afterwards the block is played with those waits and the ready-cycle bookkeeping
    // (calculatePairReadyCycle / markPairWrites) is skipped. Everything else - the instructions themselves, the
    // per-cycle commits, XGKICK transfer - runs exactly as before.
    //
    // A block ends at a taken branch, before a pair containing XGKICK (how long that waits for the previous
    // transfer depends on data, so the wait is done dynamically and the situation is taken afterwards), at the
    // end of the program, and after kMaxSteps pairs. While blocks are played the m_vfReady / m_viReady /
    // m_accReady arrays are not updated; each record keeps the timing situation after every pair, from which the
    // arrays are rebuilt whenever the reference loop takes over again.
    struct Vu1Blocks
    {
        static constexpr size_t kMaxSteps = 64u;
        // Busy cycles relative to "now": [0,128) VF lanes, [128,144) VI, [144,148) ACC, 148 FDIV (0 = idle,
        // else 1 + cycles), 149/150 EFU slots, 151 EFU resource, 152 pending branch (0 = none, else 1 + delay),
        // [156,160) pc of the block.
        struct Situation
        {
            uint8_t b[160];
        };
        struct Record;
        struct Step
        {
            uint32_t pc;
            uint32_t stall;
            const void *decoded; // entry of the interpreter's decode cache
        };
        struct Link
        {
            uint32_t index;
            uint32_t pc;
            Record *to;
        };
        struct Record
        {
            Situation key{};
            int genId = -1; // generated code for this record (ae3_vu1_generated_*.inc), or -1
            uint64_t plays = 0u; // times entered as a complete record (measurement)
            std::vector<Step> steps;
            std::vector<Situation> after; // timing part of the situation after each step
            std::vector<Link> links;      // successors found for (step index, next pc) with no extra waiting
            bool complete = false;
        };

        bool envChecked = false;
        bool envEnabled = false;
        bool replayOverride = false;
        bool replayEnabled = false;

        const uint8_t *code = nullptr;
        uint64_t generation = ~0ull;
        uint32_t codeSize = 0u;
        // The interpreter whose decode cache the records point into, and that cache's epoch. A code pointer and
        // generation alone are not unique: a new PS2Memory can reuse an old one's address and generation count.
        const void *owner = nullptr;
        uint64_t epoch = ~0ull;
        // One set of records per program image. Games swap microprograms (MPG uploads bump the code generation even
        // when the same program comes back), so the records are kept per program contents and found again by
        // comparing the whole image. Records point into the owner's decode cache, whose entries are a pure function
        // of the code bytes, so they stay right whenever the same image is loaded again.
        struct Program
        {
            uint64_t hash = 0u;
            std::vector<uint8_t> image;
            std::unordered_multimap<uint64_t, Record *> index;
            std::vector<std::unique_ptr<Record>> records;
        };
        static constexpr size_t kMaxPrograms = 64u;
        std::unordered_multimap<uint64_t, std::unique_ptr<Program>> programs;
        Program *program = nullptr;
        uint64_t programSwitches = 0u, programsCreated = 0u;
        // PS2X_VU1_BLOCKS_DUMP=<file>: report() writes every complete record (program image, starting situation,
        // steps with their decoded facts) as text for tools/vu1_codegen.py. run() supplies the decoder.
        std::function<std::string(const uint8_t *code, uint32_t pc)> describePair;

        Record *current = nullptr;
        uint32_t position = 0u;
        bool learning = false;
        uint32_t lastPc = 0u;
        // While blocks are played: the timing arrays are equivalent to source->after[sourceIndex] at sourceCycle.
        bool stale = false;
        Record *source = nullptr;
        uint32_t sourceIndex = 0u;
        uint64_t sourceCycle = 0u;

        uint64_t playedPairs = 0u, learnedPairs = 0u, lookups = 0u, linkHits = 0u, clears = 0u, generatedPairs = 0u;

        static uint64_t hash(const Situation &s)
        {
            uint64_t h = 1469598103934665603ull;
            for (size_t i = 0; i < sizeof(s.b); i += 8u)
            {
                uint64_t word;
                std::memcpy(&word, s.b + i, sizeof(word));
                h = (h ^ word) * 1099511628211ull;
            }
            return h;
        }
        Record *find(const Situation &s)
        {
            ++lookups;
            const auto range = program->index.equal_range(hash(s));
            for (auto it = range.first; it != range.second; ++it)
                if (std::memcmp(it->second->key.b, s.b, sizeof(s.b)) == 0)
                    return it->second;
            return nullptr;
        }
        Record *create(const Situation &s)
        {
            program->records.push_back(std::make_unique<Record>());
            Record *record = program->records.back().get();
            record->key = s;
            program->index.emplace(hash(s), record);
            return record;
        }
        // Selects (or creates) the record set for this program image.
        void selectProgram(const uint8_t *image, uint32_t size)
        {
            uint64_t h = 1469598103934665603ull ^ size;
            for (uint32_t i = 0; i + 8u <= size; i += 8u)
            {
                uint64_t word;
                std::memcpy(&word, image + i, sizeof(word));
                h = (h ^ word) * 1099511628211ull;
            }
            ++programSwitches;
            const auto range = programs.equal_range(h);
            for (auto it = range.first; it != range.second; ++it)
                if (it->second->image.size() == size && std::memcmp(it->second->image.data(), image, size) == 0)
                {
                    program = it->second.get();
                    return;
                }
            if (programs.size() >= kMaxPrograms)
                programs.clear();
            auto fresh = std::make_unique<Program>();
            fresh->image.assign(image, image + size);
            fresh->hash = h;
            program = fresh.get();
            programs.emplace(h, std::move(fresh));
            ++programsCreated;
        }
        void clear()
        {
            programs.clear();
            program = nullptr;
            current = nullptr;
            source = nullptr;
            stale = false;
            learning = false;
            ++clears;
        }
        void dump()
        {
            const char *path = std::getenv("PS2X_VU1_BLOCKS_DUMP");
            if (path == nullptr || path[0] == 0 || !describePair)
                return;
            std::FILE *out = std::fopen(path, "w");
            if (out == nullptr)
                return;
            for (const auto &entry : programs)
            {
                const Program &prog = *entry.second;
                std::fprintf(out, "P %016llx %u\n", static_cast<unsigned long long>(entry.first),
                             static_cast<unsigned>(prog.image.size()));
                for (size_t i = 0; i < prog.image.size(); i += 64u)
                {
                    std::fputs("I ", out);
                    for (size_t j = i; j < i + 64u && j < prog.image.size(); ++j)
                        std::fprintf(out, "%02x", prog.image[j]);
                    std::fputs("\n", out);
                }
                for (const auto &record : prog.records)
                {
                    if (!record->complete || record->steps.empty())
                        continue;
                    std::fputs("R ", out);
                    for (uint8_t byte : record->key.b)
                        std::fprintf(out, "%02x", byte);
                    std::fprintf(out, " %zu %llu\n", record->steps.size(), static_cast<unsigned long long>(record->plays));
                    for (const Step &step : record->steps)
                        std::fprintf(out, "S %u %u %s\n", step.pc, step.stall,
                                     describePair(prog.image.data(), step.pc).c_str());
                }
            }
            std::fclose(out);
            std::fprintf(stderr, "[vu1-blocks] dumped %zu programs to %s\n", programs.size(), path);
        }
        void report()
        {
            dump();
            if (playedPairs + learnedPairs == 0u)
                return;
            size_t recordCount = 0u;
            for (const auto &entry : programs)
                recordCount += entry.second->records.size();
            std::fprintf(stderr, "[vu1-blocks] played-pairs=%llu learned-pairs=%llu records=%zu programs=%zu program-switches=%llu programs-created=%llu lookups=%llu link-hits=%llu cache-clears=%llu generated-pairs=%llu\n",
                         static_cast<unsigned long long>(playedPairs), static_cast<unsigned long long>(learnedPairs),
                         recordCount, programs.size(), static_cast<unsigned long long>(programSwitches),
                         static_cast<unsigned long long>(programsCreated), static_cast<unsigned long long>(lookups),
                         static_cast<unsigned long long>(linkHits), static_cast<unsigned long long>(clears),
                         static_cast<unsigned long long>(generatedPairs));
            playedPairs = learnedPairs = lookups = linkHits = programSwitches = programsCreated = generatedPairs = 0u;
        }
    };
    Vu1Blocks g_vu1Blocks;

    // Generated code for recorded blocks (tools/vu1_codegen.py). The two .inc files are derived from the game's
    // microcode and exist only in the local game build; without them this is empty and nothing changes.
    // PS2X_VU1_GEN=0 switches the generated code off.
    struct Vu1GenEntry
    {
        uint64_t program;
        uint8_t key[160];
        int id;
        int steps;
        uint32_t pcs[64];
        uint32_t stalls[64];
    };
#if __has_include("ae3_vu1_generated_table.inc") && __has_include("ae3_vu1_generated_cases.inc")
#define PS2X_VU1_GENERATED 1
    const Vu1GenEntry kVu1Generated[] = {
#include "ae3_vu1_generated_table.inc"
    };
#else
#define PS2X_VU1_GENERATED 0
#endif

    // The generated case for a complete record, if one exists for exactly this program, situation and step list.
    int vu1FindGenerated(uint64_t program, const Vu1Blocks::Record &record)
    {
#if PS2X_VU1_GENERATED
        static const bool enabled = [] {
            const char *value = std::getenv("PS2X_VU1_GEN");
            return value == nullptr || value[0] != '0';
        }();
        if (!enabled)
            return -1;
        static const std::unordered_multimap<uint64_t, const Vu1GenEntry *> index = [] {
            std::unordered_multimap<uint64_t, const Vu1GenEntry *> map;
            for (const Vu1GenEntry &entry : kVu1Generated)
            {
                Vu1Blocks::Situation key{};
                std::memcpy(key.b, entry.key, sizeof(key.b));
                map.emplace(entry.program ^ Vu1Blocks::hash(key), &entry);
            }
            return map;
        }();
        const auto range = index.equal_range(program ^ Vu1Blocks::hash(record.key));
        for (auto it = range.first; it != range.second; ++it)
        {
            const Vu1GenEntry &entry = *it->second;
            if (entry.program != program || std::memcmp(entry.key, record.key.b, sizeof(entry.key)) != 0 ||
                static_cast<size_t>(entry.steps) != record.steps.size())
                continue;
            bool same = true;
            for (int i = 0; i < entry.steps && same; ++i)
                same = entry.pcs[i] == record.steps[i].pc && entry.stalls[i] == record.steps[i].stall;
            if (same)
                return entry.id;
        }
#else
        (void)program;
        (void)record;
#endif
        return -1;
    }

    // PS2X_VU1_OPSTATS=1 (measurement only, printed at the end of a replay): executed VU1 pairs by upper opcode
    // (op, or 0x40 + special code) and lower opcode (bits 31..25, or 0x80 + special code for opHi 0x40), plus how
    // many uppers write flags-relevant FMAC results and how many pairs are upper NOP + lower NOP.
    struct Vu1OpStats
    {
        bool enabled = false;
        uint64_t upper[0x100] = {};
        uint64_t lower[0x100] = {};
        uint64_t pairs = 0, iBit = 0, bothNop = 0;
        Vu1OpStats()
        {
            const char *e = std::getenv("PS2X_VU1_OPSTATS");
            enabled = e != nullptr && e[0] == '1';
        }
        static uint32_t upperKey(uint32_t instr)
        {
            const uint32_t op = instr & 0x3Fu;
            return op >= 0x3Cu ? 0x40u + ((instr & 3u) | ((instr >> 4) & 0x7Cu)) : op;
        }
        static uint32_t lowerKey(uint32_t instr)
        {
            const uint32_t hi = (instr >> 25) & 0x7Fu;
            if (hi != 0x40u)
                return hi; // 0x00..0x7F
            const uint32_t op = instr & 0x3Fu;
            if ((op & 0x3Cu) != 0x3Cu)
                return 0x80u + op; // 0x80..0xBB
            return 0xC0u + ((((instr >> 6) & 0x1Fu) << 2) | (instr & 3u)) % 0x40u; // special2 (folded)
        }
        void count(uint32_t upperInstr, uint32_t lowerInstr, bool i)
        {
            ++pairs;
            ++upper[upperKey(upperInstr)];
            if (i)
                ++iBit;
            else
                ++lower[lowerKey(lowerInstr)];
            const uint32_t uk = upperKey(upperInstr);
            if ((uk == 0x40u + 0x2Fu || uk == 0x40u + 0x30u) && !i && (lowerInstr == 0u || lowerInstr == 0x8000033Cu))
                ++bothNop;
        }
        void report()
        {
            if (!enabled || pairs == 0u)
                return;
            const auto top = [&](const uint64_t *table, const char *name)
            {
                std::vector<std::pair<uint64_t, uint32_t>> v;
                for (uint32_t k = 0; k < 0x100u; ++k)
                    if (table[k])
                        v.push_back({table[k], k});
                std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
                std::fprintf(stderr, "[vu1-ops] %s:", name);
                for (size_t n = 0; n < v.size() && n < 24u; ++n)
                    std::fprintf(stderr, " %02x=%.1f%%", v[n].second, 100.0 * v[n].first / pairs);
                std::fprintf(stderr, "\n");
            };
            std::fprintf(stderr, "[vu1-ops] pairs=%llu i-bit=%.1f%% both-nop=%.1f%%\n", static_cast<unsigned long long>(pairs),
                         100.0 * iBit / pairs, 100.0 * bothNop / pairs);
            top(upper, "upper");
            top(lower, "lower");
            enabled = false;
        }
    };
    Vu1OpStats g_vu1OpStats;

    // Lazy flag commits (eager path only). Every flag write (FMAC flags, CLIP, FSSET, FCSET) becomes visible
    // exactly four cycles after it is issued, so the writes commit in issue order. Instead of putting each one
    // in a pipeline slot that is scanned every cycle, the eager path appends it to this queue and applies the
    // due entries only where the difference can be seen: before an instruction that reads or sets flags
    // (lower opcodes 0x10..0x1C), before a divide result commits (it updates the status register too), and
    // when a run stops. An entry still counts as pending until its ready cycle, so the end-of-program flush
    // takes the same number of cycles.
    struct Vu1LazyFlag
    {
        uint64_t readyCycle = 0;
        uint64_t issueCycle = 0;
        uint32_t mac = 0;
        uint32_t status = 0;
        uint32_t extraSticky = 0;
        uint32_t clip = 0;
        bool writesMac = false;
        bool writesStatus = false;
        bool writesSticky = false;
        bool writesClip = false;
    };
    struct Vu1LazyFlags
    {
        static constexpr uint32_t kCapacity = 16u; // at most two writes per cycle stay queued for four cycles
        Vu1LazyFlag entries[kCapacity];
        uint32_t head = 0;
        uint32_t count = 0;

        void clear() { head = count = 0u; }
        Vu1LazyFlag &at(uint32_t index) { return entries[(head + index) % kCapacity]; }
        // Applies every entry that is due at `cycle`, oldest first: the same updates as commitReadyPipelines().
        void applyDue(VU1State &state, uint64_t cycle)
        {
            while (count != 0u && entries[head].readyCycle <= cycle)
            {
                const Vu1LazyFlag &entry = entries[head];
                if (entry.writesMac)
                    state.mac = entry.mac;
                if (entry.writesStatus)
                {
                    const uint32_t current = entry.status & 0xFu;
                    state.status = (state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
                }
                if (entry.writesSticky)
                    state.status = (state.status & 0x03Fu) | (entry.status & 0xFC0u);
                if (entry.writesClip)
                    state.clip = entry.clip;
                head = (head + 1u) % kCapacity;
                --count;
            }
        }
        // nullptr when the queue is full even after applying what is due (cannot happen with a four-cycle latency).
        Vu1LazyFlag *push(VU1State &state, uint64_t cycle)
        {
            if (count == kCapacity)
                applyDue(state, cycle);
            if (count == kCapacity)
                return nullptr;
            Vu1LazyFlag &entry = entries[(head + count) % kCapacity];
            ++count;
            entry = Vu1LazyFlag{};
            entry.issueCycle = cycle;
            entry.readyCycle = cycle + 4u;
            return &entry;
        }
        [[nodiscard]] bool pendingAfter(uint64_t cycle) const
        {
            return count != 0u && entries[(head + count - 1u) % kCapacity].readyCycle > cycle;
        }
    };
    Vu1LazyFlags g_vu1LazyFlags;

    // Eager path: VU1 stores wait in this small list instead of the store pipeline. A store becomes visible at the
    // next cycle boundary (ready = issue + 1), before PATH1 reads its next quadword, exactly as from the pipeline;
    // only the slot search, the commit hint and the per-kind scan are saved.
    struct Vu1EagerStore
    {
        uint64_t readyCycle;
        uint32_t address;
        uint32_t words[4];
        uint8_t laneMask;
    };
    struct Vu1EagerStores
    {
        static constexpr uint32_t kCapacity = 8u;
        Vu1EagerStore entries[kCapacity];
        uint32_t count = 0u;
    };
    Vu1EagerStores g_vu1EagerStores;

    bool vu1ProgramAllowsEager(const uint8_t *code, uint32_t codeSize)
    {
        for (uint32_t pc = 0; pc + 8u <= codeSize; pc += 8u)
        {
            uint32_t upper = 0;
            std::memcpy(&upper, code + pc + 4u, sizeof(upper));
            const uint32_t op = upper & 0x3Fu;
            bool outerProduct = op == 0x2Eu; // OPMSUB
            if (op >= 0x3Cu)
                outerProduct = ((upper & 3u) | ((upper >> 4) & 0x7Cu)) == 0x2Eu; // OPMULA
            if (!outerProduct)
                continue;
            const uint32_t lanes = DEST(upper) & 0xEu;
            if (lanes != 0u && lanes != 0xEu)
                return false;
        }
        return true;
    }

#if defined(_MSC_VER)
#define PS2X_VU_FORCEINLINE __forceinline
#define PS2X_VU_NOINLINE __declspec(noinline)
#else
#define PS2X_VU_FORCEINLINE inline __attribute__((always_inline))
#define PS2X_VU_NOINLINE __attribute__((noinline))
#endif

    // Index of the lowest set bit of a non-zero value (same as std::countr_zero there). MSVC without /arch:AVX2
    // compiles std::countr_zero to a runtime CPU check plus bsf/tzcnt on every call.
    PS2X_VU_FORCEINLINE uint32_t lowestSetBit(uint32_t nonZero) noexcept
    {
#if defined(_MSC_VER)
        unsigned long index = 0;
        _BitScanForward(&index, nonZero);
        return static_cast<uint32_t>(index);
#else
        return static_cast<uint32_t>(std::countr_zero(nonZero));
#endif
    }

    // Reset XGKICK control state without zeroing the 64 KB packet buffer (a 64 KB memset, and often a 64 KB copy, on
    // every VU program start and every XGKICK). Every packet byte that is read was written earlier in the same kick.
    template <class Xgkick>
    void resetXgkickControl(Xgkick &x) noexcept
    {
        x.sourceAddress = 0u;
        x.totalBytes = 0u;
        x.copiedBytes = 0u;
        x.currentTagEnd = 0u;
        x.cycleCredit = 0u;
        x.issueCycle = 0u;
        x.active = false;
        x.currentTagEop = false;
    }
}

// Commit in slot order, just like a full scan. Only uncommitted writes retain their bits.
template <class Array, class Commit>
PS2X_VU_FORCEINLINE void VU1Interpreter::commitPipelineSlots(Array &array, PipelineSlotKind kind,
                                                            uint64_t &next, Commit &&commit)
{
    if (m_cycle < m_schedule.kindNext[kind])
    {
        next = std::min(next, m_schedule.kindNext[kind]);
        return;
    }
    uint16_t keep = 0;
    uint64_t kindNext = std::numeric_limits<uint64_t>::max();
    for (uint32_t bits = m_schedule.live[kind]; bits != 0; bits &= bits - 1u)
    {
        const uint32_t index = lowestSetBit(bits);
        auto &entry = array[index];
        if (entry.readyCycle > m_cycle)
        {
            kindNext = std::min(kindNext, entry.readyCycle);
            keep |= static_cast<uint16_t>(1u << index);
            continue;
        }
        commit(entry);
        entry = {};
    }
    m_schedule.live[kind] = keep;
    m_schedule.kindNext[kind] = kindNext;
    next = std::min(next, kindNext);
}

template <class Array, class Entry>
void VU1Interpreter::notePipelineSlot(PipelineSlotKind kind, const Array &array, const Entry &entry) noexcept
{
    static_assert(std::tuple_size_v<Array> <= 16);
    m_schedule.next = std::min(m_schedule.next, entry.readyCycle);
    m_schedule.kindNext[kind] = std::min(m_schedule.kindNext[kind], entry.readyCycle);
    m_schedule.live[kind] |= static_cast<uint16_t>(1u << (&entry - array.data()));
}

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    const auto zeroLive = [this](auto &array, PipelineSlotKind kind) {
        for (uint32_t bits = m_schedule.live[kind]; bits != 0; bits &= bits - 1u)
            array[lowestSetBit(bits)] = {};
    };
    zeroLive(m_flagPipeline, SlotFlag);
    zeroLive(m_storePipeline, SlotStore);
    zeroLive(m_vfWritePipeline, SlotVf);
    zeroLive(m_viWritePipeline, SlotVi);
    zeroLive(m_accWritePipeline, SlotAcc);
    for (uint32_t rows = m_schedule.dirtyVfRows; rows != 0; rows &= rows - 1u)
    {
        const uint32_t reg = lowestSetBit(rows);
        m_vfReady[reg] = {};
        m_vfLatestWrite[reg] = {};
    }
    m_schedule = {};
    m_fdiv = {};
    m_efu = {};
    if (m_unit == Unit::VU1)
        g_vu1EagerStores.count = 0u; // like the store pipeline, a new program start drops pending stores
    resetXgkickControl(m_xgkick);
    m_viReady = {};
    m_accReady = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return vuNormalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    return vuNormalizeOperand(value);
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        ps2x::health::hit("vu.nonfinite_clamp", bits);
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    // VF0 discards writes, even within a pair. FMAC flags have already been issued.
    if (dst == m_state.vf[0])
        return;

    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

namespace
{
    // Decoded form of the expression VU1Interpreter::calculateFmacExactResult evaluates for an upper instruction
    // (same op/special -> expression table), so normalizeFmacResult decodes once per instruction, not per lane.
    enum class FmacExactForm : uint8_t
    {
        None, // calculateFmacExactResult returns false
        Add,       // vs[c] + X
        Sub,       // vs[c] - X
        MAdd,      // acc[c] + vs[c] * X
        MSub,      // acc[c] - vs[c] * X
        Mul,       // vs[c] * X
        OuterMSub, // OPMSUB: c == 3 ? 0 : acc[c] - vs[left[c]] * vt[right[c]]
        OuterMul   // OPMULA: c == 3 ? 0 : vs[left[c]] * vt[right[c]]
    };
    enum class FmacExactRight : uint8_t
    {
        VtBc,  // vt[bc]
        Q,     // q
        I,     // i
        VtLane // vt[c]
    };
    struct FmacExactPlan
    {
        FmacExactForm form = FmacExactForm::None;
        FmacExactRight right = FmacExactRight::VtLane;
        uint8_t bc = 0u;
    };

    inline FmacExactPlan planFmacExact(uint32_t upper)
    {
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
        const bool isSpecial = op >= 0x3Cu;
        const uint8_t code = isSpecial ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : op;
        FmacExactPlan plan;
        if (code <= 0x0Fu)
        {
            static constexpr FmacExactForm forms[4] = {FmacExactForm::Add, FmacExactForm::Sub, FmacExactForm::MAdd,
                                                       FmacExactForm::MSub};
            plan.form = forms[code >> 2];
            plan.right = FmacExactRight::VtBc;
            plan.bc = static_cast<uint8_t>(code & 3u);
            return plan;
        }
        if (code >= 0x18u && code <= 0x1Bu)
        {
            plan.form = FmacExactForm::Mul;
            plan.right = FmacExactRight::VtBc;
            plan.bc = static_cast<uint8_t>(code & 3u);
            return plan;
        }
        const auto set = [&plan](FmacExactForm form, FmacExactRight right) {
            plan.form = form;
            plan.right = right;
        };
        switch (code)
        {
        case 0x1Cu: set(FmacExactForm::Mul, FmacExactRight::Q); break;
        case 0x1Eu: set(FmacExactForm::Mul, FmacExactRight::I); break;
        case 0x20u: set(FmacExactForm::Add, FmacExactRight::Q); break;
        case 0x21u: set(FmacExactForm::MAdd, FmacExactRight::Q); break;
        case 0x22u: set(FmacExactForm::Add, FmacExactRight::I); break;
        case 0x23u: set(FmacExactForm::MAdd, FmacExactRight::I); break;
        case 0x24u: set(FmacExactForm::Sub, FmacExactRight::Q); break;
        case 0x25u: set(FmacExactForm::MSub, FmacExactRight::Q); break;
        case 0x26u: set(FmacExactForm::Sub, FmacExactRight::I); break;
        case 0x27u: set(FmacExactForm::MSub, FmacExactRight::I); break;
        case 0x28u: set(FmacExactForm::Add, FmacExactRight::VtLane); break;
        case 0x29u: set(FmacExactForm::MAdd, FmacExactRight::VtLane); break;
        case 0x2Au: set(FmacExactForm::Mul, FmacExactRight::VtLane); break;
        case 0x2Cu: set(FmacExactForm::Sub, FmacExactRight::VtLane); break;
        case 0x2Du: set(FmacExactForm::MSub, FmacExactRight::VtLane); break;
        case 0x2Eu: set(isSpecial ? FmacExactForm::OuterMul : FmacExactForm::OuterMSub, FmacExactRight::VtLane); break;
        default: break; // None
        }
        return plan;
    }

    // One lane of calculateFmacExactResult for a plan whose form is not None: the same long double expression.
    inline long double evalFmacExact(const FmacExactPlan &plan, uint32_t component, const float *vsRaw,
                                     const float *vtRaw, const float *accRaw, long double q, long double i)
    {
        const auto operand = [](float value) { return static_cast<long double>(vuNormalizeOperand(value)); };
        static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
        if (plan.form == FmacExactForm::OuterMSub)
            return component == 3u ? 0.0L
                                   : operand(accRaw[component]) - operand(vsRaw[left[component]]) * operand(vtRaw[right[component]]);
        if (plan.form == FmacExactForm::OuterMul)
            return component == 3u ? 0.0L : operand(vsRaw[left[component]]) * operand(vtRaw[right[component]]);
        long double x;
        switch (plan.right)
        {
        case FmacExactRight::VtBc: x = operand(vtRaw[plan.bc]); break;
        case FmacExactRight::Q: x = q; break;
        case FmacExactRight::I: x = i; break;
        default: x = operand(vtRaw[component]); break;
        }
        const long double s = operand(vsRaw[component]);
        switch (plan.form)
        {
        case FmacExactForm::Add: return s + x;
        case FmacExactForm::Sub: return s - x;
        case FmacExactForm::MAdd: return operand(accRaw[component]) + s * x;
        case FmacExactForm::MSub: return operand(accRaw[component]) - s * x;
        default: return s * x; // Mul
        }
    }
}

namespace
{
#if defined(_M_X64) || defined(_M_AMD64) || defined(__SSE2__)
#define PS2X_VU_FMAC_SSE2 1
    // vuNormalizeOperand on four float lanes (pure integer bit operations, identical per lane).
    inline __m128 vuNormalizeOperands4ps(__m128 value)
    {
        const __m128i bits = _mm_castps_si128(value);
        const __m128i sign = _mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        const __m128i exponent = _mm_and_si128(_mm_srli_epi32(bits, 23), _mm_set1_epi32(0xFF));
        const __m128i isZero = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
        const __m128i isMax = _mm_cmpeq_epi32(exponent, _mm_set1_epi32(0xFF));
        const __m128i clamped = _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF));
        const __m128i keep = _mm_andnot_si128(_mm_or_si128(isZero, isMax), bits);
        return _mm_castsi128_ps(
            _mm_or_si128(keep, _mm_or_si128(_mm_and_si128(isZero, sign), _mm_and_si128(isMax, clamped))));
    }

    // Four lanes as doubles: lo = lanes 0,1; hi = lanes 2,3. On MSVC long double is double, so these are exactly
    // the values and operations of the scalar long double code (IEEE double, current MXCSR rounding mode).
    struct FmacLanesPd
    {
        __m128d lo;
        __m128d hi;
    };
    inline FmacLanesPd fmacWiden(__m128 value)
    {
        return {_mm_cvtps_pd(value), _mm_cvtps_pd(_mm_movehl_ps(value, value))};
    }
    inline FmacLanesPd fmacMul(const FmacLanesPd &a, const FmacLanesPd &b)
    {
        return {_mm_mul_pd(a.lo, b.lo), _mm_mul_pd(a.hi, b.hi)};
    }

    // normalizeFmacExactResult's tests on an exact result, as 4-bit lane masks (bit c = component c):
    // sign bit; == 0; > FLT_MAX; < FLT_MIN and != 0 (the else-if chain; NaN fails every comparison).
    struct FmacExactMasks
    {
        uint32_t sign;
        uint32_t zero;
        uint32_t over;
        uint32_t under;
    };
    inline FmacExactMasks fmacExactMasks(const FmacLanesPd &exact)
    {
        const __m128d absMask = _mm_castsi128_pd(_mm_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
        const __m128d zero = _mm_setzero_pd();
        const __m128d maximum = _mm_set1_pd(static_cast<double>(std::numeric_limits<float>::max()));
        const __m128d minimum = _mm_set1_pd(static_cast<double>(std::numeric_limits<float>::min()));
        const __m128d absLo = _mm_and_pd(exact.lo, absMask);
        const __m128d absHi = _mm_and_pd(exact.hi, absMask);
        const auto mask = [](__m128d lo, __m128d hi) {
            return static_cast<uint32_t>(_mm_movemask_pd(lo)) | (static_cast<uint32_t>(_mm_movemask_pd(hi)) << 2);
        };
        FmacExactMasks masks;
        masks.sign = mask(exact.lo, exact.hi);
        masks.zero = mask(_mm_cmpeq_pd(absLo, zero), _mm_cmpeq_pd(absHi, zero));
        masks.over = mask(_mm_cmpgt_pd(absLo, maximum), _mm_cmpgt_pd(absHi, maximum));
        masks.under = mask(_mm_cmplt_pd(absLo, minimum), _mm_cmplt_pd(absHi, minimum)) & ~masks.zero;
        return masks;
    }

    // dest (x = bit 3 ... w = bit 0) as a lane mask (bit c = component c).
    inline uint32_t fmacDestLanes(uint8_t dest)
    {
        return ((dest >> 3) & 1u) | ((dest >> 1) & 2u) | ((dest << 1) & 4u) | ((dest << 3) & 8u);
    }

    // All four lanes of evalFmacExact(plan, c, ...) for a plan whose form is not None (same expressions).
    inline FmacLanesPd fmacExact4(const FmacExactPlan &plan, const float *vsRaw, const float *vtRaw,
                                  const float *accRaw, float qNormalized, float iNormalized)
    {
        const __m128 vs = vuNormalizeOperands4ps(_mm_loadu_ps(vsRaw));
        const __m128 vt = vuNormalizeOperands4ps(_mm_loadu_ps(vtRaw));
        if (plan.form == FmacExactForm::OuterMSub || plan.form == FmacExactForm::OuterMul)
        {
            // left = vs[1,2,0,3], right = vt[2,0,1,3]; component 3 is 0.0.
            const FmacLanesPd product = fmacMul(fmacWiden(_mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1))),
                                                fmacWiden(_mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2))));
            FmacLanesPd result = product;
            if (plan.form == FmacExactForm::OuterMSub)
            {
                const FmacLanesPd acc = fmacWiden(vuNormalizeOperands4ps(_mm_loadu_ps(accRaw)));
                result = {_mm_sub_pd(acc.lo, product.lo), _mm_sub_pd(acc.hi, product.hi)};
            }
            result.hi = _mm_unpacklo_pd(result.hi, _mm_setzero_pd());
            return result;
        }
        FmacLanesPd x;
        switch (plan.right)
        {
        case FmacExactRight::VtBc:
        {
            float lanes[4];
            _mm_storeu_ps(lanes, vt);
            x.lo = x.hi = _mm_set1_pd(static_cast<double>(lanes[plan.bc]));
            break;
        }
        case FmacExactRight::Q:
            x.lo = x.hi = _mm_set1_pd(static_cast<double>(qNormalized));
            break;
        case FmacExactRight::I:
            x.lo = x.hi = _mm_set1_pd(static_cast<double>(iNormalized));
            break;
        default:
            x = fmacWiden(vt);
            break;
        }
        const FmacLanesPd s = fmacWiden(vs);
        switch (plan.form)
        {
        case FmacExactForm::Add:
            return {_mm_add_pd(s.lo, x.lo), _mm_add_pd(s.hi, x.hi)};
        case FmacExactForm::Sub:
            return {_mm_sub_pd(s.lo, x.lo), _mm_sub_pd(s.hi, x.hi)};
        case FmacExactForm::MAdd:
        {
            const FmacLanesPd acc = fmacWiden(vuNormalizeOperands4ps(_mm_loadu_ps(accRaw)));
            const FmacLanesPd product = fmacMul(s, x);
            return {_mm_add_pd(acc.lo, product.lo), _mm_add_pd(acc.hi, product.hi)};
        }
        case FmacExactForm::MSub:
        {
            const FmacLanesPd acc = fmacWiden(vuNormalizeOperands4ps(_mm_loadu_ps(accRaw)));
            const FmacLanesPd product = fmacMul(s, x);
            return {_mm_sub_pd(acc.lo, product.lo), _mm_sub_pd(acc.hi, product.hi)};
        }
        default: // Mul
            return fmacMul(s, x);
        }
    }

    // The operands of an FMAC instruction as they are, for the console's arithmetic.
    struct FmacRawOperands
    {
        __m128 left;
        __m128 right;
    };
    inline FmacRawOperands fmacRawOperands(const FmacExactPlan &plan, const float *vsRaw, const float *vtRaw, float q, float i)
    {
        const __m128 vs = _mm_loadu_ps(vsRaw), vt = _mm_loadu_ps(vtRaw);
        if (plan.form == FmacExactForm::OuterMSub || plan.form == FmacExactForm::OuterMul)
            return {_mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2))};
        switch (plan.right)
        {
        case FmacExactRight::VtBc: return {vs, _mm_load1_ps(vtRaw + plan.bc)};
        case FmacExactRight::Q: return {vs, _mm_load1_ps(&q)};
        case FmacExactRight::I: return {vs, _mm_load1_ps(&i)};
        default: return {vs, vt};
        }
    }
    inline __m128 fmacConsole(FmacExactForm form, const FmacRawOperands &x, const float *acc, ps2x_exact::Flags &flags)
    {
        switch (form)
        {
        case FmacExactForm::Add: return ps2x_exact::add(x.left, x.right, flags);
        case FmacExactForm::Sub: return ps2x_exact::sub(x.left, x.right, flags);
        case FmacExactForm::MAdd: return ps2x_exact::madd(_mm_loadu_ps(acc), x.left, x.right, flags);
        case FmacExactForm::MSub:
        case FmacExactForm::OuterMSub: return ps2x_exact::msub(_mm_loadu_ps(acc), x.left, x.right, flags);
        default: return ps2x_exact::mul(x.left, x.right, flags);
        }
    }

    // normalizeFmacExactResult(result[c], exact[c]) for every dest lane, from the masks; returns the lane flags.
    inline void fmacApplyExactMasks(const FmacExactMasks &masks, uint8_t dest, float *result, uint8_t laneFlags[4])
    {
        const uint32_t destLanes = fmacDestLanes(dest);
        for (uint32_t component = 0; component < 4u; ++component)
        {
            laneFlags[component] = 0u;
            if (((destLanes >> component) & 1u) == 0u)
                continue;
            const uint32_t negative = (masks.sign >> component) & 1u;
            uint32_t flags = negative << 1;
            if (((masks.zero >> component) & 1u) != 0u)
            {
                flags |= 0x1u;
                const uint32_t bits = negative << 31;
                std::memcpy(&result[component], &bits, sizeof(bits));
            }
            else if (((masks.over >> component) & 1u) != 0u)
            {
                flags |= 0x8u;
                const uint32_t bits = (negative << 31) | 0x7F7FFFFFu;
                std::memcpy(&result[component], &bits, sizeof(bits));
            }
            else if (((masks.under >> component) & 1u) != 0u)
            {
                flags |= 0x5u;
                const uint32_t bits = negative << 31;
                std::memcpy(&result[component], &bits, sizeof(bits));
            }
            laneFlags[component] = static_cast<uint8_t>(flags);
        }
    }
#endif
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    // Same per-lane outcome as calling calculateFmacExactResult(component, ...) for each lane: whether an exact
    // expression exists depends only on the instruction, so it is decoded once (planFmacExact).
    const uint32_t upper = m_currentUpperInstruction;
    const FmacExactPlan plan = planFmacExact(upper);
    if (plan.form != FmacExactForm::None)
    {
#if PS2X_VU_FMAC_SSE2
        if (PS2X_VU_EXACT_HERE)
        {
            ps2x_exact::Flags flags;
            const __m128 value = fmacConsole(plan.form, fmacRawOperands(plan, m_state.vf[FS(upper)], m_state.vf[FT(upper)],
                                                                        m_state.q, m_state.i), m_state.acc, flags);
            _mm_storeu_ps(result, value);
            if (plan.form == FmacExactForm::OuterMul || plan.form == FmacExactForm::OuterMSub)
            {
                result[3] = 0.0f;
                flags = {(flags.zero & 7u) | 8u, flags.sign & 7u, flags.under & 7u, flags.over & 7u};
            }
            for (uint32_t c = 0; c < 4u; ++c)
                laneFlags[c] = (dest & laneForComponent(c)) == 0u ? 0u
                    : static_cast<uint8_t>((flags.zero >> c & 1u) | (flags.sign >> c & 1u) << 1 | (flags.under >> c & 1u) << 2 | (flags.over >> c & 1u) << 3);
            return;
        }
        if constexpr (sizeof(long double) == sizeof(double))
        {
            // All four lanes at once (the same double values and operations as evalFmacExact), then the same
            // per-lane normalisation as normalizeFmacExactResult.
            const FmacLanesPd exact = fmacExact4(plan, m_state.vf[FS(upper)], m_state.vf[FT(upper)], m_state.acc,
                                                 vuNormalizeOperand(m_state.q), vuNormalizeOperand(m_state.i));
            fmacApplyExactMasks(fmacExactMasks(exact), dest, result, laneFlags);
            return;
        }
#endif
        const float *vsRaw = m_state.vf[FS(upper)];
        const float *vtRaw = m_state.vf[FT(upper)];
        const long double q = static_cast<long double>(vuNormalizeOperand(m_state.q));
        const long double i = static_cast<long double>(vuNormalizeOperand(m_state.i));
        for (uint32_t component = 0; component < 4u; ++component)
        {
            laneFlags[component] = 0u;
            if ((dest & laneForComponent(component)) == 0u)
                continue;
            const long double exactResult = evalFmacExact(plan, component, vsRaw, vtRaw, m_state.acc, q, i);
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
        }
        return;
    }

    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(vuNormalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    bool negative;
    if constexpr (sizeof(long double) == sizeof(double))
    {
        // Same answer as std::signbit for every value (incl. -0 and NaN), without MSVC's out-of-line CRT call.
        uint64_t exactBits = 0;
        const double exactDouble = static_cast<double>(exactResult);
        std::memcpy(&exactBits, &exactDouble, sizeof(exactBits));
        negative = (exactBits >> 63) != 0u;
    }
    else
    {
        negative = std::signbit(exactResult);
    }
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
#if PS2X_VU_FMAC_SSE2
    if (PS2X_VU_EXACT_HERE)
    {
        const FmacRawOperands x = fmacRawOperands(planFmacExact(upper), m_state.vf[fs], m_state.vf[ft], m_state.q, m_state.i);
        ps2x_exact::Flags flags;
        ps2x_exact::mul(x.left, x.right, flags);
        const uint32_t lanes = fmacDestLanes(dest);
        return static_cast<uint32_t>((flags.zero & lanes) != 0u) | static_cast<uint32_t>((flags.sign & lanes) != 0u) << 1 |
               static_cast<uint32_t>((flags.under & lanes) != 0u) << 2 | static_cast<uint32_t>((flags.over & lanes) != 0u) << 3;
    }
    if constexpr (sizeof(long double) == sizeof(double))
    {
        // Every lane's product flags at once: the same left/right operands and exact double product per lane as
        // the loop below; a lane's flags only reach extraSticky if the lane is in dest.
        const __m128 vs = vuNormalizeOperands4ps(_mm_loadu_ps(m_state.vf[fs]));
        const __m128 vt = vuNormalizeOperands4ps(_mm_loadu_ps(m_state.vf[ft]));
        const __m128 left = op == 0x2Eu ? _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1)) : vs;
        __m128 right;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            float lanes[4];
            _mm_storeu_ps(lanes, vt);
            right = _mm_set1_ps(lanes[(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = _mm_set1_ps(vuNormalizeOperand(m_state.q));
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = _mm_set1_ps(vuNormalizeOperand(m_state.i));
        }
        else if (op == 0x2Eu)
        {
            right = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
        }
        else
        {
            right = vt;
        }
        const FmacExactMasks masks = fmacExactMasks(fmacMul(fmacWiden(left), fmacWiden(right)));
        const uint32_t destLanes = fmacDestLanes(dest);
        if ((masks.sign & destLanes) != 0u)
            extraSticky |= 0x2u;
        if ((masks.zero & destLanes) != 0u)
            extraSticky |= 0x1u;
        if ((masks.over & destLanes) != 0u)
            extraSticky |= 0x8u;
        if ((masks.under & destLanes) != 0u)
            extraSticky |= 0x5u;
        return extraSticky;
    }
#endif
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = vuNormalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = vuNormalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = vuNormalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = vuNormalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = vuNormalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = vuNormalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    queueFmacFlags(mac, status, extraSticky);
}

// AOT already has the packed registers. Both paths use the same queue and latency.
void VU1Interpreter::queueFmacFlags(uint32_t mac, uint32_t status, uint32_t extraSticky)
{
    if (m_unit == Unit::VU1 && g_vu1Eager.runActive)
    {
        if (Vu1LazyFlag *lazy = g_vu1LazyFlags.push(m_state, m_cycle))
        {
            lazy->mac = mac;
            lazy->status = status;
            lazy->extraSticky = extraSticky;
            lazy->writesMac = true;
            lazy->writesStatus = true;
        }
        else
            reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }

    FlagPipelineEntry *entry = nullptr;
    for (FlagPipelineEntry &candidate : m_flagPipeline)
    {
        if (!candidate.valid)
        {
            entry = &candidate;
            break;
        }
    }
    if (!entry)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }

    *entry = {};
    entry->valid = true;
    entry->readyCycle = m_cycle + kFmacLatency;
    notePipelineSlot(SlotFlag, m_flagPipeline, *entry);
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    if (m_unit == Unit::VU1 && g_vu1Eager.runActive)
    {
        for (uint32_t i = 0; i < g_vu1LazyFlags.count; ++i)
            if (g_vu1LazyFlags.at(i).issueCycle == m_cycle)
                g_vu1LazyFlags.at(i).writesStatus = false;
        if (Vu1LazyFlag *lazy = g_vu1LazyFlags.push(m_state, m_cycle))
        {
            lazy->status = static_cast<uint32_t>(immediate) & 0xFC0u;
            lazy->writesSticky = true;
        }
        else
            reportReservedInstruction(false, 0xFFFFFFFEu);
        return;
    }
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.readyCycle == m_cycle + kFmacLatency)
            entry.writesStatus = false;
    }

    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.readyCycle = m_cycle + kFmacLatency;
            notePipelineSlot(SlotFlag, m_flagPipeline, entry);
            entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
            entry.writesSticky = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    if (m_unit == Unit::VU1 && g_vu1Eager.runActive)
    {
        if (Vu1LazyFlag *lazy = g_vu1LazyFlags.push(m_state, m_cycle))
        {
            lazy->clip = m_workingClip;
            lazy->writesClip = true;
        }
        else
            reportReservedInstruction(true, 0xFFFFFFFDu);
        return;
    }
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.readyCycle = m_cycle + kFmacLatency;
            notePipelineSlot(SlotFlag, m_flagPipeline, entry);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    if (m_unit == Unit::VU1 && g_vu1Eager.runActive)
    {
        for (uint32_t i = 0; i < g_vu1LazyFlags.count; ++i)
            if (g_vu1LazyFlags.at(i).issueCycle == m_cycle)
                g_vu1LazyFlags.at(i).writesClip = false;
        if (Vu1LazyFlag *lazy = g_vu1LazyFlags.push(m_state, m_cycle))
        {
            lazy->clip = m_workingClip;
            lazy->writesClip = true;
        }
        else
            reportReservedInstruction(false, 0xFFFFFFFAu);
        return;
    }
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (entry.valid && entry.readyCycle == m_cycle + kFmacLatency)
            entry.writesClip = false;
    }
    for (FlagPipelineEntry &entry : m_flagPipeline)
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.readyCycle = m_cycle + kFmacLatency;
            notePipelineSlot(SlotFlag, m_flagPipeline, entry);
            entry.clip = m_workingClip;
            entry.writesClip = true;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    if (!PS2X_VU_EXACT_HERE)
        value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_schedule.next = std::min(m_schedule.next, m_fdiv.readyCycle);
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    if (!PS2X_VU_EXACT_HERE)
        value = normalizeResult(value, ignoredFlags);
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            m_schedule.next = std::min(m_schedule.next, entry.readyCycle);
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    // Opt-in diagnostic: PS2X_VU1_STORE_WATCH=<hex qword> logs VU1 stores to that data qword.
    static const uint32_t s_storeWatch = []() {
        const char *value = std::getenv("PS2X_VU1_STORE_WATCH");
        return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 16)) : 0xFFFFFFFFu;
    }();
    static uint32_t s_storeWatchLogs = 0u;
    if (m_unit == Unit::VU1 && address == s_storeWatch * 16u && s_storeWatchLogs < 40u)
    {
        ++s_storeWatchLogs;
        std::cerr << "[VU1:store-watch] pc=0x" << std::hex << m_state.pc << " mask=0x"
                  << static_cast<uint32_t>(laneMask) << " words=" << words[0] << "," << words[1] << ","
                  << words[2] << "," << words[3] << " top=0x" << m_state.top << " vi=";
        for (int reg = 0; reg < 16; ++reg)
            std::cerr << (m_state.vi[reg] & 0xFFFF) << (reg == 15 ? "" : ",");
        std::cerr << std::dec << std::endl;
        if (s_storeWatchLogs <= 3u && m_activeVuData != nullptr)
        {
            for (uint32_t k = 0; k < 24u; ++k)
            {
                const uint32_t q = ((m_state.top & 0x3FFu) + k) & 0x3FFu;
                uint32_t w[4];
                std::memcpy(w, m_activeVuData + q * 16u, sizeof(w));
                std::cerr << "[VU1:store-top] top+" << k << "=0x" << std::hex << w[0] << "," << w[1] << ","
                          << w[2] << "," << w[3] << std::dec << std::endl;
            }
        }
    }
    // Opt-in diagnostic (PS2X_VU1_KICK_DEBUG): which instruction writes the X word of the last qword?
    static const bool s_watchLastStore = std::getenv("PS2X_VU1_KICK_DEBUG") != nullptr;
    static uint32_t s_storeLogs = 0u;
    if (s_watchLastStore && m_unit == Unit::VU1 && address == m_activeVuDataSize - 16u &&
        (laneMask & 0x8u) != 0u && s_storeLogs < 24u)
    {
        ++s_storeLogs;
        std::cerr << "[VU1:store-last-x] pc=0x" << std::hex << m_state.pc << " mask=0x"
                  << static_cast<uint32_t>(laneMask) << " x=0x" << words[0] << " top=0x" << m_state.top << " vi=";
        for (int reg = 0; reg < 16; ++reg)
            std::cerr << (m_state.vi[reg] & 0xFFFF) << (reg == 15 ? "" : ",");
        std::cerr << std::dec << std::endl;
    }
    if (m_unit == Unit::VU1 && g_vu1Eager.runActive && g_vu1EagerStores.count < Vu1EagerStores::kCapacity)
    {
        Vu1EagerStore &entry = g_vu1EagerStores.entries[g_vu1EagerStores.count++];
        entry.readyCycle = m_cycle + 1u;
        entry.address = address;
        std::memcpy(entry.words, words, sizeof(entry.words));
        entry.laneMask = laneMask;
        return;
    }
    for (PendingStore &store : m_storePipeline)
    {
        if (!store.valid)
        {
            store.valid = true;
            store.readyCycle = m_cycle + 1u;
            notePipelineSlot(SlotStore, m_storePipeline, store);
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineSlot(SlotVf, m_vfWritePipeline, write);
            // AOT block exits bypass markPairWrites but still set both VF row arrays.
            m_schedule.dirtyVfRows |= 1u << reg;
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_vfLatestWrite[reg][component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineSlot(SlotVi, m_viWritePipeline, write);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = write.sequence;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineSlot(SlotAcc, m_accWritePipeline, write);
            write.sequence = ++m_nextWriteSequence;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_accLatestWrite[component] = write.sequence;
            }
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

// AOT starts from resetScheduler with eager execution disabled. Its generated
// stores and ACC writes retire inside the block, so neither queue can be live.
// Keep flag, Q/P and register retirement shared, including their order.
template <bool Aot>
void VU1Interpreter::commitReadyPipelines()
{
    if (!Aot && m_unit == Unit::VU1 && g_vu1EagerStores.count != 0u)
    {
        Vu1EagerStores &stores = g_vu1EagerStores;
        uint32_t kept = 0u;
        for (uint32_t i = 0; i < stores.count; ++i)
        {
            const Vu1EagerStore &store = stores.entries[i];
            if (store.readyCycle > m_cycle)
            {
                stores.entries[kept++] = store;
                continue;
            }
            if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
            {
                uint32_t oldWords[4]{};
                std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((store.laneMask & laneForComponent(component)) != 0u)
                        oldWords[component] = store.words[component];
                }
                std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
            }
        }
        stores.count = kept;
    }
    if (!Aot && m_cycle < m_schedule.next)
        return;
    uint64_t next = std::numeric_limits<uint64_t>::max();
    const auto later = [&](uint64_t readyCycle) {
        if (readyCycle > m_cycle)
        {
            next = std::min(next, readyCycle);
            return true;
        }
        return false;
    };
    commitPipelineSlots(m_flagPipeline, SlotFlag, next, [&](FlagPipelineEntry &entry) {
        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
        {
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        }
        if (entry.writesClip)
            m_state.clip = entry.clip;
    });

    if (m_fdiv.valid && !later(m_fdiv.readyCycle))
    {
        if (!Aot && m_unit == Unit::VU1 && g_vu1LazyFlags.count != 0u)
            g_vu1LazyFlags.applyDue(m_state, m_cycle); // flag writes commit before the divide's status bits
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv = {};
    }

    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (entry.valid && !later(entry.readyCycle))
        {
            m_state.p = entry.value;
            entry = {};
        }
    }

    if constexpr (!Aot)
    {
        commitPipelineSlots(m_storePipeline, SlotStore, next, [&](PendingStore &store) {
            if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
            {
                uint32_t oldWords[4]{};
                std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((store.laneMask & laneForComponent(component)) != 0u)
                        oldWords[component] = store.words[component];
                }
                std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
            }
        });
    }

    commitPipelineSlots(m_vfWritePipeline, SlotVf, next, [&](PendingVfWrite &write) {
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_vfLatestWrite[write.reg][component] == write.sequence)
            {
                m_state.vf[write.reg][component] = write.value[component];
            }
        }
    });

    commitPipelineSlots(m_viWritePipeline, SlotVi, next, [&](PendingViWrite &write) {
        if (m_viLatestWrite[write.reg] == write.sequence)
            m_state.vi[write.reg] = static_cast<int16_t>(write.value);
    });

    if constexpr (!Aot)
    {
        commitPipelineSlots(m_accWritePipeline, SlotAcc, next, [&](PendingAccWrite &write) {
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((write.laneMask & laneForComponent(component)) != 0u &&
                    m_accLatestWrite[component] == write.sequence)
                {
                    m_state.acc[component] = write.value[component];
                }
            }
        });
    }
    m_schedule.next = next;
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        // One modulo and a 16-byte copy when the qword does not wrap the VU data memory (always, for qword-aligned
        // sizes); the byte loop keeps the exact wrap-around behaviour otherwise.
        const uint32_t start = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize;
        if (start + 16u <= m_activeVuDataSize)
        {
            std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + start, 16u);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + i) % m_activeVuDataSize;
                m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[source];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else // IMAGE, and FLG=3 which the GIF treats exactly like IMAGE
                tagBytes += static_cast<uint64_t>(nloop) * 16u;

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                static const bool s_logBadKicks = std::getenv("PS2X_VU1_KICK_DEBUG") != nullptr;
                static uint32_t s_badKickLogs = 0u;
                if (s_logBadKicks && s_badKickLogs < 24u)
                {
                    ++s_badKickLogs;
                    uint64_t tagHi = 0;
                    std::memcpy(&tagHi, m_xgkick.packet.data() + qwordOffset + 8u, sizeof(tagHi));
                    std::cerr << "[VU1:xgkick-bad] src=0x" << std::hex << m_xgkick.sourceAddress
                              << " off=0x" << qwordOffset << " tagLo=0x" << tagLo << " tagHi=0x" << tagHi
                              << std::dec << " nloop=" << nloop << " flg=" << format << " nreg=" << nreg << std::endl;
                }
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    if (g_vu1KickTap.enabled && m_unit == Unit::VU1)
    {
        const uint32_t size = m_xgkick.totalBytes;
        g_vu1KickTap.hash = fnv1a(reinterpret_cast<const uint8_t *>(&size), sizeof(size),
                                  g_vu1KickTap.packets == 0u ? kFnvOffset : g_vu1KickTap.hash);
        g_vu1KickTap.hash = fnv1a(m_xgkick.packet.data(), size, g_vu1KickTap.hash);
        ++g_vu1KickTap.packets;
        g_vu1KickTap.bytes += size;
    }
    if (g_vu1KickTap.enabled && g_vu1KickTap.suppressGs && m_unit == Unit::VU1)
    {
        m_xgkick.active = false;
        return;
    }
    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    // Opt-in diagnostic (PS2X_VU1_KICK_DEBUG): report kicks from the last qword and dump VU1 memory once.
    static const bool s_kickDebug = std::getenv("PS2X_VU1_KICK_DEBUG") != nullptr;
    if (s_kickDebug && sourceAddress == m_activeVuDataSize - 16u)
    {
        static uint32_t s_logs = 0u;
        if (s_logs < 12u)
        {
            ++s_logs;
            std::cerr << "[VU1:kick-last] pc=0x" << std::hex << m_state.pc << " top=0x" << m_state.top
                      << " itop=0x" << m_state.itop << " vi=";
            for (int reg = 0; reg < 16; ++reg)
                std::cerr << (m_state.vi[reg] & 0xFFFF) << (reg == 15 ? "" : ",");
            std::cerr << std::dec << std::endl;
            if (s_logs == 1u)
            {
                std::ofstream("vu1_data.bin", std::ios::binary)
                    .write(reinterpret_cast<const char *>(m_activeVuData), m_activeVuDataSize);
                if (m_cachedVuCode != nullptr)
                    std::ofstream("vu1_code.bin", std::ios::binary)
                        .write(reinterpret_cast<const char *>(m_cachedVuCode), m_cachedCodeSize);
            }
        }
    }
    resetXgkickControl(m_xgkick);
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    commitReadyPipelines();
    progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
        advanceOneCycle();
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    if (m_unit == Unit::VU1 && g_vu1EagerStores.count != 0u)
        return true;
    // An eagerly applied VF / ACC write counts as pending for as long as the queued one would have.
    if (m_unit == Unit::VU1 && (g_vu1Eager.pendingUntil > m_cycle || g_vu1LazyFlags.pendingAfter(m_cycle)))
        return true;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    for (const FlagPipelineEntry &entry : m_flagPipeline)
        if (entry.valid)
            return true;
    for (const PendingStore &store : m_storePipeline)
        if (store.valid)
            return true;
    for (const PendingVfWrite &write : m_vfWritePipeline)
        if (write.valid)
            return true;
    for (const PendingViWrite &write : m_viWritePipeline)
        if (write.valid)
            return true;
    for (const PendingAccWrite &write : m_accWritePipeline)
        if (write.valid)
            return true;
    return false;
}

void VU1Interpreter::flushPipelines()
{
    // While a PATH1 transfer is the only thing in flight (no queued register, store, flag, Q or P write), each
    // cycle's commit has nothing to do and pipelinesPending() stays true because the transfer is active, so the
    // cycles can be stepped directly: the same cycle count, the same per-cycle transfer progress, no re-scan.
    const auto onlyTransferInFlight = [this]() {
        if (m_fdiv.valid || (m_unit == Unit::VU1 && g_vu1EagerStores.count != 0u))
            return false;
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                return false;
        for (const FlagPipelineEntry &entry : m_flagPipeline)
            if (entry.valid)
                return false;
        for (const PendingStore &store : m_storePipeline)
            if (store.valid)
                return false;
        for (const PendingVfWrite &write : m_vfWritePipeline)
            if (write.valid)
                return false;
        for (const PendingViWrite &write : m_viWritePipeline)
            if (write.valid)
                return false;
        for (const PendingAccWrite &write : m_accWritePipeline)
            if (write.valid)
                return false;
        return true;
    };
    while (pipelinesPending())
    {
        if (m_xgkick.active && onlyTransferInFlight())
        {
            while (m_xgkick.active)
            {
                ++m_cycle;
                m_state.cycles = m_cycle;
                progressXgkick();
            }
            continue;
        }
        if (!m_xgkick.active && m_unit == Unit::VU1 && onlyTransferInFlight())
        {
            // Nothing queued and no transfer: what keeps the run "pending" is only an eagerly applied write or a
            // lazy flag entry whose ready cycle has not come yet. Their cycles have no per-cycle work (commits find
            // nothing, flags are applied at the end of run()), so the clock moves straight to the last of them.
            uint64_t until = g_vu1Eager.pendingUntil;
            if (g_vu1LazyFlags.count != 0u)
                until = std::max(until, g_vu1LazyFlags.entries[(g_vu1LazyFlags.head + g_vu1LazyFlags.count - 1u) %
                                                               Vu1LazyFlags::kCapacity].readyCycle);
            if (until > m_cycle)
            {
                m_cycle = until;
                m_state.cycles = m_cycle;
                continue;
            }
        }
        advanceOneCycle();
    }
}

namespace
{
    // Plain chained max over the lanes selected by `lanes` (unselected lanes contribute 0, which cannot raise `ready`).
    // Replaces std::max({...}): MSVC lowers initializer-list max to an out-of-line vectorised _Minmax_disp call.
    inline uint64_t maxReadyLanes(uint64_t ready, uint32_t lanes, const uint64_t *lanesReady)
    {
        const uint64_t r0 = (lanes & laneForComponent(0u)) != 0u ? lanesReady[0] : uint64_t{0};
        const uint64_t r1 = (lanes & laneForComponent(1u)) != 0u ? lanesReady[1] : uint64_t{0};
        const uint64_t r2 = (lanes & laneForComponent(2u)) != 0u ? lanesReady[2] : uint64_t{0};
        const uint64_t r3 = (lanes & laneForComponent(3u)) != 0u ? lanesReady[3] : uint64_t{0};
        const uint64_t a = r0 > r1 ? r0 : r1;
        const uint64_t b = r2 > r3 ? r2 : r3;
        const uint64_t c = a > b ? a : b;
        return ready > c ? ready : c;
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        if (!usage)
            continue;
        // Same registers, same order, same maximum as a plain per-lane/per-bit scan; unused lanes contribute 0, which
        // cannot raise `ready` (it starts at m_cycle), and the VI loop stops once no read bits remain.
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            const auto &lanesReady = m_vfReady[access.reg];
            const uint32_t lanes = access.lanes;
            ready = maxReadyLanes(ready, lanes, lanesReady.data());
        }
        for (uint32_t bits = usage->viRead >> 1, reg = 1; bits != 0u && reg < m_viReady.size(); bits >>= 1, ++reg)
        {
            if ((bits & 1u) != 0u)
                ready = std::max(ready, m_viReady[reg]);
        }
        if (usage->accRead != 0u)
        {
            const uint32_t lanes = usage->accRead;
            ready = maxReadyLanes(ready, lanes, m_accReady.data());
        }
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        m_schedule.dirtyVfRows |= 1u << lowerWrite.reg;
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = m_cycle + latency;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        m_schedule.dirtyVfRows |= 1u << upperWrite.reg;
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = m_cycle + latency;
        }
    }

    // Same registers and values as testing every bit 1..15; stops once no write bits remain.
    for (uint32_t bits = static_cast<uint32_t>(decoded.lowerUsage.viWrite) >> 1, reg = 1;
         bits != 0u && reg < m_viReady.size(); bits >>= 1, ++reg)
    {
        if ((bits & 1u) != 0u)
            m_viReady[reg] = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
    }
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
            m_accReady[component] = m_cycle + kAccForwardLatency;
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
        // EFU (PCSX2 LowerOP_T3_xx): ESADD 70, ERSADD 71, ELENG 72, ERLENG 73, EATANxy 74, EATANxz 75, ESUM 76, ESQRT 78,
        // ERSQRT 79, ERCPR 7A, ESIN 7C, EATAN 7D, EEXP 7E (77 is invalid)
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x79:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7D:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x7C:
            usage.latency = 29u;
            break;
        case 0x7E:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodeEpoch = g_nextDecodeEpoch.fetch_add(1, std::memory_order_relaxed);
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    const bool replayCode = memory == nullptr && m_unit == Unit::VU1 && vuCode != nullptr && vuCode == g_vu1ReplayCode;
    if (!trackedVu1Code && !replayCode)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = replayCode ? g_vu1ReplayGeneration
                                           : (m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration());
    if (m_decodeEpoch == 0 ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    ps2x::health::hit(m_unit == Unit::VU1 ? "vu1.reserved" : "vu0.reserved", instruction);
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

#include "ps2_vu1_aot.h"

void vu1ReportAotCoverage()
{
    if (vu1AotReportRequested())
        vu1AotCoverage().report();
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    const bool aot = m_unit == Unit::VU1 && vu1AotRequested();
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    // The interpreter's own choice, as without AOT. Also used when AOT is requested but has no
    // kernel for this image or entry: nothing has run yet, so the start is the same as without AOT.
    const auto chooseEager = [&]() {
        Vu1Eager &eager = g_vu1Eager;
        if (eager.replayOverride)
        {
            eager.runActive = eager.replayEnabled; // the replay has scanned the program itself
        }
        else
        {
            if (!eager.envChecked)
            {
                eager.envChecked = true;
                const char *value = std::getenv("PS2X_VU1_EAGER");
                eager.envEnabled = value != nullptr && value[0] == '1';
            }
            eager.runActive = false;
            if (eager.envEnabled && vuCode != nullptr && memory != nullptr && vuCode == memory->getVU1Code())
            {
                const uint64_t generation = memory->getVU1CodeGeneration();
                if (eager.scannedCode != vuCode || eager.scannedGeneration != generation)
                {
                    eager.scannedCode = vuCode;
                    eager.scannedGeneration = generation;
                    eager.scannedSafe = vu1ProgramAllowsEager(vuCode, codeSize);
                }
                eager.runActive = eager.scannedSafe;
            }
        }
    };
    if (m_unit == Unit::VU1)
    {
        g_vu1Eager.pendingUntil = 0u;
        g_vu1LazyFlags.clear(); // like resetScheduler(): a new program start drops whatever was still pending
        if (aot)
            g_vu1Eager.runActive = false; // all AOT exits, including short budgets, use the reference scheduler
        else
            chooseEager();
    }
    // Recording for replay (PS2X_VU1_CAPTURE). Not while a replay is running (the tap is then already on).
    const bool capture = m_unit == Unit::VU1 && vuCode != nullptr && vuData != nullptr && !g_vu1KickTap.enabled &&
                         g_vu1Capture.wants();
    if (capture)
    {
        const bool tracked = memory != nullptr && vuCode == memory->getVU1Code() && codeSize == PS2_VU1_CODE_SIZE;
        const uint64_t generation = tracked ? memory->getVU1CodeGeneration() : 0u;
        g_vu1Capture.begin(m_state, m_cycle, vuCode, codeSize, vuData, dataSize, startPC, top, itop, maxCycles,
                           tracked ? &generation : nullptr);
    }
    const bool report = aot && vuCode && vu1AotReportRequested();
    const uint64_t before = m_cycle, entered = vu1AotStats.entered;
    bool finished = false;
#if PS2X_HAS_VU1_AOT
#define PS2X_AOT_EXACT 0
#include "ps2_vu1_aot_execute.inl"
#undef PS2X_AOT_EXACT
#define PS2X_AOT_EXACT 1
#include "ps2_vu1_aot_execute.inl"
#undef PS2X_AOT_EXACT
    finished = PS2X_VU_EXACT_HERE ? runAotExact() : runAot();
    if (aot && vu1AotStats.entered == entered)
        chooseEager(); // the kernel declined before running anything
#endif
    const uint32_t exitPc = m_state.pc;
    const uint64_t exitCycle = m_cycle;
    if (!finished)
        run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
    const bool vu0 = m_unit == Unit::VU0;
    const bool fallback = !finished && vuCode && ps2x::health::enabled() && (aot || (vu0 && vu0AotRequested()));
    if (report || fallback)
    {
        const uint8_t *tracked = memory ? (vu0 ? memory->getVU0Code() : memory->getVU1Code()) : g_vu1ReplayCode;
        const uint64_t generation = !memory ? g_vu1ReplayGeneration
                                            : (vu0 ? memory->getVU0CodeGeneration() : memory->getVU1CodeGeneration());
        const bool cached = m_cachedVuCode == vuCode && m_cachedCodeSize == codeSize && m_cachedMemory == memory &&
                            vuCode == tracked && m_cachedCodeGeneration == generation;
        const uint64_t hash = Vu1AotCoverage::imageHash(vuCode, codeSize, cached ? m_decodeEpoch : 0);
        const uint32_t pc = startPC & microAddressMask();
        if (fallback)
            ps2x::health::aot(vu0, vu1AotStats.entered != entered, hash, pc);
        if (report)
            vu1AotCoverage().record(hash, pc, m_cycle - before, vu1AotStats.entered != entered, finished, exitPc,
                                    m_cycle - exitCycle);
    }
    if (capture)
        g_vu1Capture.end(m_state, m_cycle, vuData, dataSize, finished);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;
    const RestoreVuRounding restoreRounding(useVuRounding ? previousRoundingMode : -1, PS2X_VU_EXACT_HERE);
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    const bool eagerRegisters = m_unit == Unit::VU1 && g_vu1Eager.runActive;

    // ---- block timing cache (see Vu1Blocks) ----
    Vu1Blocks &blocks = g_vu1Blocks;
    bool blocksOn = false;
    if (eagerRegisters && vuCode != nullptr)
    {
        if (!blocks.envChecked)
        {
            blocks.envChecked = true;
            const char *value = std::getenv("PS2X_VU1_BLOCKS");
            blocks.envEnabled = value != nullptr && value[0] == '1';
        }
        const bool wanted = blocks.replayOverride ? blocks.replayEnabled : blocks.envEnabled;
        const bool tracked = memory != nullptr && vuCode == memory->getVU1Code();
        const bool replayCode = memory == nullptr && vuCode == g_vu1ReplayCode;
        if (wanted && (tracked || replayCode))
        {
            const uint64_t generation = replayCode ? g_vu1ReplayGeneration : memory->getVU1CodeGeneration();
            (void)getDecodedInstructionPairForPc(vuCode, codeSize, memory, 0u); // the decode cache is this code's
            if (blocks.owner != this || blocks.program == nullptr)
                blocks.clear(); // records point into another interpreter's decode cache
            if (blocks.code != vuCode || blocks.generation != generation || blocks.codeSize != codeSize ||
                blocks.owner != this || blocks.epoch != m_decodeEpoch || blocks.program == nullptr)
            {
                blocks.selectProgram(vuCode, codeSize);
                blocks.current = nullptr;
                blocks.source = nullptr;
                blocks.code = vuCode;
                blocks.generation = generation;
                blocks.codeSize = codeSize;
                blocks.owner = this;
                blocks.epoch = m_decodeEpoch;
            }
            blocksOn = true;
        }
    }
    static const bool s_blocksDumpRequested = std::getenv("PS2X_VU1_BLOCKS_DUMP") != nullptr;
    if (blocksOn && s_blocksDumpRequested && !blocks.describePair)
    {
        blocks.describePair = [this](const uint8_t *code, uint32_t pc) {
            const DecodedInstructionPair d = decodeInstructionPair(code, pc);
            char text[256];
            std::snprintf(text, sizeof(text),
                          "%08x %08x %d %d %d %d %d %u %u %u %u %u %u %u %u %u %u %u %u %u %d %u",
                          d.upper, d.lower, d.iBit ? 1 : 0, d.eBit ? 1 : 0, d.dBit ? 1 : 0, d.tBit ? 1 : 0,
                          d.upperVfShadowReg, d.suppressedLowerVf, d.upperUsage.vfWrite.reg, d.upperUsage.vfWrite.lanes,
                          d.upperUsage.latency, d.upperUsage.vfLatency, d.lowerUsage.vfWrite.reg,
                          d.lowerUsage.vfWrite.lanes, d.lowerUsage.latency, d.lowerUsage.vfLatency,
                          d.lowerUsage.viLatency, d.upperUsage.accWrite, d.lowerUsage.viWrite,
                          static_cast<unsigned>(d.lowerUsage.pipeline), d.lowerUsage.delaysNextBranchRead ? 1 : 0,
                          static_cast<unsigned>(PipelineBranch));
            return std::string(text);
        };
    }
    const bool blocksWereOn = blocksOn;
    if (m_unit == Unit::VU1) // the cache is VU1's; VU0 may run at the same time on another thread
    {
        blocks.current = nullptr;
        blocks.learning = false;
        blocks.stale = false;
    }
    const auto busyByte = [this](uint64_t ready) -> uint8_t
    {
        return ready > m_cycle ? static_cast<uint8_t>(std::min<uint64_t>(ready - m_cycle, 255u)) : uint8_t{0};
    };
    // Timing part of the situation, from the (valid) ready arrays.
    const auto timingFromArrays = [&](Vu1Blocks::Situation &s)
    {
        for (uint32_t reg = 0; reg < 32u; ++reg)
            for (uint32_t lane = 0; lane < 4u; ++lane)
                s.b[reg * 4u + lane] = busyByte(m_vfReady[reg][lane]);
        for (uint32_t reg = 0; reg < 16u; ++reg)
            s.b[128u + reg] = busyByte(m_viReady[reg]);
        for (uint32_t lane = 0; lane < 4u; ++lane)
            s.b[144u + lane] = busyByte(m_accReady[lane]);
    };
    // The full situation "now": timing from the arrays, or from the last played step when the arrays are stale.
    const auto currentSituation = [&]() -> Vu1Blocks::Situation
    {
        Vu1Blocks::Situation s{};
        if (blocks.stale)
        {
            const Vu1Blocks::Situation &from = blocks.source->after[blocks.sourceIndex];
            const uint64_t waited = m_cycle - blocks.sourceCycle;
            for (uint32_t i = 0; i < 148u; ++i)
                s.b[i] = from.b[i] > waited ? static_cast<uint8_t>(from.b[i] - waited) : uint8_t{0};
        }
        else
            timingFromArrays(s);
        s.b[148] = m_fdiv.valid ? static_cast<uint8_t>(1u + busyByte(m_fdiv.readyCycle) % 255u) : uint8_t{0};
        s.b[149] = m_efu[0].valid ? static_cast<uint8_t>(1u + busyByte(m_efu[0].readyCycle) % 255u) : uint8_t{0};
        s.b[150] = m_efu[1].valid ? static_cast<uint8_t>(1u + busyByte(m_efu[1].readyCycle) % 255u) : uint8_t{0};
        s.b[151] = busyByte(m_efuResourceReady);
        s.b[152] = m_state.branchPending ? static_cast<uint8_t>(1u + (m_state.branchDelay & 0x7Fu)) : uint8_t{0};
        const uint32_t pc = m_state.pc;
        std::memcpy(s.b + 156, &pc, sizeof(pc));
        return s;
    };
    // Rebuilds the ready arrays from the last played step (before the reference loop takes over).
    const auto materializeTiming = [&]()
    {
        if (!blocks.stale)
            return;
        const Vu1Blocks::Situation &from = blocks.source->after[blocks.sourceIndex];
        const uint64_t base = blocks.sourceCycle;
        for (uint32_t reg = 0; reg < 32u; ++reg)
            for (uint32_t lane = 0; lane < 4u; ++lane)
                m_vfReady[reg][lane] = base + from.b[reg * 4u + lane];
        for (uint32_t reg = 0; reg < 16u; ++reg)
            m_viReady[reg] = base + from.b[128u + reg];
        for (uint32_t lane = 0; lane < 4u; ++lane)
            m_accReady[lane] = base + from.b[144u + lane];
        m_schedule.dirtyVfRows = 0xFFFFFFFFu;
        blocks.stale = false;
    };

    // The cycle whose commits are already done. advanceOneCycle() commits everything due at the new cycle and
    // nothing is queued between it and the next loop pass, so the commit at the top of the loop is only needed
    // on entry (results still in flight from an earlier run or resume).
    // Fast path for a step played from the block timing cache (see Vu1Blocks). It is the generic loop body below,
    // specialised to what holds for a played step: eager registers, a complete record whose next step is at this
    // pc, commits for this cycle already done, no diagnostic switched on. Anything else takes the generic path.
    static const bool s_fastPathDiagnostics = std::getenv("PS2X_VU1_PC_LOG") != nullptr ||
                                              std::getenv("PS2X_VU1_EXEC_TRACE") != nullptr;
    const bool fastPathAllowed = blocksOn && eagerRegisters && !s_fastPathDiagnostics && !g_vu1BlockStats.enabled &&
                                 !g_vu1OpStats.enabled;
    uint64_t committedCycle = ~0ull;
#if PS2X_VU1_GENERATED
    // Generated code (tools/vu1_codegen.py) in its own function body, so its size does not affect how this loop is
    // compiled. Runs record `genId` from its first step; returns how many steps ran.
    const auto runGenerated = [&](int genId) -> uint32_t {
        uint32_t genSteps = 0u;
        switch (genId)
        {
#include "ae3_vu1_generated_cases.inc"
        default:
            break;
        }
    vu1GenDone:
        return genSteps;
    };
#endif
    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        if (fastPathAllowed && blocksOn && m_cycle == committedCycle && blocks.current != nullptr && !blocks.learning)
        {
            Vu1Blocks::Record *const record = blocks.current;
            if (blocks.position < record->steps.size())
            {
                const Vu1Blocks::Step &step = record->steps[blocks.position];
#if PS2X_VU1_GENERATED
                if (record->genId >= 0 && blocks.position == 0u && step.pc == m_state.pc)
                {
                    // The whole record as generated straight-line code; it stops early on a budget limit, a
                    // different pc, a stop request or the end of the program, reporting how many steps ran.
                    const uint32_t genSteps = runGenerated(record->genId);
                    blocks.generatedPairs += genSteps;
                    if (genSteps != 0u)
                    {
                        blocks.position = genSteps;
                        blocks.playedPairs += genSteps;
                        blocks.stale = true;
                        blocks.source = record;
                        blocks.sourceIndex = genSteps - 1u;
                        blocks.sourceCycle = m_cycle;
                        if (programEnded)
                            break;
                        continue;
                    }
                }
#endif
                if (step.pc == m_state.pc && m_cycle + step.stall + 2u < budgetEnd)
                {
                    ++blocks.position;
                    ++blocks.playedPairs;
                    if (step.stall != 0u)
                        advanceTo(m_cycle + step.stall);
                    const DecodedInstructionPair &fastPair = *static_cast<const DecodedInstructionPair *>(step.decoded);

                    uint8_t fastVi = 0u;
                    int32_t fastOldVi = 0;
                    if (const uint32_t viWriteBits = static_cast<uint32_t>(fastPair.lowerUsage.viWrite) & 0xFFFEu; viWriteBits != 0u)
                    {
                        fastVi = static_cast<uint8_t>(lowestSetBit(viWriteBits));
                        fastOldVi = m_state.vi[fastVi];
                    }
                    const VfAccess fastUpperWrite = fastPair.upperUsage.vfWrite;
                    const VfAccess fastLowerWrite = fastPair.lowerUsage.vfWrite;
                    const bool fastHasUpper = fastUpperWrite.reg != 0u;
                    const bool fastHasLower = fastLowerWrite.reg != 0u && fastPair.suppressedLowerVf != fastLowerWrite.reg;
                    const bool fastHasDistinctLower = fastHasLower && (!fastHasUpper || fastLowerWrite.reg != fastUpperWrite.reg);

                    if (!fastPair.iBit && g_vu1LazyFlags.count != 0u)
                    {
                        const uint32_t lowerOp = fastPair.lower >> 25;
                        if (lowerOp >= 0x10u && lowerOp <= 0x1Cu)
                            g_vu1LazyFlags.applyDue(m_state, m_cycle);
                    }
                    if (fastPair.iBit)
                    {
                        execUpper(fastPair.upper);
                        float immediate = 0.0f;
                        std::memcpy(&immediate, &fastPair.lower, sizeof(immediate));
                        m_state.i = PS2X_VU_EXACT_HERE ? immediate : vuNormalizeOperand(immediate);
                    }
                    else if (fastPair.upperVfShadowReg != 0u)
                    {
                        float oldVf[4];
                        float upperVf[4];
                        std::memcpy(oldVf, m_state.vf[fastPair.upperVfShadowReg], sizeof(oldVf));
                        execUpper(fastPair.upper);
                        std::memcpy(upperVf, m_state.vf[fastPair.upperVfShadowReg], sizeof(upperVf));
                        std::memcpy(m_state.vf[fastPair.upperVfShadowReg], oldVf, sizeof(oldVf));
                        execLower(fastPair.lower, vuData, dataSize, gs, memory, fastPair.upper);
                        std::memcpy(m_state.vf[fastPair.upperVfShadowReg], upperVf, sizeof(upperVf));
                    }
                    else
                    {
                        execUpper(fastPair.upper);
                        execLower(fastPair.lower, vuData, dataSize, gs, memory, fastPair.upper);
                    }
                    m_viBranchBackupValid = false;
                    {
                        uint64_t until = g_vu1Eager.pendingUntil;
                        if (fastHasUpper && fastUpperWrite.lanes != 0u)
                            until = std::max(until, m_cycle + (fastPair.upperUsage.vfLatency != 0u ? fastPair.upperUsage.vfLatency
                                                                                                    : fastPair.upperUsage.latency));
                        if (fastHasDistinctLower && fastLowerWrite.lanes != 0u)
                            until = std::max(until, m_cycle + (fastPair.lowerUsage.vfLatency != 0u ? fastPair.lowerUsage.vfLatency
                                                                                                    : fastPair.lowerUsage.latency));
                        if (fastPair.upperUsage.accWrite != 0u)
                            until = std::max(until, m_cycle + kAccForwardLatency);
                        g_vu1Eager.pendingUntil = until;
                    }
                    if (fastVi != 0u)
                    {
                        // Eager VI (as for VF): the 16-bit result stays in place at once; readers are held back
                        // until its ready cycle by the recorded stalls, and pendingUntil keeps the end of the
                        // program on the same cycle as the queued write would.
                        m_state.vi[fastVi] = static_cast<int16_t>(m_state.vi[fastVi]);
                        const uint32_t viLatency =
                            fastPair.lowerUsage.viLatency != 0u ? fastPair.lowerUsage.viLatency : fastPair.lowerUsage.latency;
                        g_vu1Eager.pendingUntil = std::max<uint64_t>(g_vu1Eager.pendingUntil, m_cycle + viLatency);
                        if (fastPair.lowerUsage.delaysNextBranchRead)
                            recordViWriteForBranch(fastVi, fastOldVi);
                    }
                    m_state.vf[0][0] = 0.0f;
                    m_state.vf[0][1] = 0.0f;
                    m_state.vf[0][2] = 0.0f;
                    m_state.vf[0][3] = 1.0f;
                    m_state.vi[0] = 0;

                    uint32_t nextPc = m_state.pc + 8u;
                    if (nextPc >= codeSize)
                        nextPc = 0u;
                    m_state.pc = nextPc;
                    if (m_state.branchPending)
                    {
                        if (m_state.branchDelay == 0u)
                        {
                            m_state.pc = m_state.branchTarget & microAddressMask();
                            m_state.branchPending = false;
                        }
                        else
                            --m_state.branchDelay;
                    }
                    const bool dHalt = fastPair.dBit && m_state.dBitEnabled;
                    const bool tHalt = fastPair.tBit && m_state.tBitEnabled;
                    const bool haltBit = dHalt || tHalt;
                    const bool haltBranch = haltBit && fastPair.lowerUsage.pipeline == PipelineBranch;
                    if (m_state.haltAfterDelaySlot)
                    {
                        m_state.stoppedByD = m_pendingHaltD;
                        m_state.stoppedByT = m_pendingHaltT;
                        programEnded = true;
                    }
                    else if (m_state.ebit)
                        programEnded = true;
                    else if (haltBit && !haltBranch)
                    {
                        m_state.stoppedByD = dHalt;
                        m_state.stoppedByT = tHalt;
                        programEnded = true;
                    }
                    else if (fastPair.eBit)
                        m_state.ebit = true;
                    else if (haltBranch)
                    {
                        m_state.haltAfterDelaySlot = true;
                        m_pendingHaltD = dHalt;
                        m_pendingHaltT = tHalt;
                    }

                    advanceOneCycle();
                    committedCycle = m_cycle;
                    blocks.stale = true;
                    blocks.source = record;
                    blocks.sourceIndex = blocks.position - 1u;
                    blocks.sourceCycle = m_cycle;
                    if (programEnded)
                        break;
                    continue;
                }
            }
        }
        if (m_cycle != committedCycle)
        {
            commitReadyPipelines();
            committedCycle = m_cycle;
        }
        if (m_state.pc + 8u > codeSize)
            break;

        // Opt-in diagnostic: PS2X_VU1_PC_LOG=<hex pc> prints the integer registers each time VU1
        // reaches that pc (first 40 hits).
        static const uint32_t s_pcLog = []() {
            const char *value = std::getenv("PS2X_VU1_PC_LOG");
            return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 16)) : 0xFFFFFFFFu;
        }();
        if (m_unit == Unit::VU1 && m_state.pc == s_pcLog)
        {
            static uint32_t s_pcLogCount = 0u;
            if (s_pcLogCount < 40u)
            {
                ++s_pcLogCount;
                if (vuData != nullptr)
                {
                    // The batch header and its first payload qword, as the microprogram will read them.
                    for (uint32_t k = 0; k < 12u; ++k)
                    {
                        const uint32_t q = ((m_state.top & 0x3FFu) + k) & 0x3FFu;
                        if (q * 16u + 16u > dataSize)
                            break;
                        uint32_t w[4];
                        std::memcpy(w, vuData + q * 16u, sizeof(w));
                        std::cerr << "[VU1:pc-top] top+" << k << "=0x" << std::hex << w[0] << "," << w[1] << ","
                                  << w[2] << "," << w[3] << std::dec << std::endl;
                    }
                }
                static const uint32_t pcDataQword = []() {
                    const char *value = std::getenv("PS2X_VU1_STORE_WATCH");
                    return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 16)) : 0xFFFFFFFFu;
                }();
                if (pcDataQword != 0xFFFFFFFFu && vuData != nullptr && pcDataQword * 16u + 16u <= dataSize)
                {
                    uint32_t watched[4];
                    std::memcpy(watched, vuData + pcDataQword * 16u, sizeof(watched));
                    std::cerr << "[VU1:pc-data] qword=0x" << std::hex << pcDataQword << " words=" << watched[0] << ","
                              << watched[1] << "," << watched[2] << "," << watched[3] << std::dec << std::endl;
                }
                std::cerr << "[VU1:pc] pc=0x" << std::hex << m_state.pc << " top=0x" << m_state.top
                          << " itop=0x" << m_state.itop << " vi=";
                for (int reg = 0; reg < 16; ++reg)
                    std::cerr << (m_state.vi[reg] & 0xFFFF) << (reg == 15 ? "" : ",");
                std::cerr << std::dec << std::endl;
            }
        }
        if (g_vu1BlockStats.enabled && m_unit == Unit::VU1)
        {
            Vu1BlockStats &stats = g_vu1BlockStats;
            ++stats.pairs;
            if (m_state.pc != stats.lastPc + 8u)
            {
                uint64_t h = 1469598103934665603ull;
                const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
                const auto busy = [&](uint64_t ready) { return ready > m_cycle ? ready - m_cycle : 0ull; };
                for (const auto &lanes : m_vfReady)
                    mix(busy(lanes[0]) | (busy(lanes[1]) << 8) | (busy(lanes[2]) << 16) | (busy(lanes[3]) << 24));
                for (uint64_t ready : m_viReady)
                    mix(busy(ready));
                mix(busy(m_accReady[0]) | (busy(m_accReady[1]) << 8) | (busy(m_accReady[2]) << 16) | (busy(m_accReady[3]) << 24));
                mix(m_fdiv.valid ? 1ull + busy(m_fdiv.readyCycle) : 0ull);
                for (const ScalarPipelineEntry &entry : m_efu)
                    mix(entry.valid ? 1ull + busy(entry.readyCycle) : 0ull);
                mix(busy(m_efuResourceReady));
                mix(m_xgkick.active ? 1ull : 0ull);
                mix(m_state.branchPending ? 1ull + m_state.branchDelay : 0ull);
                ++stats.entries;
                ++stats.bySituation[h ^ (static_cast<uint64_t>(m_state.pc) << 48)];
                ++stats.byPc[m_state.pc];
            }
            stats.lastPc = m_state.pc;
        }
        DecodedInstructionPair slowDecoded;
        const DecodedInstructionPair *pairPointer = nullptr;
        bool playedStep = false;
        if (blocksOn)
        {
            bool budgetHit = false;
            bool restartLoop = false;
            for (;;)
            {
                Vu1Blocks::Record *record = blocks.current;
                if (record != nullptr && !blocks.learning && blocks.position < record->steps.size() &&
                    record->steps[blocks.position].pc == m_state.pc)
                {
                    // Play the next recorded step.
                    const Vu1Blocks::Step &step = record->steps[blocks.position];
                    if (m_cycle + step.stall + 2u >= budgetEnd)
                    {
                        // Too close to the cycle budget: the reference loop finishes this run.
                        materializeTiming();
                        blocks.current = nullptr;
                        blocksOn = false;
                        break;
                    }
                    if (step.stall != 0u)
                        advanceTo(m_cycle + step.stall);
                    pairPointer = static_cast<const DecodedInstructionPair *>(step.decoded);
                    playedStep = true;
                    ++blocks.position;
                    ++blocks.playedPairs;
                    break;
                }

                if ((m_state.pc & 7u) != 0u || m_state.pc / 8u >= kMaxDecodedPairs)
                {
                    materializeTiming();
                    if (blocks.learning && blocks.current != nullptr)
                    {
                        blocks.current->steps.clear();
                        blocks.current->after.clear();
                    }
                    blocks.current = nullptr;
                    blocks.learning = false;
                    blocksOn = false;
                    break;
                }
                slowDecoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
                const bool kick = !slowDecoded.iBit && slowDecoded.lowerUsage.pipeline == PipelineXgkick;
                if (record != nullptr && blocks.learning)
                {
                    if (record->steps.empty() ||
                        (record->steps.size() < Vu1Blocks::kMaxSteps && m_state.pc == blocks.lastPc + 8u && !kick))
                    {
                        pairPointer = &slowDecoded; // keep recording
                        break;
                    }
                    record->complete = true;
                    record->genId = vu1FindGenerated(blocks.program->hash, *record);
                    blocks.learning = false;
                }
                blocks.current = nullptr;

                // A block boundary. XGKICK first waits for the previous transfer (data dependent).
                if (kick)
                {
                    while (m_xgkick.active && m_cycle < budgetEnd)
                        advanceOneCycle();
                    if (m_cycle >= budgetEnd)
                    {
                        budgetHit = true;
                        break;
                    }
                }
                Vu1Blocks::Record *next = nullptr;
                const bool noExtraWait = blocks.stale && m_cycle == blocks.sourceCycle;
                if (noExtraWait)
                {
                    for (const Vu1Blocks::Link &link : blocks.source->links)
                        if (link.index == blocks.sourceIndex && link.pc == m_state.pc)
                        {
                            next = link.to;
                            ++blocks.linkHits;
                            break;
                        }
                }
                Vu1Blocks::Situation situation{};
                bool haveSituation = false;
                if (next == nullptr)
                {
                    situation = currentSituation();
                    haveSituation = true;
                    next = blocks.find(situation);
                    if (next != nullptr && next->complete && noExtraWait)
                        blocks.source->links.push_back({blocks.sourceIndex, m_state.pc, next});
                }
                if (next != nullptr && next->complete)
                {
                    blocks.current = next;
                    blocks.position = 0u;
                    ++next->plays;
#if PS2X_VU1_GENERATED
                    if (next->genId >= 0)
                    {
                        restartLoop = true; // the fast path at the top of the loop runs its generated code
                        break;
                    }
#endif
                    continue; // plays its first step
                }
                // Not known yet: the reference loop runs the block and records it.
                if (!haveSituation)
                    situation = currentSituation();
                materializeTiming();
                if (next == nullptr)
                    next = blocks.create(situation);
                next->steps.clear();
                next->after.clear();
                next->links.clear();
                next->complete = false;
                blocks.current = next;
                blocks.position = 0u;
                blocks.learning = true;
                pairPointer = &slowDecoded;
                break;
            }
            if (budgetHit)
                break;
            if (restartLoop)
                continue;
        }
        if (pairPointer == nullptr)
        {
            slowDecoded = getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
            pairPointer = &slowDecoded;
        }
        const DecodedInstructionPair &decoded = *pairPointer;
        const uint32_t pairPc = m_state.pc;
        uint32_t recordedStall = 0u;
        if (!playedStep)
        {
            if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
            {
                reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
                break;
            }

            const uint64_t stallBegin = m_cycle;
            uint64_t readyCycle = calculatePairReadyCycle(decoded);
            while (readyCycle > m_cycle)
            {
                if (readyCycle >= budgetEnd)
                {
                    advanceTo(budgetEnd);
                    break;
                }
                advanceTo(readyCycle);
                readyCycle = calculatePairReadyCycle(decoded);
            }
            if (m_cycle >= budgetEnd)
                break;
            recordedStall = static_cast<uint32_t>(m_cycle - stallBegin);
        }

        // Opt-in diagnostic: PS2X_VU1_EXEC_TRACE=<startSeconds>:<triggerPcHex>:<maxLines> writes the
        // state each instruction sees (vu1_exec_trace.txt) from the first time VU1 reaches the trigger
        // pc after <startSeconds>, and dumps vu1_trace_code.bin / vu1_trace_data.bin at the trigger.
        // PS2X_VU_EXEC_TRACE_VU0 traces VU0 microprograms (VCALLMS) instead of VU1.
        static const Unit s_traceUnit = std::getenv("PS2X_VU_EXEC_TRACE_VU0") != nullptr ? Unit::VU0 : Unit::VU1;
        static const bool s_execTraceEnv = std::getenv("PS2X_VU1_EXEC_TRACE") != nullptr; // else the block does nothing
        if (s_execTraceEnv && m_unit == s_traceUnit)
        {
            struct ExecTrace
            {
                bool enabled = false;
                bool running = false;
                double start = 0.0;
                uint32_t triggerPc = 0u;
                uint32_t remaining = 0u;
                std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
                std::FILE *out = nullptr;
                ExecTrace()
                {
                    const char *spec = std::getenv("PS2X_VU1_EXEC_TRACE");
                    unsigned pc = 0u, lines = 0u;
                    if (spec != nullptr && std::sscanf(spec, "%lf:%x:%u", &start, &pc, &lines) == 3 && lines > 0u)
                    {
                        enabled = true;
                        triggerPc = pc;
                        remaining = lines;
                    }
                }
            };
            static ExecTrace s_trace;
            if (s_trace.enabled && s_trace.remaining > 0u)
            {
                if (!s_trace.running && m_state.pc == s_trace.triggerPc &&
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - s_trace.t0).count() >= s_trace.start)
                {
                    s_trace.running = true;
                    s_trace.out = std::fopen("vu1_exec_trace.txt", "w");
                    if (vuData != nullptr)
                        std::ofstream("vu1_trace_data.bin", std::ios::binary)
                            .write(reinterpret_cast<const char *>(vuData), dataSize);
                    if (vuCode != nullptr)
                        std::ofstream("vu1_trace_code.bin", std::ios::binary)
                            .write(reinterpret_cast<const char *>(vuCode), codeSize);
                }
                // PS2X_VU1_EXEC_TRACE_BRIEF: only the command dispatcher (pc < 0x40), the first
                // instruction of each handler and XGKICKs, plus the command list at each MSCAL entry.
                static const bool s_brief = std::getenv("PS2X_VU1_EXEC_TRACE_BRIEF") != nullptr;
                static uint32_t s_previousPc = 0xFFFFFFFFu;
                const bool isKick = !decoded.iBit && (decoded.lower >> 25) == 0x40u &&
                                    (decoded.lower & 0x7FFu) == 0x6FCu;
                const bool briefSkip = s_brief && !(m_state.pc < 0x40u || s_previousPc == 0x38u || isKick);
                s_previousPc = m_state.pc;
                if (s_trace.running && s_trace.out != nullptr && s_brief && m_state.pc == 0x8u && vuData != nullptr)
                {
                    for (uint32_t k = 0; k < 20u; ++k)
                    {
                        const uint32_t q = ((m_state.top & 0x3FFu) + k) & 0x3FFu;
                        if (q * 16u + 16u > dataSize)
                            break;
                        uint32_t w[4];
                        std::memcpy(w, vuData + q * 16u, sizeof(w));
                        std::fprintf(s_trace.out, "  top+%u=%08x,%08x,%08x,%08x%c", k, w[0], w[1], w[2], w[3], 10);
                    }
                }
                if (s_trace.running && s_trace.out != nullptr && !briefSkip)
                {
                    std::FILE *f = s_trace.out;
                    std::fprintf(f, "c=%llu pc=%04x up=%08x lo=%08x clip=%06x mac=%04x st=%03x q=%.9g i=%.9g vi=",
                                 static_cast<unsigned long long>(m_cycle), m_state.pc, decoded.upper, decoded.lower,
                                 m_state.clip & 0xFFFFFFu, m_state.mac & 0xFFFFu, m_state.status & 0xFFFu,
                                 static_cast<double>(m_state.q), static_cast<double>(m_state.i));
                    for (int reg = 0; reg < 16; ++reg)
                        std::fprintf(f, "%x%s", static_cast<unsigned>(m_state.vi[reg] & 0xFFFF), reg == 15 ? "" : ",");
                    std::fprintf(f, " acc=%.9g,%.9g,%.9g,%.9g", static_cast<double>(m_state.acc[0]),
                                 static_cast<double>(m_state.acc[1]), static_cast<double>(m_state.acc[2]),
                                 static_cast<double>(m_state.acc[3]));
                    for (int reg = 1; reg < 32 && !s_brief; ++reg)
                        std::fprintf(f, " f%d=%.9g,%.9g,%.9g,%.9g", reg, static_cast<double>(m_state.vf[reg][0]),
                                     static_cast<double>(m_state.vf[reg][1]), static_cast<double>(m_state.vf[reg][2]),
                                     static_cast<double>(m_state.vf[reg][3]));
                    std::fputc(10, f);
                    if (--s_trace.remaining == 0u)
                    {
                        std::fclose(f);
                        s_trace.out = nullptr;
                    }
                }
            }
        }

        // Lowest written VI register 1..15 (same as testing bits 1..15 in order and stopping at the first).
        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if (const uint32_t viWriteBits = static_cast<uint32_t>(decoded.lowerUsage.viWrite) & 0xFFFEu; viWriteBits != 0u)
        {
            writtenVi = static_cast<uint8_t>(lowestSetBit(viWriteBits));
            oldVi = m_state.vi[writtenVi];
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        // Only used on the reference path (!eagerRegisters), where each is written before it is read.
        float oldUpperVf[4];
        float newUpperVf[4];
        float oldLowerVf[4];
        float newLowerVf[4];
        float oldAcc[4];
        float newAcc[4];
        if (!eagerRegisters)
        {
            if (hasUpperWrite)
                std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
            if (hasDistinctLowerWrite)
                std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
            if (decoded.upperUsage.accWrite != 0u)
                std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));
        }

        if (eagerRegisters && !decoded.iBit && g_vu1LazyFlags.count != 0u)
        {
            const uint32_t lowerOp = decoded.lower >> 25;
            if (lowerOp >= 0x10u && lowerOp <= 0x1Cu)
                g_vu1LazyFlags.applyDue(m_state, m_cycle);
        }

        if (g_vu1OpStats.enabled && m_unit == Unit::VU1)
            g_vu1OpStats.count(decoded.upper, decoded.lower, decoded.iBit);
        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = PS2X_VU_EXACT_HERE ? immediate : vuNormalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            execUpper(decoded.upper);
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (eagerRegisters)
        {
            // The new values stay in place; remember only until when the queued writes would have been pending.
            uint64_t until = g_vu1Eager.pendingUntil;
            if (hasUpperWrite && upperWrite.lanes != 0u)
                until = std::max(until, m_cycle + (decoded.upperUsage.vfLatency != 0u ? decoded.upperUsage.vfLatency
                                                                                    : decoded.upperUsage.latency));
            if (hasDistinctLowerWrite && lowerWrite.lanes != 0u)
                until = std::max(until, m_cycle + (decoded.lowerUsage.vfLatency != 0u ? decoded.lowerUsage.vfLatency
                                                                                    : decoded.lowerUsage.latency));
            if (decoded.upperUsage.accWrite != 0u)
                until = std::max(until, m_cycle + kAccForwardLatency);
            g_vu1Eager.pendingUntil = until;
        }
        else if (hasUpperWrite)
        {
            std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
        }
        if (!eagerRegisters && hasDistinctLowerWrite)
        {
            std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
        }
        if (!eagerRegisters && decoded.upperUsage.accWrite != 0u)
        {
            std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            // ACC is forwarded to the next upper instruction. Its arithmetic
            // flags still use the normal four-cycle FMAC timeline.
            queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                          kAccForwardLatency);
        }
        if (writtenVi != 0u)
        {
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            if (eagerRegisters)
            {
                // Eager VI, as for VF: see the fast path above.
                m_state.vi[writtenVi] = static_cast<int16_t>(m_state.vi[writtenVi]);
                g_vu1Eager.pendingUntil = std::max<uint64_t>(g_vu1Eager.pendingUntil, m_cycle + latency);
            }
            else
            {
                const int32_t newVi = m_state.vi[writtenVi];
                m_state.vi[writtenVi] = oldVi;
                queueViWrite(writtenVi, newVi, latency);
            }
        }

        if (!playedStep)
            markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        committedCycle = m_cycle;
        if (blocksOn)
        {
            if (playedStep)
            {
                blocks.stale = true;
                blocks.source = blocks.current;
                blocks.sourceIndex = blocks.position - 1u;
                blocks.sourceCycle = m_cycle;
            }
            else if (blocks.learning && blocks.current != nullptr)
            {
                Vu1Blocks::Situation after{};
                timingFromArrays(after);
                blocks.current->steps.push_back({pairPc, recordedStall, &m_decodedCodeCache[pairPc / 8u]});
                blocks.current->after.push_back(after);
                blocks.lastPc = pairPc;
                ++blocks.learnedPairs;
            }
        }
        if (programEnded)
            break;
    }

    if (blocksWereOn)
    {
        // A record that was being made is kept only if the program ended on it; the ready arrays are made valid.
        if (blocks.learning && blocks.current != nullptr)
        {
            if (programEnded && blocksOn && !blocks.current->steps.empty())
            {
                blocks.current->complete = true;
                blocks.current->genId = vu1FindGenerated(blocks.program->hash, *blocks.current);
            }
            else
            {
                blocks.current->steps.clear();
                blocks.current->after.clear();
            }
        }
        materializeTiming();
        blocks.current = nullptr;
        blocks.learning = false;
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    if (m_unit == Unit::VU1 && g_vu1LazyFlags.count != 0u)
        g_vu1LazyFlags.applyDue(m_state, m_cycle);
    m_state.cycles = m_cycle;
}

// ---- Replay of recorded VU1 runs (runtime/ps2_vu1_capture.h) ---------------------------------------------------
Vu1ReplayResult vu1ReplayCapture(const char *path, GS &gs, unsigned mode)
{
    Vu1ReplayResult result;
    std::FILE *file = path ? std::fopen(path, "rb") : nullptr;
    if (!file)
        return result;
    char magic[sizeof(kVu1CaptureMagic)] = {};
    if (std::fread(magic, 1, sizeof(magic), file) != sizeof(magic) || std::memcmp(magic, kVu1CaptureMagic, sizeof(magic)) != 0)
    {
        std::fclose(file);
        return result;
    }
    result.opened = true;
    vu1AotStats = {};

    std::unordered_map<uint64_t, std::vector<uint8_t>> programs;
    std::unordered_map<uint64_t, bool> programAllowsEager;
    auto interpreter = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
    std::vector<uint8_t> data;
    uint64_t previousCycles = 0u;
    const auto readExact = [&](void *out, size_t size) { return std::fread(out, 1, size, file) == size; };

    for (;;)
    {
        const int tag = std::fgetc(file);
        if (tag == 'C')
        {
            uint64_t hash = 0;
            uint32_t size = 0;
            if (!readExact(&hash, sizeof(hash)) || !readExact(&size, sizeof(size)) || size > 0x100000u)
                break;
            std::vector<uint8_t> image(size);
            if (!readExact(image.data(), size))
                break;
            programAllowsEager[hash] = vu1ProgramAllowsEager(image.data(), size);
            programs[hash] = std::move(image);
            continue;
        }
        if (tag != 'R')
            break;

        uint64_t codeHash = 0;
        uint32_t startPc = 0, top = 0, itop = 0, maxCycles = 0, dataSize = 0;
        uint8_t before[kVu1StateBytes];
        uint8_t expected[kVu1StateBytes];
        uint64_t expectedCycles = 0, expectedDataHash = 0, expectedKickHash = 0, expectedKickBytes = 0;
        uint32_t expectedKickPackets = 0;
        if (!readExact(&codeHash, sizeof(codeHash)) || !readExact(&startPc, sizeof(startPc)) || !readExact(&top, sizeof(top)) ||
            !readExact(&itop, sizeof(itop)) || !readExact(&maxCycles, sizeof(maxCycles)) ||
            !readExact(&dataSize, sizeof(dataSize)) || dataSize > 0x100000u || !readExact(before, sizeof(before)))
            break;
        data.resize(dataSize);
        if (!readExact(data.data(), dataSize) || !readExact(expected, sizeof(expected)) ||
            !readExact(&expectedCycles, sizeof(expectedCycles)) || !readExact(&expectedDataHash, sizeof(expectedDataHash)) ||
            !readExact(&expectedKickHash, sizeof(expectedKickHash)) ||
            !readExact(&expectedKickPackets, sizeof(expectedKickPackets)) ||
            !readExact(&expectedKickBytes, sizeof(expectedKickBytes)))
            break;
        const auto program = programs.find(codeHash);
        if (program == programs.end())
            break;
        // The stored image itself (a microprogram cannot write its own code memory), announced to the decode cache.
        const std::vector<uint8_t> &image = program->second;
        if (g_vu1ReplayCode != image.data())
        {
            g_vu1ReplayCode = image.data();
            ++g_vu1ReplayGeneration;
        }

        deserializeVu1State(interpreter->state(), before);
        g_vu1KickTap = Vu1KickTap{};
        g_vu1KickTap.enabled = true;
        g_vu1KickTap.suppressGs = true;
        g_vu1Eager.replayOverride = true;
        vu1AotReplay = mode == 3u;
        g_vu1Eager.replayEnabled = (mode == 1u || mode == 2u) && programAllowsEager[codeHash];
        g_vu1Blocks.replayOverride = true;
        g_vu1Blocks.replayEnabled = mode == 2u && g_vu1Eager.replayEnabled;
        if (g_vu1Eager.replayEnabled)
            ++result.eagerRuns;
        const auto executeBegin = std::chrono::steady_clock::now();
        interpreter->execute(const_cast<uint8_t *>(image.data()), static_cast<uint32_t>(image.size()), data.data(), dataSize,
                             gs, nullptr, startPc, top, itop, maxCycles);
        result.executeSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - executeBegin).count();
        const Vu1KickTap tap = g_vu1KickTap;
        g_vu1KickTap = Vu1KickTap{};
        g_vu1Eager.replayOverride = false;
        vu1AotReplay = false;
        g_vu1Blocks.replayOverride = false;
        g_vu1Eager.runActive = false;
        g_vu1Eager.pendingUntil = 0u;
        g_vu1LazyFlags.clear();

        uint8_t after[kVu1StateBytes];
        serializeVu1State(interpreter->state(), after);
        const uint64_t cycles = interpreter->state().cycles - previousCycles;
        previousCycles = interpreter->state().cycles;
        uint32_t what = 0u;
        if (std::memcmp(after, expected, sizeof(after)) != 0)
            what |= 1u;
        if (cycles != expectedCycles)
            what |= 2u;
        if (fnv1a(data.data(), dataSize) != expectedDataHash)
            what |= 4u;
        if (tap.hash != expectedKickHash || tap.packets != expectedKickPackets || tap.bytes != expectedKickBytes)
            what |= 8u;
        if (what != 0u)
        {
            if (result.mismatches == 0u)
            {
                result.firstMismatch = result.runs;
                result.firstMismatchWhat = what;
            }
            ++result.mismatches;
        }
        ++result.runs;
        result.cycles += cycles;
        result.gsBytes += tap.bytes;
    }
    result.programs = programs.size();
    if (mode == 3u)
        std::fprintf(stderr, "[vu1-aot] built=%d entered=%llu finished=%llu blocks=%llu pairs=%llu forced=%llu\n",
                     PS2X_HAS_VU1_AOT, vu1AotStats.entered, vu1AotStats.finished, vu1AotStats.blocks,
                     vu1AotStats.pairs, vu1AotStats.forced);
    g_vu1ReplayCode = nullptr;
    if (g_vu1Blocks.owner == interpreter.get())
        g_vu1Blocks.owner = nullptr; // records point into this interpreter's decode cache
    std::fclose(file);
    g_vu1BlockStats.report();
    g_vu1Blocks.report();
    g_vu1OpStats.report();
    g_vu1Blocks.describePair = nullptr; // it captures the replay's interpreter, which goes away now
    return result;
}
