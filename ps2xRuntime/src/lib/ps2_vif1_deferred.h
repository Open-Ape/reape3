#pragma once

// Deferred VIF1 processing (opt-in: PS2X_VIF1_DEFER=1). Step 1 of running VIF1 / VU1 on a worker thread.
//
// What the guest can see stays exactly as in the synchronous model: when a channel 1 chain is kicked, the chain is
// copied (as before), and the VIF1 parser runs once in a "registers only" pass that produces every guest-visible
// register value (VIF1 registers, the PATH3 mask, the INTC latch) without touching VU memory, running VU1 programs
// or sending anything to the GS. Both passes stop after an unmasked interrupt command other than MARK.
// When input remains, the EE holds it and D1 completion until STC. The full pass (unpacks, MPG uploads,
// VU1 runs, GIF packets) is queued and runs at the first "fence": any EE access to state that pass produces or
// depends on (VIF1 / GIF registers and FIFOs, channel 1 / 2 registers, VU1 memory, GS privileged registers), the
// next channel 1 or 2 kick, or the next vblank, whichever comes first. The full pass starts from the saved
// parser state, optionally on a worker. The EE checks the final registers and retires effects before publishing
// a new tick. The host consumes the surface latched at that boundary.

#include "runtime/ps2_memory.h"

#include <cstdint>
#include <vector>

class PS2Runtime;

namespace ps2x::vif1defer
{
    // 0: normal; 1: registers only (no VU memory writes, no MPG, no VU1 runs, no GS output, no PATH3 release);
    // 2: effects of a deferred job (everything except the INTC latch, which the registers-only pass already did).
    extern thread_local int g_pass;
    // True while a deferred job is queued (cheap check for the fence hooks).
    extern bool g_pending;

    // Worker thread (PS2X_VIF1_THREAD=1 together with PS2X_VIF1_DEFER=1). While a job runs there, the worker owns
    // vif1_regs and the rest of the parser state; the EE reads and writes VIF1 registers through g_guestRegs /
    // g_guestPath3Masked instead (the values a completed transfer leaves, plus its own later writes).
    extern bool g_inFlight;
    extern VIFRegisters g_guestRegs;
    extern bool g_guestPath3Masked;
    extern thread_local bool t_onWorker;
    // Active only in the effects pass on the VIF1 worker. Flush before releasing
    // masked PATH3, before a normal arbiter submission, and before publishing completion.
    extern thread_local bool t_batchGif;
    void appendGifPacket(GifArbiter &arbiter, const uint8_t *data, uint32_t size);
    void flushGifPackets(GifArbiter &arbiter);
    inline VIFRegisters &guestVif1(PS2Memory &memory) { return g_inFlight ? g_guestRegs : memory.vif1_regs; }
    inline bool guestPath3Masked(const PS2Memory &memory) { return g_inFlight ? g_guestPath3Masked : memory.m_path3Masked; }

    // Only the EE resolves this identity. Zero denotes the runtime context
    // (no thread), or the thread's base context (no invocation).
    struct StatusOwner
    {
        int threadId = 0;
        uint64_t invocation = 0;
    };
    struct RuntimeHooks
    {
        PS2Memory *memory = nullptr;
        PS2Runtime *user = nullptr;
        uint32_t (*captureFbrst)(PS2Runtime *user, StatusOwner &owner) = nullptr;
        void (*applyVpuStat)(PS2Runtime *user, StatusOwner owner, uint32_t dtBits) = nullptr;
        // Whether a job kicked now with this FBRST cannot change VPU_STAT (see g_jobVpuSettled).
        bool (*vpuStatSettled)(PS2Runtime *user, uint32_t fbrst) = nullptr;
    };
    extern RuntimeHooks g_hooks;
    extern uint32_t g_kickFbrst;
    extern bool g_jobVpuSet;
    extern uint32_t g_jobVpuBits;
    // True while the queued job cannot change VPU_STAT: at the kick the D and T stops of VU1 were disabled, VU1
    // held no stop from an earlier run, and the D/T status bits of the issuing context were clear. Its retirement
    // then leaves every context as it is, so the fences that only order that write (VPU_STAT reads, inherited
    // context copies, owner release) let the job run on. The worker's result is checked against this at the flush.
    extern bool g_jobVpuSettled;

    bool enabled();
    // The EE can build the next chain in the empty allocation left by a retired job.
    [[nodiscard]] std::vector<uint8_t> takeRetiredChainBuffer();
    // Queues `data` (a channel 1 chain already copied at the kick) if deferral applies; false = process as before.
    bool tryDefer(PS2Memory &memory, std::vector<uint8_t> &data);
    [[nodiscard]] bool pendingFor(const PS2Memory &memory, int threadId, uint64_t sequence);
    // Runs the queued job, if any (no-op while a flush is in progress). `reason` is for the statistics.
    inline constexpr int kVblankFence = 0x12000;
    void flush(PS2Memory &memory, int reason = 0);
    // The fence of a VPU_STAT read or copy: waits only when the queued job can still change that register.
    inline void flushForVpuStat(PS2Memory &memory)
    {
        if (g_pending && !g_jobVpuSettled)
            flush(memory);
    }
    // A guest write to a VIF1 register while a job is queued: recorded, and replayed after the job (the guest view
    // takes the write at once, as before). Returns after flushing instead when the write must not be reordered.
    void recordVif1Write(PS2Memory &memory, uint32_t address, uint32_t value);
    // `memory` is being destroyed: drop a job that belongs to it (after the worker, if it is running, is done).
    void forget(PS2Memory &memory);

    // What an EE access to `phys` needs while a job is queued: 0 nothing, 1 wait (flush first).
    //  - VIF1 / GIF / channel 1 / channel 2 register READS are answered from the guest view (the registers-only
    //    pass already produced the values a completed transfer leaves), so they do not wait;
    //  - 32-bit VIF1 register writes are recorded (recordVif1Write) instead of waiting;
    //  - channel 1 / 2 register writes do not affect a queued job (its data was copied at the kick; the next kick
    //    flushes first);
    //  - everything the queued job produces or consumes waits: VU1 memory, the VIF1 and GIF FIFOs, GS privileged
    //    registers, GIF register writes, VIF1 register writes of other widths.
    inline int fenceClass(uint32_t phys, bool write, bool write32)
    {
        if (phys >= 0x11008000u && phys < 0x11010000u) return 1;      // VU1 code / data
        if (phys >= 0x12000000u && phys < 0x12002000u) return 1;      // GS privileged registers
        if (phys >= 0x10005000u && phys < 0x10005010u) return 1;      // VIF1 FIFO
        if (phys >= 0x10006000u && phys < 0x10006010u) return 1;      // GIF FIFO
        if (phys >= 0x10003000u && phys < 0x10003100u) return write ? 1 : 0; // GIF registers
        if (phys >= 0x10003C00u && phys < 0x10004000u) return (write && !write32) ? 1 : 0; // VIF1 registers
        return 0;
    }
    inline void access(PS2Memory &memory, uint32_t address, bool write = false, bool write32 = false)
    {
        if (g_pending && fenceClass(address & 0x1FFFFFFFu, write, write32) != 0)
            flush(memory, static_cast<int>((address & 0x1FFFFFFFu) >> 12) & 0xFFFF);
    }
}
