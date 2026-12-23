#include "runtime/ps2_health.h"
#include "ps2_vif1_deferred.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include "runtime/ps2_ipu.h"
#include "ipu/ipu.h"
#include "runtime/ps2_reference.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>

// ---- Image Processing Unit ---------------------------------------------------------------------------------
// One chip for the process, as the console has one. The model is src/lib/ipu/ipu.h; it also holds the registers of the
// two DMA channels that serve it. Only the EE executor thread gets here.
//   PS2X_IPU_TRACE=1      prints every command and control write
//   PS2X_IPU_TIMES=<file> writes a line for every picture: time in the decoder library and in the chip
namespace
{
    // Measures a movie from outside: a burst of register writes is one picture, up to the copies from the scratchpad
    // that end it. What else the EE thread does in between counts too. Off unless PS2X_IPU_TIMES is set.
    struct IpuTimes
    {
        using Clock = std::chrono::steady_clock;
        std::FILE *file = nullptr;
        Clock::time_point first{}, last{};
        Clock::duration chip{};
        unsigned reads = 0u, writes = 0u;
        IpuTimes()
        {
            const char *path = std::getenv("PS2X_IPU_TIMES");
            if (path != nullptr && path[0] != 0 && (file = std::fopen(path, "w")) != nullptr)
                std::fprintf(file, "start_ms,picture_us,chip_us,reads,writes\n");
        }
        ~IpuTimes()
        {
            if (file == nullptr)
                return;
            finish();
            std::fclose(file);
        }
        void finish()
        {
            const auto us = [](Clock::duration time) { return std::chrono::duration<double, std::micro>(time).count(); };
            if (reads + writes > 1000u)
                std::fprintf(file, "%.1f,%.1f,%.1f,%u,%u\n", us(first.time_since_epoch()) / 1000.0, us(last - first), us(chip), reads, writes);
            reads = writes = 0u;
            chip = {};
        }
        void touch()
        {
            const auto now = Clock::now();
            if (now - last > std::chrono::milliseconds(2))
            {
                finish();
                first = now;
            }
            last = now;
        }
    };

    struct IpuGlue
    {
        ::ipu::Chip chip;
        unsigned raised = 0u; // see ps2x::ipu::raisedInterrupts
        bool trace = false;
        IpuTimes times;
        IpuGlue()
        {
            const char *traceEnv = std::getenv("PS2X_IPU_TRACE");
            trace = traceEnv != nullptr && traceEnv[0] != '0' && traceEnv[0] != 0;
        }
    };

    IpuGlue &ipuGlue()
    {
        static IpuGlue glue;
        return glue;
    }

    // Shows the chip's interrupts in the guest's status registers and keeps them for the handlers.
    template <class IoMap>
    void ipuRaise(IpuGlue &glue, IoMap &io)
    {
        const unsigned raised = glue.chip.take_interrupts();
        if (raised == 0u)
            return;
        glue.raised |= raised;
        if ((raised & ::ipu::command_ended) != 0u)
            io[0x1000F000u] |= 1u << 8;
        const uint32_t causes = ((raised & ::ipu::from_chip_ended) != 0u ? 1u << 3 : 0u) |
                                ((raised & ::ipu::to_chip_ended) != 0u ? 1u << 4 : 0u);
        if (causes == 0u)
            return;
        uint32_t &dstat = io[0x1000E010u];
        dstat |= causes;
        if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
            dstat |= 1u << 31;
        else
            dstat &= ~(1u << 31);
    }

    template <class IoMap>
    void ipuWrite(IoMap &io, uint8_t *rdram, uint8_t *scratchpad, uint32_t address, uint32_t value)
    {
        IpuGlue &glue = ipuGlue();
        if (glue.trace && (address == 0x10002000u || address == 0x10002010u))
            std::fprintf(stderr, "[ipu] %s=0x%08x ctrl=0x%08x bp=0x%05x in(madr=0x%x qwc=%u) out(madr=0x%x qwc=%u)\n",
                         address == 0x10002000u ? "CMD" : "CTRL", value, glue.chip.read(0x10002010u),
                         glue.chip.read(0x10002020u), glue.chip.read(0x1000B410u), glue.chip.read(0x1000B420u),
                         glue.chip.read(0x1000B010u), glue.chip.read(0x1000B020u));
        glue.chip.set_memory({{rdram, PS2_RAM_SIZE}, {scratchpad, PS2_SCRATCHPAD_SIZE}});
        if (glue.times.file == nullptr)
        {
            glue.chip.write(address, value);
        }
        else
        {
            glue.times.touch();
            glue.chip.write(address, value);
            const auto end = IpuTimes::Clock::now();
            glue.times.chip += end - glue.times.last;
            glue.times.last = end;
            ++glue.times.writes;
        }
        ipuRaise(glue, io);
    }

    uint32_t ipuRead(uint32_t address)
    {
        IpuGlue &glue = ipuGlue();
        ++glue.times.reads;
        return glue.chip.read(address);
    }
}

unsigned ps2x::ipu::raisedInterrupts() { return ipuGlue().raised; }
void ps2x::ipu::clearInterrupts(unsigned bits) { ipuGlue().raised &= ~bits; }
#include <algorithm>
#include <string>
#include <vector>

namespace
{
    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            ps2x::health::hit("memory.out_of_bounds", address);
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            ps2x::health::hit("gs.unknown_privileged", addr);
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    // Keep the SPR bit in the chain cursor and return stack. Accept the EE aliases
    // already used by callers, but never publish an EE pointer as a DMAC register.
    inline uint32_t dmaRegisterAddress(uint32_t address)
    {
        return ps2IsScratchpadAddress(address) ? 0x80000000u | ps2ScratchpadOffset(address) : address;
    }

    // Only memory accesses need an EE address. Scratchpad offsets wrap at 16 KiB.
    inline uint32_t dmaReadAddress(uint32_t address)
    {
        return (address & 0x80000000u) != 0u
                   ? PS2_SCRATCHPAD_BASE + (address & (PS2_SCRATCHPAD_SIZE - 1u))
                   : address;
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>(tag >> 32u);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

namespace
{
    // State of the one instance that batches its EE timers (see batchEeTimers). Kept outside the class so
    // that PS2Memory, which PS2Runtime holds by value, keeps its size. Used by the EE executor thread only.
    struct EeTimerBatch
    {
        std::atomic<const PS2Memory *> owner{nullptr};
        uint64_t lag = 0u;   // counted EE cycles not yet applied to the timers
        uint64_t quiet = 0u; // further cycles that still cannot reach a timer interrupt
        uint32_t *gifStat = nullptr;  // GIF_STAT and INTC_STAT values in m_ioRegisters once they exist
        uint32_t *intcStat = nullptr; // (node addresses of an unordered_map do not move)
    };
    EeTimerBatch g_eeTimerBatch;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
}

PS2Memory::~PS2Memory()
{
    if (g_eeTimerBatch.owner.load(std::memory_order_relaxed) == this)
    {
        g_eeTimerBatch.lag = 0u;
        g_eeTimerBatch.owner.store(nullptr, std::memory_order_relaxed);
    }
    ps2x::vif1defer::forget(*this);
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

// Every guest store to a register asks for the DMA channels that have finished. The count spares the lock when there is nothing.
static std::atomic<uint32_t> g_completedDmacWaiting{0u};

bool PS2Memory::initialize(size_t ramSize)
{
    ps2x::vif1defer::flush(*this); // a queued VIF1 job runs before the memory is set up again
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        g_completedDmacWaiting.fetch_sub(static_cast<uint32_t>(m_completedDmacCauses.size()), std::memory_order_relaxed);
        m_completedDmacCauses.clear();
    }
    ipuGlue().chip = ::ipu::Chip();
    ps2x::ipu::clearInterrupts(~0u);
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    m_vif1DirectRemainingQw = 0u;
    m_vif1DirectRemainingHl = false;
    m_vif1Held.clear();
    m_vif1DmaStalled = false;
    m_vif1ReadFifoQwc = 0u;
    m_vif1ReadDma = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();
        if (g_eeTimerBatch.owner.load(std::memory_order_relaxed) == this)
        {
            g_eeTimerBatch.gifStat = nullptr;
            g_eeTimerBatch.intcStat = nullptr;
        }

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

bool PS2Memory::batchEeTimers() noexcept
{
    const PS2Memory *expected = nullptr;
    if (!g_eeTimerBatch.owner.compare_exchange_strong(expected, this) && expected != this)
        return false;
    g_eeTimerBatch.lag = 0u;
    g_eeTimerBatch.quiet = 0u;
    g_eeTimerBatch.gifStat = nullptr;
    g_eeTimerBatch.intcStat = nullptr;
    return true;
}

void PS2Memory::stopBatchingEeTimers() noexcept
{
    if (g_eeTimerBatch.owner.load(std::memory_order_relaxed) != this)
        return;
    applyBatchedEeTimerCycles();
    g_eeTimerBatch.quiet = 0u;
    g_eeTimerBatch.gifStat = nullptr;
    g_eeTimerBatch.intcStat = nullptr;
    g_eeTimerBatch.owner.store(nullptr, std::memory_order_relaxed);
}

uint64_t PS2Memory::quietEeTimerCycles() const noexcept
{
    return g_eeTimerBatch.owner.load(std::memory_order_relaxed) == this ? g_eeTimerBatch.quiet : 0u;
}

// Before a timer register is read or written, or the next interrupt distance is asked for.
void PS2Memory::applyBatchedEeTimerCycles() noexcept
{
    if (g_eeTimerBatch.owner.load(std::memory_order_relaxed) != this || g_eeTimerBatch.lag == 0u)
        return;
    const uint64_t lag = g_eeTimerBatch.lag;
    g_eeTimerBatch.lag = 0u;
    [[maybe_unused]] const uint32_t raised = applyEeTimerCycles(lag);
    assert(raised == 0u && "batched EE timer cycles crossed an interrupt");
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
    if (g_eeTimerBatch.owner.load(std::memory_order_relaxed) == this)
    {
        g_eeTimerBatch.lag = 0u;
        g_eeTimerBatch.quiet = 0u;
    }
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    constexpr uint32_t kGifStat = 0x10003020u;
    constexpr uint32_t kGifFqcMask = 0x1F000000u;
    if (g_eeTimerBatch.owner.load(std::memory_order_relaxed) != this)
    {
        auto gifStatIt = m_ioRegisters.find(kGifStat);
        if (gifStatIt != m_ioRegisters.end())
            gifStatIt->second &= ~kGifFqcMask;
        return applyEeTimerCycles(eeCycles);
    }

    EeTimerBatch &batch = g_eeTimerBatch;
    if (batch.gifStat == nullptr)
    {
        auto gifStatIt = m_ioRegisters.find(kGifStat);
        if (gifStatIt != m_ioRegisters.end())
            batch.gifStat = &gifStatIt->second;
    }
    if (batch.gifStat != nullptr)
        *batch.gifStat &= ~kGifFqcMask;
    if (eeCycles <= batch.quiet)
    {
        batch.quiet -= eeCycles;
        batch.lag += eeCycles;
        return 0u;
    }
    const uint64_t cycles = batch.lag + eeCycles;
    batch.lag = 0u;
    const uint32_t raised = applyEeTimerCycles(cycles);
    const uint64_t next = eeTimerInterruptDistance();
    batch.quiet = next == std::numeric_limits<uint64_t>::max() ? next : next - 1u;
    return raised;
}

uint32_t PS2Memory::applyEeTimerCycles(uint64_t eeCycles) noexcept
{
    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() noexcept
{
    applyBatchedEeTimerCycles();
    return eeTimerInterruptDistance();
}

uint64_t PS2Memory::eeTimerInterruptDistance() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}


// ---- Measurement only: how much a VIF1 worker thread could overlap with the EE (PS2X_VIF1_OVERLAP=1) ----------------
// For each DMA channel 1 kick it measures W, the host time spent processing it (VIF1 parsing, VU1 runs, GS submits),
// and T, the host time from the end of the kick to the EE's first access to something a worker would own (VIF1 /
// GIF registers, the VIF1 FIFO, channel 1 registers, VU1 memory, GS privileged registers, or the next channel 1 kick).
// min(W, T) summed is an upper bound of what moving that work to another thread could save. Printed every 10 s.
namespace
{
    struct Vif1Overlap
    {
        bool enabled = false;
        bool open = false;
        std::chrono::steady_clock::time_point kickEnd{}, lastReport = std::chrono::steady_clock::now();
        double work = 0.0;            // W of the open kick (seconds)
        double sumWork = 0.0, sumOverlap = 0.0, sumGap = 0.0;
        uint64_t kicks = 0, ch2Kicks = 0, fences[8] = {};
        std::unordered_map<uint64_t, uint64_t> fenceSites; // (write << 32 | physical address) -> count
        Vif1Overlap()
        {
            const char *e = std::getenv("PS2X_VIF1_OVERLAP");
            enabled = e != nullptr && e[0] == '1';
        }
        static int classify(uint32_t phys)
        {
            if (phys >= 0x10003000u && phys < 0x10003100u) return 0; // GIF registers
            if (phys >= 0x10003C00u && phys < 0x10004000u) return 1; // VIF1 registers
            if (phys >= 0x10005000u && phys < 0x10005010u) return 2; // VIF1 FIFO
            if (phys >= 0x10009000u && phys < 0x10009100u) return 3; // channel 1 registers
            if (phys >= 0x11008000u && phys < 0x11010000u) return 4; // VU1 code / data
            if (phys >= 0x12000000u && phys < 0x12002000u) return 5; // GS privileged
            return -1;
        }
        void fence(int reason)
        {
            if (!open)
                return;
            const double gap = std::chrono::duration<double>(std::chrono::steady_clock::now() - kickEnd).count();
            sumGap += gap;
            sumOverlap += gap < work ? gap : work;
            ++fences[reason];
            open = false;
        }
        void report()
        {
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(now - lastReport).count() < 10.0)
                return;
            const double window = std::chrono::duration<double>(now - lastReport).count();
            lastReport = now;
            std::fprintf(stderr, "[vif1-overlap] window=%.1fs kicks=%llu ch2=%llu work=%.3fs (%.1f%%) overlap-bound=%.3fs (%.1f%%) mean-gap=%.1fus fences gif=%llu vif1reg=%llu fifo=%llu ch1=%llu vu1mem=%llu gspriv=%llu nextkick=%llu\n",
                         window, static_cast<unsigned long long>(kicks), static_cast<unsigned long long>(ch2Kicks),
                         sumWork, 100.0 * sumWork / window, sumOverlap, 100.0 * sumOverlap / window,
                         kicks ? 1e6 * sumGap / kicks : 0.0,
                         static_cast<unsigned long long>(fences[0]), static_cast<unsigned long long>(fences[1]),
                         static_cast<unsigned long long>(fences[2]), static_cast<unsigned long long>(fences[3]),
                         static_cast<unsigned long long>(fences[4]), static_cast<unsigned long long>(fences[5]),
                         static_cast<unsigned long long>(fences[6]));
            for (const auto &site : fenceSites)
                std::fprintf(stderr, "[vif1-overlap]   first touch %s 0x%08x x%llu\n", (site.first >> 32) ? "write" : "read ",
                             static_cast<unsigned>(site.first), static_cast<unsigned long long>(site.second));
            fenceSites.clear();
            sumWork = sumOverlap = sumGap = 0.0;
            kicks = ch2Kicks = 0;
            for (uint64_t &f : fences)
                f = 0;
        }
    };
    Vif1Overlap g_vif1Overlap;

    // An EE access to physical I/O / VU address `phys` (reads and writes alike).
    inline void vif1OverlapAccess(uint32_t address, bool write = false)
    {
        if (!g_vif1Overlap.enabled || !g_vif1Overlap.open)
            return;
        const int reason = Vif1Overlap::classify(address & 0x1FFFFFFFu);
        // PS2X_VIF1_OVERLAP_MARK=1: assume reads of VIF1_MARK are answered from a pre-scan (do not count as a fence).
        static const bool s_markPredicted = [] {
            const char *e = std::getenv("PS2X_VIF1_OVERLAP_MARK");
            return e != nullptr && e[0] == '1';
        }();
        if (s_markPredicted && !write && (address & 0x1FFFFFFFu) == 0x10003C30u)
            return;
        // With the same switch: writes to VIF1 registers are assumed to go into the ordered queue (no fence).
        if (s_markPredicted && write && reason == 1)
            return;
        // ... and channel 1 register reads are answered from the pre-scan's chain walk (instant completion).
        if (s_markPredicted && !write && reason == 3)
            return;
        if (reason >= 0)
        {
            ++g_vif1Overlap.fenceSites[(static_cast<uint64_t>(write) << 32) | (address & 0x1FFFFFFFu)];
            g_vif1Overlap.fence(reason);
        }
    }

    // Wraps the processing of a channel 1 kick (constructed before it, destroyed after it).
    struct Vif1KickTimer
    {
        bool active;
        std::chrono::steady_clock::time_point start;
        explicit Vif1KickTimer(bool kick) : active(kick && g_vif1Overlap.enabled)
        {
            if (active)
            {
                g_vif1Overlap.fence(6);
                start = std::chrono::steady_clock::now();
            }
        }
        ~Vif1KickTimer()
        {
            if (!active)
                return;
            const auto end = std::chrono::steady_clock::now();
            g_vif1Overlap.work = std::chrono::duration<double>(end - start).count();
            g_vif1Overlap.sumWork += g_vif1Overlap.work;
            ++g_vif1Overlap.kicks;
            g_vif1Overlap.kickEnd = end;
            g_vif1Overlap.open = true;
            g_vif1Overlap.report();
        }
    };
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        ps2x::health::hit("memory.tlb_miss", virtualAddress);
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

// An aligned access of `size` bytes to the scratchpad, answered before anything else: only the processor and DMA see
// that memory, so no device has to catch up first. libmpeg and the skinning code live on it.
static inline bool plainScratchpad(uint32_t address, uint32_t size)
{
    return (address & (0xFFFFC000u | (size - 1u))) == PS2_SCRATCHPAD_BASE;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    if (plainScratchpad(address, 1u))
    {
        uint8_t value;
        std::memcpy(&value, m_scratchpad + (address & 0x3FFFu), sizeof(value));
        return value;
    }
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address); vif1OverlapAccess(address); }
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    ps2x::health::hit("memory.unmapped_read", address);
    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (plainScratchpad(address, 2u))
    {
        uint16_t value;
        std::memcpy(&value, m_scratchpad + (address & 0x3FFFu), sizeof(value));
        return value;
    }
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address); vif1OverlapAccess(address); }
    if (address & 1)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    ps2x::health::hit("memory.unmapped_read", address);
    return 0;
}

const uint32_t *PS2Memory::plainIntcStat() const noexcept
{
    return g_eeTimerBatch.owner.load(std::memory_order_relaxed) == this && !g_vif1Overlap.enabled ? g_eeTimerBatch.intcStat : nullptr;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (plainScratchpad(address, 4u))
    {
        uint32_t value;
        std::memcpy(&value, m_scratchpad + (address & 0x3FFFu), sizeof(value));
        return value;
    }
    if (::ipu::Chip::has(address)) // the picture decoder and DMA channels 3 and 4: no matter of VIF1 either
        return ipuRead(address);
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address); vif1OverlapAccess(address); }
    if (address & 3)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    // Direct MMIO polls already have the physical address. Aliases still use
    // the normal translation path below, including scratchpad and the TLB.
    if (isIoRegister(address))
        return readIORegister(address);

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    ps2x::health::hit("memory.unmapped_read", address);
    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (plainScratchpad(address, 8u))
    {
        uint64_t value;
        std::memcpy(&value, m_scratchpad + (address & 0x3FFFu), sizeof(value));
        return value;
    }
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address); vif1OverlapAccess(address); }
    if (address & 7)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address) && !::ipu::Chip::has(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (plainScratchpad(address, 16u))
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_scratchpad + (address & 0x3FFFu)));
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address); vif1OverlapAccess(address); }
    if (address & 15)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10007000u) // IPU_out_FIFO
    {
        const ::ipu::Quadword data = ipuGlue().chip.pop().value_or(::ipu::Quadword{});
        ipuRaise(ipuGlue(), m_ioRegisters);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(data.data()));
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO, GS to EE
    {
        alignas(16) uint8_t fifoData[16] = {};
        popVif1ReadFifo(fifoData);
        return _mm_load_si128(reinterpret_cast<const __m128i *>(fifoData));
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    if (!isIoRegister(physAddr))
        ps2x::health::hit("memory.unmapped_read", address);
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    if (plainScratchpad(address, 1u))
    {
        std::memcpy(m_scratchpad + (address & 0x3FFFu), &value, sizeof(value));
        return;
    }
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address, true); vif1OverlapAccess(address, true); }
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
        if (!isIoRegister(physAddr))
            ps2x::health::hit("memory.unmapped_write", address);
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (plainScratchpad(address, 2u))
    {
        std::memcpy(m_scratchpad + (address & 0x3FFFu), &value, sizeof(value));
        return;
    }
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address, true); vif1OverlapAccess(address, true); }
    if (address & 1)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
        if (!isIoRegister(physAddr))
            ps2x::health::hit("memory.unmapped_write", address);
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (plainScratchpad(address, 4u))
    {
        std::memcpy(m_scratchpad + (address & 0x3FFFu), &value, sizeof(value));
        return;
    }
    if (::ipu::Chip::has(address))
    {
        ipuWrite(m_ioRegisters, m_rdram, m_scratchpad, address, value);
        return;
    }
    const uint32_t overlapPhys = address & 0x1FFFFFFFu;
    if (overlapPhys == 0x1000A000u && (value & 0x100u) != 0u && g_vif1Overlap.enabled)
        ++g_vif1Overlap.ch2Kicks;
    else if (overlapPhys >= 0x10000000u && !(overlapPhys == 0x10009000u && (value & 0x100u) != 0u))
        { ps2x::vif1defer::access(*this, address, true, true); vif1OverlapAccess(address, true); }
    const Vif1KickTimer overlapKick(overlapPhys == 0x10009000u && (value & 0x100u) != 0u);
    if (address & 3)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
        if (!isIoRegister(physAddr))
            ps2x::health::hit("memory.unmapped_write", address);
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (plainScratchpad(address, 8u))
    {
        std::memcpy(m_scratchpad + (address & 0x3FFFu), &value, sizeof(value));
        return;
    }
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address, true); vif1OverlapAccess(address, true); }
    if (address & 7)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
        if (!isIoRegister(physAddr))
            ps2x::health::hit("memory.unmapped_write", address);
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (plainScratchpad(address, 16u))
    {
        _mm_storeu_si128(reinterpret_cast<__m128i *>(m_scratchpad + (address & 0x3FFFu)), value);
        return;
    }
    if ((address & 0x1FFFFFFFu) >= 0x10000000u)
        { ps2x::vif1defer::access(*this, address, true); vif1OverlapAccess(address, true); }
    if (address & 15)
    {
        ps2x::health::hit("memory.unaligned", address);
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF1Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10007010u) // IPU_in_FIFO
    {
        ::ipu::Quadword data;
        _mm_storeu_si128(reinterpret_cast<__m128i *>(data.data()), value);
        ipuGlue().chip.push(data);
        ipuRaise(ipuGlue(), m_ioRegisters);
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
        if (!isIoRegister(physAddr))
            ps2x::health::hit("memory.unmapped_write", address);
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

void PS2Memory::finishVif1Dma()
{
    // A terminal interrupt can leave VIS set with all input consumed.
    m_vif1DmaStalled = !m_vif1Held.empty() && (ps2x::vif1defer::guestVif1(*this).stat & kVifVis);
    if (!m_vif1DmaStalled)
    {
        m_ioRegisters[0x10009020u] = 0;
        completeDmacChannel(0x10009000u, 1u);
    }
}

bool PS2Memory::vif1Reversed()
{
    return (ps2x::vif1defer::guestVif1(*this).stat & kVifFdr) != 0u && (gs_regs.busdir & 1u) != 0u;
}

void PS2Memory::fillVif1ReadFifo()
{
    if (!m_gsReadbackCallback || !vif1Reversed())
        return;
    ps2x::vif1defer::flush(*this); // The transfer command may still be queued.
    while (m_vif1ReadFifoQwc < kVif1FifoQwc)
    {
        uint8_t *quadword = m_vif1ReadFifo.data() + m_vif1ReadFifoQwc * 16u;
        const uint32_t bytes = m_gsReadbackCallback(quadword, 16u);
        if (bytes == 0u)
            break;
        std::memset(quadword + bytes, 0, 16u - bytes);
        ++m_vif1ReadFifoQwc;
    }
}

void PS2Memory::popVif1ReadFifo(uint8_t *quadword)
{
    fillVif1ReadFifo();
    if (m_vif1ReadFifoQwc == 0u)
        return;
    std::memcpy(quadword, m_vif1ReadFifo.data(), 16u);
    --m_vif1ReadFifoQwc;
    std::memmove(m_vif1ReadFifo.data(), m_vif1ReadFifo.data() + 16u, m_vif1ReadFifoQwc * 16u);
}

// Channel 1 with CHCR.DIR clear: the GS is the source and MADR is the destination.
// Without data the channel stays busy, as on the console, until the GS supplies it or the guest stops it.
void PS2Memory::runVif1ReadDma()
{
    constexpr uint32_t kChannel = 0x10009000u;
    uint32_t &madr = m_ioRegisters[kChannel + 0x10u];
    uint32_t &qwcRegister = m_ioRegisters[kChannel + 0x20u];
    uint32_t qwc = qwcRegister & 0xFFFFu;
    while (qwc != 0u)
    {
        fillVif1ReadFifo();
        const uint32_t count = std::min(qwc, m_vif1ReadFifoQwc);
        if (count == 0u)
            break;
        for (uint32_t i = 0u; i < count; ++i)
        {
            // MADR is a physical address. Bit 31 selects the scratchpad.
            const uint32_t offset = madr & 0x7FFFFFF0u;
            const uint8_t *source = m_vif1ReadFifo.data() + i * 16u;
            if ((madr >> 31u) != 0u || isScratchpad(madr))
                std::memcpy(m_scratchpad + (offset & (PS2_SCRATCHPAD_SIZE - 1u)), source, 16u);
            else if (offset <= PS2_RAM_SIZE - 16u)
            {
                std::memcpy(m_rdram + offset, source, 16u);
                markModified(offset, 16u);
            }
            madr += 16u;
        }
        m_vif1ReadFifoQwc -= count;
        std::memmove(m_vif1ReadFifo.data(), m_vif1ReadFifo.data() + count * 16u, m_vif1ReadFifoQwc * 16u);
        qwc -= count;
        qwcRegister = qwc;
    }
    m_vif1ReadDma = qwc != 0u;
    if (!m_vif1ReadDma)
        completeDmacChannel(kChannel, 1u);
}

void PS2Memory::resumeVif1()
{
    std::vector<uint8_t> tail;
    tail.swap(m_vif1Held);
    processVIF1Data(tail.data(), static_cast<uint32_t>(tail.size()));
    if (m_gifArbiter)
        m_gifArbiter->drain();
    if (m_vif1DmaStalled)
        finishVif1Dma();
}

void PS2Memory::applyVif1RegisterWrite(uint32_t address, uint32_t value)
{
    // While a deferred job runs on the worker, the guest's writes go to the guest view (and are replayed onto
    // the parser state when the job is finished).
    VIFRegisters &vregs = ps2x::vif1defer::guestVif1(*this);
    switch (address)
    {
    case 0x10003C00u: // VIF1_STAT: FDR is the only writable bit. Changing the direction empties the FIFO.
        if (((vregs.stat ^ value) & kVifFdr) != 0u)
            m_vif1ReadFifoQwc = 0u;
        vregs.stat = (vregs.stat & ~kVifFdr) | (value & kVifFdr);
        break;
    case 0x10003C10u:     // VIF1_FBRST
        if (value & 0x1u) // RST
        {
            const bool wasPath3Masked = m_path3Masked;
            vif1_regs = {};
            m_vif1PendingPath2ImageQwc = 0u;
            m_vif1PendingPath2DirectHl = false;
            m_vif1DirectRemainingQw = 0u;
            m_vif1DirectRemainingHl = false;
            m_vif1Held.clear();
            m_vif1ReadFifoQwc = 0u;
            if (m_vif1DmaStalled)
                m_ioRegisters[0x10009000u] &= ~0x100u;
            m_vif1DmaStalled = false;
            m_path3Masked = false;
            if (wasPath3Masked)
                flushMaskedPath3Packets();
        }
        if (value & 0x8u) // STC
        {
            const bool stalled = (vregs.stat & kVifVis) != 0;
            vregs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            if (stalled && !m_vif1Held.empty())
                resumeVif1();
        }
        break;
    case 0x10003C30u:
        vregs.mark = value & 0xFFFFu;
        vregs.stat &= ~(1u << 6); // clear MRK flag on CPU write
        break;
    case 0x10003C20u:
        vregs.err = value & 0x7u;
        break;
    case 0x10003C40u:
        vregs.cycle = value & 0xFFFFu;
        break;
    case 0x10003C50u:
        vregs.mode = value & 0x3u;
        break;
    case 0x10003C60u:
        vregs.num = value & 0xFFu;
        break;
    case 0x10003C70u:
        vregs.mask = value;
        break;
    case 0x10003C80u:
        vregs.code = value;
        break;
    case 0x10003C90u:
        vregs.itops = value & 0x3FFu;
        break;
    case 0x10003CA0u:
        vregs.base = value & 0x3FFu;
        break;
    case 0x10003CB0u:
        vregs.ofst = value & 0x3FFu;
        break;
    case 0x10003CC0u:
        vregs.tops = value & 0x3FFu;
        break;
    case 0x10003CD0u:
        vregs.itop = value & 0x3FFu;
        break;
    case 0x10003CE0u:
        vregs.top = value & 0x3FFu;
        break;
    default:
        break;
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    if(address == 0x1000F000u) // INTC_STAT: write-one-to-clear latched sources
    {
        m_ioRegisters[address] &= ~value;
        return true;
    }
    if (::ipu::Chip::has(address)) // the picture decoder and DMA channels 3 and 4
    {
        ipuWrite(m_ioRegisters, m_rdram, m_scratchpad, address, value);
        return true;
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        applyBatchedEeTimerCycles();
        if (g_eeTimerBatch.owner.load(std::memory_order_relaxed) == this)
            g_eeTimerBatch.quiet = 0u; // the write may bring an interrupt nearer; recomputed at the next advance
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        ps2x::vif1defer::access(*this, address, true, true);
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        if (ps2x::vif1defer::g_pending)
            ps2x::vif1defer::recordVif1Write(*this, address, value);

        applyVif1RegisterWrite(address, value);
        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if (address == 0x10009000u)
            m_vif1ReadDma = false; // A new start or a forced stop ends a transfer that waits for the GS.
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            if (channelBase == 0x10009000u && (value & 0xDu) == 0u) // Normal mode, device to memory.
            {
                if ((qwc & 0xFFFFu) != 0u)
                    runVif1ReadDma();
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t dmaAddr, uint32_t qwCount)
                {
                    const uint32_t srcAddr = dmaReadAddress(dmaAddr);
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;
                if (auto *pictures = ps2x::PictureRecorder::active; pictures && channelBase != 0x10008000u)
                    pictures->kick(channelBase == 0x10009000u ? 1u : 2u, chcr, madr, qwc, m_ioRegisters[channelBase + 0x30],
                                   m_ioRegisters[channelBase + 0x40], m_ioRegisters[channelBase + 0x50]);

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = dmaRegisterAddress(m_ioRegisters[channelBase + 0x30]);
                    uint32_t asr0 = dmaRegisterAddress(m_ioRegisters[channelBase + 0x40]);
                    uint32_t asr1 = dmaRegisterAddress(m_ioRegisters[channelBase + 0x50]);
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    // Runaway guard only. Real frames exceed 4096 tags (AE3 sends every text glyph
                    // as its own small chain entry), and a truncated chain loses the trailing
                    // MARK+interrupt the game waits for, so the bound must be far above any frame.
                    const int kMaxChainTags = 1 << 20;
                    std::vector<uint8_t> chainBuf;
                    if (channelBase == 0x10009000u)
                        chainBuf = ps2x::vif1defer::takeRetiredChainBuffer();

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        src = translateAddress(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            chainBuf.insert(chainBuf.end(), base2 + src, base2 + src + chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    auto appendVifTagData = [&](uint32_t localTagAddr)
                    {
                        uint32_t tagPhys = 0u;
                        const bool tagScratch = isScratchpad(localTagAddr);
                        tagPhys = translateAddress(localTagAddr);

                        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
                        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        if (tagPhys + 16u > localMax)
                            return;

                        // CHCR.TTE sends the DMAtag's upper 64 bits to the channel before
                        // the tag payload. VIF chains use those bytes for two VIFcodes.
                        chainBuf.insert(chainBuf.end(), localBase + tagPhys + 8u, localBase + tagPhys + 16u);
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    // Opt-in diagnostic: PS2X_DMA_CHAIN_TRACE=<seconds> logs every DMAtag of the first
                    // VIF1 chain started after that time (dma_chain_trace.txt) and snapshots EE RAM
                    // (ee_ram_chain.bin) at that moment.
                    std::FILE *chainTrace = nullptr;
                    if (channelBase == 0x10009000u)
                    {
                        static const double s_chainTraceAfter = []() {
                            const char *value = std::getenv("PS2X_DMA_CHAIN_TRACE");
                            return value ? std::atof(value) : -1.0;
                        }();
                        static const auto s_chainTraceStart = std::chrono::steady_clock::now();
                        static bool s_chainTraceDone = false;
                        if (s_chainTraceAfter >= 0.0 && !s_chainTraceDone &&
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_chainTraceStart).count() >=
                                s_chainTraceAfter)
                        {
                            s_chainTraceDone = true;
                            chainTrace = std::fopen("dma_chain_trace.txt", "w");
                            if (std::FILE *ram = std::fopen("ee_ram_chain.bin", "wb"))
                            {
                                std::fwrite(m_rdram, 1, PS2_RAM_SIZE, ram);
                                std::fclose(ram);
                            }
                            if (chainTrace != nullptr)
                                std::fprintf(chainTrace, "chcr=%08x tadr=%08x asr0=%08x asr1=%08x%c", chcr, tagAddr, asr0, asr1, 10);
                        }
                    }

                    int tagsProcessed = 0;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;

                    while (tagsProcessed < kMaxChainTags)
                    {
                        const uint32_t currentTagAddr = dmaReadAddress(tagAddr);
                        const bool tagInSPR = isScratchpad(currentTagAddr);
                        uint32_t physTag = 0;
                        try
                        {
                            physTag = translateAddress(currentTagAddr);
                        }
                        catch (...)
                        {
                            ps2x::health::hit("dma.tag_address", tagAddr);
                            break;
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                        {
                            ps2x::health::hit("dma.tag_address", tagAddr);
                            break;
                        }

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        const uint32_t addr = dmaRegisterAddress(static_cast<uint32_t>(tag >> 32u));
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;
                        if (chainTrace != nullptr)
                        {
                            uint32_t vifWords[2];
                            std::memcpy(vifWords, tp + 8, sizeof(vifWords));
                            std::fprintf(chainTrace, "tag@%08x id=%u qwc=%u addr=%08x irq=%d vif=%08x,%08x out=%zu%c", tagAddr, id,
                                         static_cast<unsigned>(tagQwc), addr, irq ? 1 : 0, vifWords[0], vifWords[1],
                                         chainBuf.size(), 10);
                        }

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                                else
                                    ps2x::health::hit("dma.stack_full", tagAddr);
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (transferTagData)
                            appendVifTagData(currentTagAddr);

                        if (hasPayload)
                            appendData(dmaReadAddress(dataAddr), tagQwc);
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                            break;
                        if (tagsProcessed == kMaxChainTags)
                            ps2x::health::hit("dma.chain_limit", tagAddr);
                    }

                    if (chainTrace != nullptr)
                        std::fclose(chainTrace);

                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (!chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;
    if (IpuTimes &times = ipuGlue().times; times.file != nullptr && times.reads != 0u)
        times.touch();

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode == 1u && channelBase == kSprFromChannel)
    {
        // fromSPR destination chain: the DMAtags sit in the scratchpad stream itself. Each tag
        // gives QWC and the main-memory destination (ADDR); its payload follows it in the
        // scratchpad and the tag is not transferred. ID 0 (cnts) and 1 (cnt) continue with the
        // tag after the payload, ID 7 (end) finishes after its payload. AE3 skins meshes in the
        // scratchpad and ships positions and normals to the frame packet this way (0x3BA2A0).
        uint32_t sadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;
        uint32_t madr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
        uint32_t lastTagUpper = (chcr >> 16u) & 0xFFFFu;
        const bool tagInterruptEnabled = (chcr & (1u << 7u)) != 0u;
        bool finished = false;
        for (uint32_t tags = 0u; tags < 4096u && !finished; ++tags)
        {
            uint64_t tag = 0u;
            std::memcpy(&tag, m_scratchpad + sadr, sizeof(tag));
            const uint32_t tagQwc = static_cast<uint32_t>(tag & 0xFFFFu);
            const uint32_t id = static_cast<uint32_t>((tag >> 28u) & 0x7u);
            const bool irq = ((tag >> 31u) & 1u) != 0u;
            const uint32_t destination = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFF0u);
            lastTagUpper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
            sadr = (sadr + 16u) & (PS2_SCRATCHPAD_SIZE - 1u);

            uint32_t mainOffset = 0u;
            try
            {
                mainOffset = translateAddress(destination);
            }
            catch (const std::exception &)
            {
                break;
            }
            const uint32_t byteCount = tagQwc * 16u;
            if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
                break;

            uint32_t copied = 0u;
            while (copied < byteCount)
            {
                const uint32_t chunk = std::min(byteCount - copied, PS2_SCRATCHPAD_SIZE - sadr);
                std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + sadr, chunk);
                copied += chunk;
                sadr = (sadr + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
            }
            if (byteCount != 0u)
                markModified(mainOffset, byteCount);
            madr = (destination + byteCount) & 0x7FFFFFF0u;

            if (id == 7u || (irq && tagInterruptEnabled))
                finished = true;
            else if (id != 0u && id != 1u)
                break; // not a destination-chain tag: stop rather than walk garbage
        }

        if (!finished)
            ps2x::health::hit("dma.spr_chain", sadr);
        m_ioRegisters[channelBase + 0x10u] = madr;
        m_ioRegisters[channelBase + 0x20u] = 0u;
        m_ioRegisters[channelBase + 0x80u] = sadr;
        m_ioRegisters[channelBase] = (m_ioRegisters[channelBase] & 0x0000FFFFu) | (lastTagUpper << 16u);
        completeDmacChannel(channelBase, 8u);
        return true;
    }
    if (mode == 1u)
    {
        // toSPR source chain. libmpeg fetches the macroblocks of its reference pictures this way (0x4111xx).
        // The channel has no registers for return addresses, so call and ret (5 and 6) do not exist here.
        uint32_t sadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;
        uint32_t madr = m_ioRegisters[channelBase + 0x10u];
        uint32_t tadr = m_ioRegisters[channelBase + 0x30u];
        uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu; // the rest of a chain that was stopped
        uint32_t tagUpper = (chcr >> 16u) & 0xFFFFu;
        bool finished = false;
        bool valid = true;
        // Copies the block of the current tag; `finished` when that tag ends the chain.
        const auto transfer = [&]
        {
            for (; qwc != 0u; --qwc)
            {
                const uint32_t source = translateAddress(madr & 0x7FFFFFF0u);
                if (source > PS2_RAM_SIZE - 16u)
                {
                    valid = false;
                    return;
                }
                std::memcpy(m_scratchpad + sadr, m_rdram + source, 16u);
                madr += 16u;
                sadr = (sadr + 16u) & (PS2_SCRATCHPAD_SIZE - 1u);
            }
            const uint32_t id = (tagUpper >> 12u) & 0x7u;
            finished = id == 0u || id == 7u || ((tagUpper & 0x8000u) != 0u && (chcr & (1u << 7u)) != 0u);
        };
        if (qwc != 0u)
            transfer();
        for (uint32_t tags = 0u; tags < 4096u && !finished && valid; ++tags)
        {
            const uint32_t place = translateAddress(tadr & 0x7FFFFFF0u);
            if (place > PS2_RAM_SIZE - 16u)
            {
                valid = false;
                break;
            }
            uint64_t tag = 0u;
            std::memcpy(&tag, m_rdram + place, sizeof(tag));
            const uint32_t destination = static_cast<uint32_t>(tag >> 32u);
            qwc = static_cast<uint32_t>(tag & 0xFFFFu);
            tagUpper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
            switch ((tagUpper >> 12u) & 0x7u)
            {
            case 0u: // refe
            case 3u: // ref
            case 4u: // refs
                madr = destination;
                tadr += 16u;
                break;
            case 1u: // cnt
                madr = tadr + 16u;
                tadr = madr + qwc * 16u;
                break;
            case 2u: // next
                madr = tadr + 16u;
                tadr = destination;
                break;
            case 7u: // end
                madr = tadr + 16u;
                break;
            default:
                valid = false;
                break;
            }
            if (valid)
                transfer();
        }
        if (!finished)
            ps2x::health::hit("dma.spr_chain", sadr);
        m_ioRegisters[channelBase + 0x10u] = madr & 0x7FFFFFF0u;
        m_ioRegisters[channelBase + 0x20u] = qwc;
        m_ioRegisters[channelBase + 0x30u] = tadr;
        m_ioRegisters[channelBase + 0x80u] = sadr;
        m_ioRegisters[channelBase] = (m_ioRegisters[channelBase] & 0x0000FFFFu) | (tagUpper << 16u);
        completeDmacChannel(channelBase, 9u);
        return true;
    }
    if (mode != 0u)
    {
        static bool s_reported = false;
        if (!s_reported)
        {
            s_reported = true;
            std::fprintf(stderr, "[DMA:spr] unsupported scratchpad DMA mode %u on channel 0x%08x (chcr=0x%08x)\n",
                         mode, channelBase, chcr);
        }
        return false;
    }

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    try
    {
        mainOffset = translateAddress(originalMadr);
    }
    catch (const std::exception &)
    {
        return false;
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    uint32_t dstat = m_ioRegisters.count(kDStat) ? m_ioRegisters[kDStat] : 0u;
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

void PS2Memory::processPendingTransfers()
{
    // PATH3 / VIF0 / non-chain VIF1 work after a deferred VIF1 job keeps its order behind that job.
    if (ps2x::vif1defer::g_pending &&
        (!m_pendingGifTransfers.empty() || !m_pendingVif0Transfers.empty()))
        ps2x::vif1defer::flush(*this);
    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
    }

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    const bool hadVif1 = !m_pendingVif1Transfers.empty();
    for (auto &p : m_pendingVif1Transfers)
    {
        if (!p.chainData.empty())
        {
            if (!ps2x::vif1defer::tryDefer(*this, p.chainData))
            {
                ps2x::vif1defer::flush(*this); // keep order with an earlier deferred job
                processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
            }
        }
        else if (p.qwc > 0)
        {
            ps2x::vif1defer::flush(*this); // A normal DMA uses the live parser, including split DIRECT state.
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif1Transfers.clear();

    if (m_gifArbiter && !ps2x::vif1defer::g_inFlight) // the worker drains its own output
        m_gifArbiter->drain();

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;

    if (hadGif)
    {
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
        completeDmacChannel(GIF_CHANNEL, 2u);
    }
    if (hadVif0)
    {
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
        completeDmacChannel(VIF0_CHANNEL, 0u);
    }
    if (hadVif1)
        finishVif1Dma();
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
    g_completedDmacWaiting.fetch_add(1u, std::memory_order_release);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    if (g_completedDmacWaiting.load(std::memory_order_acquire) == 0u)
        return {};
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    g_completedDmacWaiting.fetch_sub(static_cast<uint32_t>(causes.size()), std::memory_order_relaxed);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    if (m_gifArbiter && ps2x::vif1defer::t_batchGif)
        ps2x::vif1defer::flushGifPackets(*m_gifArbiter);

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;

    if (m_gifArbiter && ps2x::vif1defer::t_batchGif)
    {
        if (drainImmediately && pathId != GifPathId::Path3 && m_gifArbiter->empty())
        {
            ps2x::vif1defer::appendGifPacket(*m_gifArbiter, data, sizeBytes);
            return;
        }
        ps2x::vif1defer::flushGifPackets(*m_gifArbiter);
    }

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    ps2x::vif1defer::flush(*this); // The worker owns the live PATH3 mask and GIF arbiter.
    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t dmaAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        const uint32_t guestAddr = dmaReadAddress(dmaAddr);
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = dmaRegisterAddress(finalTadr);
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    ps2x::vif1defer::flush(*this); // The worker owns the live PATH3 mask and GIF arbiter.
    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t dmaAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        const uint32_t guestAddr = dmaReadAddress(dmaAddr);
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = dmaRegisterAddress(tadr);
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    if (::ipu::Chip::has(address)) // the picture decoder and DMA channels 3 and 4
        return ipuRead(address);
    // DMA and INTC polls need neither the VIF register view nor timer decoding.
    if (address >= 0x10008000u && address < 0x1000F200u)
    {
        if (address < 0x1000F000u && (address & 0xFFu) == 0u)
        {
            if (address == 0x10009000u && m_vif1ReadDma)
                runVif1ReadDma();
            uint32_t &status = m_ioRegisters[address];
            if (address != 0x10009000u || (!m_vif1DmaStalled && !m_vif1ReadDma))
                status &= ~0x100u;
            return status;
        }
        if (address == 0x1000F000u && g_eeTimerBatch.owner.load(std::memory_order_relaxed) == this)
        {
            // INTC_STAT is polled tens of thousands of times per field; skip the map lookup once it exists.
            if (g_eeTimerBatch.intcStat == nullptr)
            {
                const auto found = m_ioRegisters.find(address);
                if (found == m_ioRegisters.end())
                    return 0u;
                g_eeTimerBatch.intcStat = &found->second;
            }
            return *g_eeTimerBatch.intcStat;
        }
        const auto it = m_ioRegisters.find(address);
        return it != m_ioRegisters.end() ? it->second : 0u;
    }

    // VIF commands update live device state, not the CPU-write shadow map.
    const VIFRegisters &vif1View = ps2x::vif1defer::guestVif1(*this);
    switch(address)
    {
    case 0x10003C00u:
        if ((vif1View.stat & kVifFdr) == 0u)
            return vif1View.stat;
        fillVif1ReadFifo();
        return (ps2x::vif1defer::guestVif1(*this).stat & ~(0x1Fu << 24)) | (m_vif1ReadFifoQwc << 24); // FQC
    case 0x10003C10u: return vif1View.fbrst;
    case 0x10003C20u: return vif1View.err;
    case 0x10003C30u: return vif1View.mark;
    case 0x10003C40u: return vif1View.cycle;
    case 0x10003C50u: return vif1View.mode;
    case 0x10003C60u: return vif1View.num;
    case 0x10003C70u: return vif1View.mask;
    case 0x10003C80u: return vif1View.code;
    case 0x10003C90u: return vif1View.itops;
    case 0x10003CA0u: return vif1View.base;
    case 0x10003CB0u: return vif1View.ofst;
    case 0x10003CC0u: return vif1View.tops;
    case 0x10003CD0u: return vif1View.itop;
    case 0x10003CE0u: return vif1View.top;
    default: break;
    }
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        applyBatchedEeTimerCycles();
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        ps2x::vif1defer::access(*this, address);
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (ps2x::vif1defer::guestPath3Masked(*this) ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
