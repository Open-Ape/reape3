#include "runtime/ps2_health.h"
// Based on Blackline Interactive implementation
#include "ps2_vif1_deferred.h"
#include "ps2_vif1_unpack.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include "runtime/ps2_memory.h"
#include "runtime/ps2_slow_log.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes);

    // MPG transfers at most 256 instructions (2048 bytes), so either micro memory wraps at most once.
    void uploadMicroMemory(uint8_t *code, uint32_t capacity, uint16_t imm, const uint8_t *src, uint32_t bytes)
    {
        const uint32_t start = (static_cast<uint32_t>(imm) * 8u) & (capacity - 1u);
        const uint32_t first = std::min<uint32_t>(bytes, capacity - start);
        std::memcpy(code + start, src, first);
        if (bytes > first)
            std::memcpy(code, src + first, bytes - first);
    }
}

// ---- Deferred VIF1 processing (ps2_vif1_deferred.h) -----------------------------------------------------------
namespace ps2x::vif1defer
{
    thread_local int g_pass = 0;
    bool g_pending = false;
    bool g_inFlight = false;
    VIFRegisters g_guestRegs{};
    bool g_guestPath3Masked = false;
    thread_local bool t_onWorker = false;
    thread_local bool t_batchGif = false;
    RuntimeHooks g_hooks;
    uint32_t g_kickFbrst = 0u;
    bool g_jobVpuSet = false;
    uint32_t g_jobVpuBits = 0u;
    bool g_jobVpuSettled = false;

    namespace
    {
        // Single producer. Copy before XGKICK reuses its buffer, but never join GIF
        // tags across packet boundaries (notably split IMAGE and truncated DIRECT).
        struct GifBatch
        {
            alignas(16) std::array<uint8_t, 32768> data;
            std::array<uint32_t, 64> lengths;
            uint32_t used = 0, count = 0;
        };
        // Only workerMain processes a batch. Avoid adding 32 KiB of TLS to every
        // host thread, including threads that never touch the emulated hardware.
        GifBatch &workerPackets()
        {
            static GifBatch batch;
            return batch;
        }

        struct ParserState
        {
            VIFRegisters regs{};
            uint32_t directQw = 0u;
            bool directHl = false;
            uint32_t path2ImageQwc = 0u;
            bool path2DirectHl = false;
            bool path3Masked = false;
        };
        struct Job
        {
            std::vector<uint8_t> data;
            ParserState before;      // parser state at the kick, before the registers-only pass
            VIFRegisters guestRegs{}; // what the registers-only pass ended with
            bool guestPath3Masked = false;
            std::vector<std::pair<uint32_t, uint32_t>> writes; // guest VIF1 register writes since the kick
            PS2Memory *memory = nullptr;                        // the memory the job belongs to
            StatusOwner owner{};
            std::chrono::steady_clock::time_point queuedAt{};
        };
        Job g_job;
        bool g_flushing = false;

        // The worker thread: runs one job at a time (the full pass), the EE waits for it at the next fence.
        struct Worker
        {
            std::mutex mutex;
            std::condition_variable wake, done;
            bool hasJob = false, finished = false;
            PS2Memory *memory = nullptr;
            std::thread thread;
            bool stopping = false;
            std::exception_ptr failure;

            void stop()
            {
                if (!thread.joinable())
                    return;
                {
                    std::lock_guard lock(mutex);
                    stopping = true;
                }
                wake.notify_one();
                thread.join();
                memory = nullptr;
                failure = {};
                stopping = false;
            }

            ~Worker() { stop(); }
        };
        Worker g_worker;

        bool threadEnabled()
        {
            static const bool on = [] {
                const char *value = std::getenv("PS2X_VIF1_THREAD");
                const char *capture = std::getenv("PS2X_VU1_CAPTURE");
                return value != nullptr && value[0] == '1' && (capture == nullptr || capture[0] == 0);
            }();
            return on;
        }
        uint64_t g_deferred = 0u, g_flushed = 0u, g_mismatches = 0u, g_replayedWrites = 0u;
        double g_pendingSeconds = 0.0;
        std::unordered_map<int, uint64_t> g_flushReasons; // physical address >> 12 of the access that waited (0 = kick)

        ParserState capture(const PS2Memory &memory)
        {
            ParserState s;
            s.regs = memory.vif1_regs;
            s.directQw = memory.m_vif1DirectRemainingQw;
            s.directHl = memory.m_vif1DirectRemainingHl;
            s.path2ImageQwc = memory.m_vif1PendingPath2ImageQwc;
            s.path2DirectHl = memory.m_vif1PendingPath2DirectHl;
            s.path3Masked = memory.m_path3Masked;
            return s;
        }
        void restore(PS2Memory &memory, const ParserState &s)
        {
            memory.vif1_regs = s.regs;
            memory.m_vif1DirectRemainingQw = s.directQw;
            memory.m_vif1DirectRemainingHl = s.directHl;
            memory.m_vif1PendingPath2ImageQwc = s.path2ImageQwc;
            memory.m_vif1PendingPath2DirectHl = s.path2DirectHl;
            memory.m_path3Masked = s.path3Masked;
        }
    }

    void flushGifPackets(GifArbiter &arbiter)
    {
        auto &batch = workerPackets();
        uint32_t offset = 0;
        const uint32_t count = batch.count;
        batch.used = batch.count = 0;
        const bool active = std::exchange(t_batchGif, false);
        for (uint32_t i = 0; i < count; ++i)
        {
            arbiter.dispatchOrdered(batch.data.data() + offset, batch.lengths[i]);
            offset += batch.lengths[i];
        }
        t_batchGif = active;
    }

    void appendGifPacket(GifArbiter &arbiter, const uint8_t *data, uint32_t size)
    {
        auto &batch = workerPackets();
        if (batch.count == batch.lengths.size() || size > batch.data.size() - batch.used)
            flushGifPackets(arbiter);
        if (size > batch.data.size())
        {
            arbiter.dispatchOrdered(data, size);
            return;
        }
        std::memcpy(batch.data.data() + batch.used, data, size);
        batch.lengths[batch.count++] = size;
        batch.used += size;
    }

    namespace
    {
        void restoreAndRun(PS2Memory &memory)
        {
            restore(memory, g_job.before);
            g_pass = 2;
            static const bool coalesce = [] {
                const char *flag = std::getenv("PS2X_GIF_COALESCE");
                return flag && std::strcmp(flag, "1") == 0;
            }();
            t_batchGif = coalesce && t_onWorker && memory.m_gifArbiter;
            memory.processVIF1Data(g_job.data.data(), static_cast<uint32_t>(g_job.data.size()));
            if (t_batchGif)
            {
                flushGifPackets(*memory.m_gifArbiter);
                t_batchGif = false;
            }
            g_pass = 0;
            if (memory.m_gifArbiter)
                memory.m_gifArbiter->drain();
        }

        void workerMain()
        {
            t_onWorker = true;
            ps2x::slowlog::enterThread(ps2x::slowlog::Thread::Vif1);
            for (;;)
            {
                PS2Memory *memory = nullptr;
                {
                    std::unique_lock<std::mutex> lock(g_worker.mutex);
                    g_worker.wake.wait(lock, [] { return g_worker.hasJob || g_worker.stopping; });
                    if (!g_worker.hasJob)
                        return;
                    g_worker.hasJob = false;
                    memory = g_worker.memory;
                }
                std::exception_ptr failure;
                try
                {
                    const ps2x::slowlog::ScopedWork work(ps2x::slowlog::Thread::Vif1);
                    restoreAndRun(*memory);
                }
                catch (...)
                {
                    failure = std::current_exception();
                    g_pass = 0;
                    t_batchGif = false;
                    auto &batch = workerPackets();
                    batch.count = batch.used = 0;
                }
                {
                    std::lock_guard<std::mutex> lock(g_worker.mutex);
                    g_worker.failure = failure;
                    g_worker.finished = true;
                }
                g_worker.done.notify_one();
            }
        }
    }

    bool enabled()
    {
        static const bool on = [] {
            const char *value = std::getenv("PS2X_VIF1_DEFER");
            return value != nullptr && value[0] == '1';
        }();
        return on;
    }

    std::vector<uint8_t> takeRetiredChainBuffer()
    {
        // flush clears pending before joining the worker. Never touch its input until
        // retirement, or reuse a nonempty buffer left by an interrupted register pass.
        if (g_pending || g_flushing || !g_job.data.empty() || g_job.data.capacity() > PS2_RAM_SIZE)
            return {};
        return std::exchange(g_job.data, {});
    }

    bool tryDefer(PS2Memory &memory, std::vector<uint8_t> &data)
    {
        if (!enabled() || g_flushing || data.empty())
            return false;
        flush(memory); // one job at a time, in order
        if (!memory.m_vif1Held.empty() || (memory.vif1_regs.stat & PS2Memory::kVifVis))
            return false; // join a split payload or queue behind the stalled stream on the EE
        g_job.data.swap(data);
        g_job.before = capture(memory);
        g_pass = 1;
        try
        {
            memory.processVIF1Data(g_job.data.data(), static_cast<uint32_t>(g_job.data.size()));
        }
        catch (...)
        {
            g_pass = 0;
            restore(memory, g_job.before);
            throw;
        }
        g_pass = 0;
        g_job.guestRegs = memory.vif1_regs;
        g_job.guestPath3Masked = memory.m_path3Masked;
        g_job.writes.clear();
        g_job.memory = &memory;
        g_job.queuedAt = std::chrono::steady_clock::now();
        g_jobVpuSet = false;
        g_pending = true;
        ++g_deferred;
        g_job.owner = {};
        const bool bound = g_hooks.memory == &memory && g_hooks.captureFbrst;
        g_kickFbrst = bound ? g_hooks.captureFbrst(g_hooks.user, g_job.owner) : 0u;
        g_jobVpuSettled = bound && g_hooks.vpuStatSettled && g_hooks.vpuStatSettled(g_hooks.user, g_kickFbrst);
        if (threadEnabled() && bound)
        {
            // The guest view takes over before the worker touches the parser state.
            g_guestRegs = memory.vif1_regs;
            g_guestPath3Masked = memory.m_path3Masked;
            {
                std::lock_guard<std::mutex> lock(g_worker.mutex);
                if (!g_worker.thread.joinable())
                    g_worker.thread = std::thread(workerMain);
                g_inFlight = true;
                g_worker.memory = &memory;
                g_worker.finished = false;
                g_worker.hasJob = true;
            }
            g_worker.wake.notify_one();
        }
        return true;
    }

    bool pendingFor(const PS2Memory &memory, int threadId, uint64_t sequence)
    {
        return g_pending && g_job.memory == &memory &&
               g_job.owner.threadId == threadId && g_job.owner.invocation == sequence;
    }

    void recordVif1Write(PS2Memory &memory, uint32_t address, uint32_t value)
    {
        if (!g_pending || g_flushing)
            return;
        // Releasing the unread suffix must follow the effects of the prefix.
        // Never replay a resume or reset against a later worker snapshot.
        if (address == 0x10003C10u &&
            ((value & 1u) || ((value & 8u) && (guestVif1(memory).stat & PS2Memory::kVifVis))))
        {
            flush(memory, 0x10003);
            return;
        }
        g_job.writes.emplace_back(address, value);
    }

    void forget(PS2Memory &memory)
    {
        // Runtime teardown may follow a guest exception before the last fence.
        // Join while the memory, GIF arbiter and GS callbacks are all still alive.
        if (g_worker.memory == &memory)
            g_worker.stop();
        if (g_job.memory == &memory)
        {
            g_inFlight = false;
            g_pending = false;
            g_jobVpuSettled = false;
            g_job.data.clear();
            g_job.memory = nullptr;
        }
    }

    void flush(PS2Memory &caller, int reason)
    {
        if (!g_pending || g_flushing)
            return;
        (void)caller;
        PS2Memory &memory = *g_job.memory; // the job runs against the memory it was queued on
        struct Retire
        {
            ~Retire()
            {
                g_pass = 0;
                g_job.data.clear();
                g_job.memory = nullptr;
                g_jobVpuSettled = false;
                g_flushing = false;
            }
        } retire;
        g_flushing = true;
        g_pending = false;
        g_pendingSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - g_job.queuedAt).count();
        ParserState shown;
        if (g_inFlight)
        {
            {
                const ps2x::slowlog::ScopedWait wait(ps2x::slowlog::Wait::Vif1);
                std::unique_lock<std::mutex> lock(g_worker.mutex);
                g_worker.done.wait(lock, [] { return g_worker.finished; });
            }
            g_inFlight = false;
            if (auto failure = std::exchange(g_worker.failure, {}))
                std::rethrow_exception(failure);
            shown.regs = g_guestRegs;
            shown.path3Masked = g_guestPath3Masked;
        }
        else
        {
            shown = capture(memory);
            restoreAndRun(memory);
        }
        if (g_jobVpuSettled)
        {
            // Nothing to retire: the issuing context already holds the result.
            if (g_jobVpuSet && g_jobVpuBits != 0u)
                throw std::logic_error("VIF1 job stopped on D or T after its status was settled");
        }
        else if (g_jobVpuSet && g_hooks.memory == &memory && g_hooks.applyVpuStat)
            g_hooks.applyVpuStat(g_hooks.user, g_job.owner, g_jobVpuBits);
        ++g_flushReasons[reason];
        ++g_flushed;
        // The full pass must end where the registers-only pass ended ...
        const bool regsSame = std::memcmp(&memory.vif1_regs, &g_job.guestRegs, sizeof(VIFRegisters)) == 0;
        const bool path3Same = memory.m_path3Masked == g_job.guestPath3Masked;
        // ... and with the guest's writes replayed in order, where the guest view is now.
        for (const auto &write : g_job.writes)
            memory.applyVif1RegisterWrite(write.first, write.second);
        g_replayedWrites += g_job.writes.size();
        const bool shownSame = std::memcmp(&memory.vif1_regs, &shown.regs, sizeof(VIFRegisters)) == 0 &&
                               memory.m_path3Masked == shown.path3Masked;
        if (!regsSame || !path3Same || !shownSame)
        {
            ++g_mismatches;
            ps2x::health::hit("vif1.mismatch");
            if (g_mismatches <= 20u)
            {
                std::fprintf(stderr, "[vif1-defer] MISMATCH #%llu (job %llu): stat 0x%x/0x%x mark 0x%x/0x%x top 0x%x/0x%x tops 0x%x/0x%x row0 0x%x/0x%x path3 %d/%d shown-changed=%d\n",
                             static_cast<unsigned long long>(g_mismatches), static_cast<unsigned long long>(g_flushed),
                             memory.vif1_regs.stat, g_job.guestRegs.stat, memory.vif1_regs.mark, g_job.guestRegs.mark,
                             memory.vif1_regs.top, g_job.guestRegs.top, memory.vif1_regs.tops, g_job.guestRegs.tops,
                             memory.vif1_regs.row[0], g_job.guestRegs.row[0], memory.m_path3Masked ? 1 : 0,
                             g_job.guestPath3Masked ? 1 : 0, shownSame ? 0 : 1);
                if (!shownSame)
                    std::fprintf(stderr, "[vif1-defer]   after %zu replayed writes: stat 0x%x / shown 0x%x, mark 0x%x / 0x%x\n",
                                 g_job.writes.size(), memory.vif1_regs.stat, shown.regs.stat, memory.vif1_regs.mark,
                                 shown.regs.mark);
            }
        }
        if ((g_flushed & 0x3FFu) == 0u)
        {
            std::fprintf(stderr, "[vif1-defer] deferred=%llu flushed=%llu mismatches=%llu replayed-writes=%llu mean-pending=%.0fus waits:",
                         static_cast<unsigned long long>(g_deferred), static_cast<unsigned long long>(g_flushed),
                         static_cast<unsigned long long>(g_mismatches), static_cast<unsigned long long>(g_replayedWrites),
                         1e6 * g_pendingSeconds / 1024.0);
            for (const auto &r : g_flushReasons)
                std::fprintf(stderr, " %05x=%llu", r.first, static_cast<unsigned long long>(r.second));
            std::fputs("\n", stderr);
            g_flushReasons.clear();
            g_pendingSeconds = 0.0;
        }
    }
}

namespace
{
    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg >= kGifFmtImage) // IMAGE, and FLG=3 which behaves like IMAGE
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (mpgBytes > sizeBytes - pos)
                break;
            if (m_vu0Code)
            {
                uploadMicroMemory(m_vu0Code, PS2_VU0_CODE_SIZE, imm, data + pos, mpgBytes);
                markVU0CodeModified();
            }
            pos += mpgBytes;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            // CL=0 with a non-zero WL reads no stream data (see the VIF1 UNPACK below).
            if (wl == 0u)
            {
                wl = 1u;
                if (cl == 0u)
                    cl = 1u; // CYCLE never written: keep the 1:1 default
            }
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    // Hardware lane rules (same as VIF1): V1 broadcasts, V2 is x,y,x,y,
                    // V3 takes W from the next stream word.
                    if (components == 1)
                    {
                        lanes[1] = lanes[2] = lanes[3] = lanes[0];
                    }
                    else if (components == 2)
                    {
                        lanes[2] = lanes[0];
                        lanes[3] = lanes[1];
                    }
                    else if (components == 3 && srcVec + 16u <= data + sizeBytes)
                    {
                        std::memcpy(&lanes[3], srcVec + 12u, sizeof(uint32_t));
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            ps2x::health::hit("vif0.unknown_opcode", opcode);
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    const bool effectsOnly = ps2x::vif1defer::g_pass == 2;
    std::vector<uint8_t> joined;
    if (vif1_regs.stat & kVifVis)
    {
        if (!effectsOnly)
            m_vif1Held.insert(m_vif1Held.end(), data, data + sizeBytes);
        return;
    }
    if (!effectsOnly && !m_vif1Held.empty())
    {
        // An incomplete payload, with no interrupt yet. tryDefer sends this
        // case through the normal parser so both passes see identical bytes.
        joined.swap(m_vif1Held);
        joined.insert(joined.end(), data, data + sizeBytes);
        data = joined.data();
        sizeBytes = static_cast<uint32_t>(joined.size());
    }

    uint32_t pos = 0;

    // Opt-in diagnostic: PS2X_VIF1_TRACE=<first>:<last> logs the VIFcodes of those calls.
    static uint32_t s_callCounter = 0u;
    static const std::pair<uint32_t, uint32_t> s_traceRange = []() {
        unsigned first = 1u, last = 0u;
        if (const char *spec = std::getenv("PS2X_VIF1_TRACE"))
            std::sscanf(spec, "%u:%u", &first, &last);
        return std::pair<uint32_t, uint32_t>(first, last);
    }();
    const uint32_t callIndex = s_callCounter++;
    const bool traceThisCall = callIndex >= s_traceRange.first && callIndex <= s_traceRange.second;
    uint32_t tracedCommands = 0u;
    if (traceThisCall)
        std::cerr << "[VIF1:call] call=" << callIndex << " bytes=" << sizeBytes << " pendingImageQw="
                  << m_vif1PendingPath2ImageQwc << " stat=0x" << std::hex << vif1_regs.stat << std::dec << std::endl;

    // PATH2 data only ever arrives as the payload of DIRECT/DIRECTHL. When the previous payload
    // ended in a GIF IMAGE tag that still expects pixels, those pixels are the start of the NEXT
    // payload - never the raw VIF stream, which first carries the next VIFcodes (the old code
    // uploaded "NOP, DIRECT n" as the first 8 bytes of every texture and CLUT).
    const auto submitPath2 = [this](const uint8_t *payload, uint32_t qw, bool directHl)
    {
        if (ps2x::vif1defer::g_pass == 1)
            return; // registers-only pass: the deferred pass sends it (its image-split state is restored then)
        uint32_t doneQw = 0u;
        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, qw);
            std::vector<uint8_t> imagePacket(16u + static_cast<size_t>(chunkQw) * 16u, 0u);
            const uint64_t imageTag =
                static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                (static_cast<uint64_t>(kGifFmtImage) << 58);
            std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
            std::memcpy(imagePacket.data() + 16u, payload, static_cast<size_t>(chunkQw) * 16u);
            submitGifPacket(GifPathId::Path2, imagePacket.data(), static_cast<uint32_t>(imagePacket.size()), true,
                            m_vif1PendingPath2DirectHl);
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            doneQw = chunkQw;
        }
        if (doneQw < qw)
        {
            const uint8_t *rest = payload + static_cast<size_t>(doneQw) * 16u;
            const uint32_t restBytes = (qw - doneQw) * 16u;
            submitGifPacket(GifPathId::Path2, rest, restBytes, true, directHl);
            const uint32_t pendingImageQw = pendingGifImageQwc(rest, restBytes);
            if (pendingImageQw != 0u)
            {
                m_vif1PendingPath2ImageQwc = pendingImageQw;
                m_vif1PendingPath2DirectHl = directHl;
            }
        }
    };

    // Take the interrupt at command completion, including any payload. MARK-I
    // latches INT without VIS. A plain MARK only updates MARK and MRK.
    bool interrupt = m_vif1DirectRemainingQw && (vif1_regs.code >> 31) && !(vif1_regs.err & 1u);
    for (;;)
    {
        if (interrupt && !m_vif1DirectRemainingQw)
        {
            vif1_regs.stat |= kVifInt;
            if (!effectsOnly)
                m_ioRegisters[0x1000F000u] |= 1u << 5;
            if (((vif1_regs.code >> 24) & 0x7f) != VIF_MARK)
            {
                vif1_regs.stat |= kVifVis;
                if (!effectsOnly && pos < sizeBytes)
                    m_vif1Held.assign(data + pos, data + sizeBytes);
                return;
            }
            interrupt = false;
        }
        if (sizeBytes - pos < 4)
            break;
        if (m_vif1DirectRemainingQw != 0u)
        {
            // Continuation of a DIRECT/DIRECTHL payload that was split across DMA chunks.
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>(m_vif1DirectRemainingQw, availableQw);
            submitPath2(data + pos, chunkQw, m_vif1DirectRemainingHl);
            pos += chunkQw * 16u;
            m_vif1DirectRemainingQw -= chunkQw;
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        interrupt = (cmd >> 31) && !(vif1_regs.err & 1u);

        if (traceThisCall && tracedCommands < 4000u && (cmd & 0x7F000000u) != 0u &&
            (pos + 3000u > sizeBytes || pos < 600u || (cmd & 0x80000000u) != 0u || ((cmd >> 24) & 0x7Fu) == 0x07u ||
             (((cmd >> 24) & 0x7Fu) != 0x50u && ((cmd >> 24) & 0x7Fu) != 0x51u && ((cmd >> 24) & 0x7Fu) != 0x11u)))
        {
            ++tracedCommands;
            std::cerr << "[VIF1:cmd] call=" << callIndex << " pos=" << (pos - 4u) << " cmd=0x" << std::hex << cmd
                      << std::dec << std::endl;
        }

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        const auto shortPayload = [&](uint32_t bytes) {
            if (bytes <= sizeBytes - pos)
                return false;
            if (!effectsOnly)
                m_vif1Held.assign(data + pos - 4u, data + sizeBytes);
            return true;
        };

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked && ps2x::vif1defer::g_pass != 1)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscalCallback && ps2x::vif1defer::g_pass != 1)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback && ps2x::vif1defer::g_pass != 1)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (shortPayload(4))
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (shortPayload(16))
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (shortPayload(16))
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (shortPayload(mpgBytes))
                break;
            if (m_vu1Code && ps2x::vif1defer::g_pass != 1)
            {
                uploadMicroMemory(m_vu1Code, PS2_VU1_CODE_SIZE, imm, data + pos, mpgBytes);
                markVU1CodeModified();
            }
            pos += mpgBytes;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const uint32_t nowQw = std::min<uint32_t>(qwCount, availableQw);
            const bool directHl = (opcode == VIF_DIRECTHL);

            if (nowQw > 0)
            {
                submitPath2(data + pos, nowQw, directHl);
            }

            pos += nowQw * 16;
            if (nowQw < qwCount)
            {
                // The rest of this payload arrives with the next DMA chunk.
                if (traceThisCall)
                {
                    std::cerr << "[VIF1:direct-split] cmd=0x" << std::hex << cmd << std::dec
                              << " qw=" << qwCount << " available=" << availableQw
                              << " chunkBytes=" << sizeBytes << " pos=" << pos << '\n';
                }
                m_vif1DirectRemainingQw = qwCount - nowQw;
                m_vif1DirectRemainingHl = directHl;
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            // CL=0 is a real mode: with CL < WL ("fill write") only CL vectors per WL are read from
            // the stream, so CL=0 reads NOTHING and every write comes from ROW/COL through the mask.
            // Forcing CL to 1 consumed 16 stream bytes that were the following VIFcodes and
            // desynchronised the rest of the chain (AE3 uses STCYCL 0x600 + masked UNPACK).
            // Only an explicit fill mode qualifies; a CYCLE register that was never written
            // (CL=0, WL=0) keeps the 1:1 default the runtime has always used.
            if (wl == 0u)
            {
                wl = 1u;
                if (cl == 0u)
                    cl = 1u;
            }

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;
            if (shortPayload(totalBytes))
                break;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            if (m_vu1Data && totalBytes <= sizeBytes - pos)
            {
                const uint8_t *srcBase = data + pos;
                static const bool s_watchLast = std::getenv("PS2X_VU1_KICK_DEBUG") != nullptr;
                static uint32_t s_watchLogs = 0u;
                static const uint32_t s_watchVec = []() {
                    const char *value = std::getenv("PS2X_VIF1_UNPACK_WATCH");
                    return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 16)) : 0xFFFFFFFFu;
                }();
                static uint32_t s_watchVecLogs = 0u;
                const bool watched = s_watchLast || s_watchVec != 0xFFFFFFFFu;
                const auto mode = vif1_regs.mode & 3u;
                // Only difference mode feeds UNPACK results back into ROW. On
                // the registers-only pass every other format leaves no result.
                if (!watched && mode != 2u && ps2x::vif1defer::g_pass == 1)
                {
                    pos += totalBytes;
                    continue;
                }
                if (!watched && (mode == 0u || mode == 3u) && vuAddr + writeVectorCount <= 1024u)
                {
                    auto *dst = m_vu1Data + vuAddr * 16u;
                    const auto mask = maskEnable ? vif1_regs.mask : 0u;
                    const auto source = reinterpret_cast<uintptr_t>(srcBase);
                    const auto target = reinterpret_cast<uintptr_t>(dst);
                    const bool separate = source + totalBytes <= target || target + writeVectorCount * 16u <= source;
                    if ((cl == 0 && ps2x::vif1defer::unpackFill(dst, writeVectorCount, mask, vif1_regs.row, vif1_regs.col)) ||
                        (cl == 1 && wl == 1 && separate &&
                         ps2x::vif1defer::unpackLinear(dst, srcBase, writeVectorCount, opcode & 15u,
                                                      zeroExtend, mask & 255u, vif1_regs.row, vif1_regs.col[0])))
                    {
                        pos += totalBytes;
                        continue;
                    }
                }

                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    // Opt-in diagnostic (PS2X_VU1_KICK_DEBUG): who writes the last VU1 qword?
                    if (destVec >= s_watchVec && destVec < s_watchVec + 3u && s_watchVecLogs < 40u)
                    {
                        ++s_watchVecLogs;
                        std::cerr << "[VIF1:unpack-watch] dest=0x" << std::hex << destVec << " cmd=0x" << cmd
                                  << " vuAddr=0x" << vuAddr << " tops=0x" << vif1_regs.tops
                                  << " mode=0x" << vif1_regs.mode << " mask=0x" << vif1_regs.mask << std::dec
                                  << " num=" << writeVectorCount << " cl=" << cl << " wl=" << wl
                                  << " writeIndex=" << writeIndex << " call=" << callIndex << std::endl;
                    }
                    if (s_watchLast && destVec == 0x3FFu && s_watchLogs < 24u)
                    {
                        ++s_watchLogs;
                        std::cerr << "[VIF1:unpack-last] cmd=0x" << std::hex << cmd << " vuAddr=0x" << vuAddr
                                  << " tops=0x" << vif1_regs.tops << " base=0x" << vif1_regs.base
                                  << " ofst=0x" << vif1_regs.ofst << std::dec << " num=" << writeVectorCount
                                  << " cl=" << cl << " wl=" << wl << " writeIndex=" << writeIndex << std::endl;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5 (RGBA 5:5:5:1) expands to 8-bit channels on hardware:
                        // R,G,B are shifted left by 3 and A lands in bit 7.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = (packed & 0x001Fu) << 3;
                        decompressed[1] = (packed & 0x03E0u) >> 2;
                        decompressed[2] = (packed & 0x7C00u) >> 7;
                        decompressed[3] = (packed & 0x8000u) >> 8;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // V2 and V3 still write all four lanes on hardware. V2 repeats its pair (x,y,x,y);
                    // V3 takes W from the next element of the stream (the following vector's X, or
                    // padding). Keeping the stale VU word in those lanes left junk in vertex tables.
                    if (handledFormat && vl != 3u && (components == 2 || components == 3))
                    {
                        if (components == 2)
                        {
                            decompressed[2] = decompressed[0];
                            decompressed[3] = decompressed[1];
                        }
                        else
                        {
                            const uint32_t compBytes = static_cast<uint32_t>(bitsPerComponent / 8);
                            const uint8_t *wSrc = srcVec + 3u * compBytes;
                            if (data + sizeBytes - wSrc >= compBytes)
                            {
                                if (vl == 0u)
                                {
                                    std::memcpy(&decompressed[3], wSrc, sizeof(uint32_t));
                                }
                                else if (vl == 1u)
                                {
                                    uint16_t raw = 0;
                                    std::memcpy(&raw, wSrc, sizeof(raw));
                                    decompressed[3] = extend16(raw);
                                }
                                else
                                {
                                    decompressed[3] = extend8(wSrc[0]);
                                }
                            }
                        }
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        if (!effectsOnly)
                            ps2x::health::hit("vif1.raw_unpack", opcode);
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        if (ps2x::vif1defer::g_pass != 1)
                            std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    if (ps2x::vif1defer::g_pass != 1)
                        std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            if (!effectsOnly)
                ps2x::health::hit("vif1.unknown_opcode", opcode);
            continue;
        }
    }
}
