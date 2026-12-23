// Included twice, with PS2X_AOT_EXACT 0 (SSE's arithmetic, as before) and 1 (the console's, PS2X_VU_EXACT).
#if PS2X_AOT_EXACT
#define PS2X_AOT_NAME(name) name##Exact
#define aotFmac aotFmacExact
#else
#define PS2X_AOT_NAME(name) name
#endif
#define aotMax aotMaxOf<PS2X_AOT_EXACT>
#define aotMin aotMinOf<PS2X_AOT_EXACT>
#define aotAbs aotAbsOf<PS2X_AOT_EXACT>
#define aotImmediate aotImmediateOf<PS2X_AOT_EXACT>

// Local to execute(): the generated methods have private access without changing the
// layout of VU1Interpreter or adding an entry point reachable from resume().
struct PS2X_AOT_NAME(Vu1AotKernel)
{
    VU1Interpreter &v;
    VU1State &s;
    uint8_t *data;
    uint64_t limit;
    bool singleStep = false; // Forced exits must count every block, including loop iterations.

    // Only single-tag transfers enter this kernel. Let the reference engine parse
    // the first qword and publish the last. Between stores, the intervening
    // qwords see an unchanged data buffer. Stop on the last qword or at
    // target, whichever comes first. Only tick advances past completion.
    void advanceKick(uint64_t target)
    {
        auto &kick = v.m_xgkick;
        if (kick.copiedBytes == 0 && v.m_cycle < target)
            v.advanceOneCycle();
        if (!kick.active || v.m_cycle >= target)
            return;

        const uint64_t remaining = (kick.totalBytes - kick.copiedBytes) / 16u;
        const uint64_t cycles = std::min(target - v.m_cycle, 2 * remaining - kick.cycleCredit - 1);
        const uint64_t credit = cycles + kick.cycleCredit;
        uint32_t bytes = static_cast<uint32_t>(credit / 2) * 16u;
        kick.cycleCredit = static_cast<uint32_t>(credit & 1u);
        while (bytes)
        {
            const uint32_t source = (kick.sourceAddress + kick.copiedBytes) & 0x3fffu;
            const uint32_t count = std::min(bytes, 0x4000u - source);
            std::memcpy(kick.packet.data() + kick.copiedBytes, data + source, count);
            kick.copiedBytes += count;
            bytes -= count;
        }
        advanceClock(v.m_cycle + cycles);
        if (v.m_cycle < target)
            v.advanceOneCycle();
    }

    PS2X_VU_FORCEINLINE void advanceClock(uint64_t target)
    {
        while (v.m_schedule.next <= target)
        {
            v.m_cycle = std::max(v.m_cycle, v.m_schedule.next);
            v.commitReadyPipelines<true>();
        }
        s.cycles = v.m_cycle = target;
    }

    PS2X_VU_FORCEINLINE void tick(uint64_t target)
    {
        if (v.m_xgkick.active || v.m_schedule.next <= target)
            tickScheduled(target);
        else
            s.cycles = v.m_cycle = target;
    }

    PS2X_VU_NOINLINE void tickScheduled(uint64_t target)
    {
        if (v.m_xgkick.active)
            advanceKick(target);
        advanceClock(target);
    }

    // Direct stores are emitted only after tick(issue). They are therefore visible to
    // the next PATH1 copy at issue + 1, exactly like queueStore followed by advanceOneCycle.
    uint8_t *address(int32_t base, int offset)
    {
        return data + ((static_cast<uint32_t>(base) + offset) & 0x3ffu) * 16u;
    }

    int32_t ilw(int32_t base, int offset, int lane)
    {
        int16_t value;
        std::memcpy(&value, address(base, offset) + 4 * lane, sizeof(value));
        return value;
    }

    // The live masks identify exactly the same first free slot as the reference
    // queues. A pair issues at most two VF writes, one VI write and two flag
    // writes (upper plus FCSET). At issue, tick has retired everything four
    // cycles old, so at most three earlier pairs can still occupy slots.
    // A compiled loop can publish its tail at the exit instead. The delay
    // then counts only the cycles left until the original deadline.
    static_assert(kFmacLatency == 4 && kMaxPendingVfWrites >= 8 &&
                  kMaxPendingViWrites >= 4 && kMaxFlagEntries >= 8);

    PS2X_VU_FORCEINLINE void pendingVf(uint8_t reg, uint8_t mask, __m128 value, uint64_t delay = kFmacLatency)
    {
        auto &write = v.m_vfWritePipeline[lowestSetBit(~uint32_t{v.m_schedule.live[SlotVf]})];
        write.valid = true;
        write.readyCycle = v.m_cycle + delay;
        v.notePipelineSlot(SlotVf, v.m_vfWritePipeline, write);
        v.m_schedule.dirtyVfRows |= 1u << reg;
        write.sequence = ++v.m_nextWriteSequence;
        write.reg = reg;
        write.laneMask = mask;
        _mm_storeu_ps(write.value.data(), value);
        for (unsigned c = 0; c < 4; ++c)
        {
            if (mask & laneForComponent(c))
            {
                v.m_vfLatestWrite[reg][c] = write.sequence;
                v.m_vfReady[reg][c] = write.readyCycle;
            }
        }
    }

    void pendingVi(uint8_t reg, int32_t value)
    {
        auto &write = v.m_viWritePipeline[lowestSetBit(~uint32_t{v.m_schedule.live[SlotVi]})];
        write.valid = true;
        write.readyCycle = v.m_cycle + kFmacLatency;
        v.notePipelineSlot(SlotVi, v.m_viWritePipeline, write);
        write.sequence = ++v.m_nextWriteSequence;
        write.reg = reg;
        write.value = value;
        v.m_viLatestWrite[reg] = write.sequence;
        v.m_viReady[reg] = write.readyCycle;
    }

    void pendingFlags(const AotFmac &flags, uint64_t delay = kFmacLatency)
    {
        // Retired entries are cleared by commitPipelineSlots. As in the
        // reference queue a paired FCSET can still inspect this entry.
        auto &entry = v.m_flagPipeline[lowestSetBit(~uint32_t{v.m_schedule.live[SlotFlag]})];
        entry.valid = true;
        entry.readyCycle = v.m_cycle + delay;
        v.notePipelineSlot(SlotFlag, v.m_flagPipeline, entry);
        entry.mac = flags.mac;
        entry.status = flags.current;
        entry.extraSticky = flags.sticky;
        entry.writesMac = true;
        entry.writesStatus = true;
    }

    void divide(float numerator, float denominator)
    {
        if (PS2X_AOT_EXACT)
        {
            const ps2x_exact::Scalar q = ps2x_exact::div(std::bit_cast<uint32_t>(numerator), std::bit_cast<uint32_t>(denominator));
            v.queueQ(std::bit_cast<float>(q.bits), 7, (q.flags & ps2x_exact::kInvalid) ? 0x10u : (q.flags & ps2x_exact::kDivideByZero) ? 0x20u : 0u);
            return;
        }
        const float x = vuNormalizeOperand(numerator), y = vuNormalizeOperand(denominator);
        if (y == 0.0f)
        {
            const float maximum = std::numeric_limits<float>::max();
            v.queueQ(std::signbit(x) != std::signbit(y) ? -maximum : maximum, 7, x == 0.0f ? 0x10u : 0x20u);
        }
        else
            v.queueQ(x / y, 7, 0u);
    }

    // Same result, saturation and I/D flags as RSQRT in execLower.
    void reciprocalRoot(float numerator, float radicand)
    {
        const float x = vuNormalizeOperand(numerator), y = vuNormalizeOperand(radicand);
        const float root = std::sqrt(std::fabs(y));
        if (PS2X_AOT_EXACT)
            v.queueQ(std::bit_cast<float>(ps2x_exact::rsqrt(std::bit_cast<uint32_t>(numerator), std::bit_cast<uint32_t>(radicand)).bits), 13,
                     y == 0.0f ? (x == 0.0f ? 0x10u : 0x20u) : y < 0.0f ? 0x10u : 0u);
        else if (root == 0.0f)
        {
            const float maximum = std::numeric_limits<float>::max();
            v.queueQ(std::signbit(x) ? -maximum : maximum, 13, x == 0.0f ? 0x10u : 0x20u);
        }
        else
            v.queueQ(x / root, 13, y < 0.0f ? 0x10u : 0u);
    }

    void squareRoot(float value)
    {
        const float x = vuNormalizeOperand(value);
        v.queueQ(PS2X_AOT_EXACT ? std::bit_cast<float>(ps2x_exact::sqrt(std::bit_cast<uint32_t>(value) & 0x7FFFFFFFu).bits) : std::sqrt(std::fabs(x)), 7, x < 0.0f ? 0x10u : 0u);
    }

    void reciprocalLength(const float *value)
    {
        if (PS2X_AOT_EXACT)
        {
            uint32_t xyz[4];
            std::memcpy(xyz, value, sizeof(xyz));
            v.queueP(std::bit_cast<float>(ps2x_exact::efu::erleng(xyz)), 24);
            return;
        }
        const float x = vuNormalizeOperand(value[0]), y = vuNormalizeOperand(value[1]), z = vuNormalizeOperand(value[2]);
        const float length = std::sqrt(x * x + y * y + z * z);
        v.queueP(length != 0.0f ? 1.0f / length : length, 24);
    }

    // Same shift register step as RNEXT in execLower. Returns the new R in every lane.
    __m128 nextRandom()
    {
        const uint32_t x = (s.r >> 4) & 1u, y = (s.r >> 22) & 1u;
        s.r = (((s.r << 1) ^ x ^ y) & 0x007fffffu) | 0x3f800000u;
        return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(s.r)));
    }

    // Never batch past a malformed GIF tag. The first qword cannot change between this
    // check and the first copy (XGKICK has no paired LSU). Longer tag chains use run().
    bool singleTag(uint32_t qword)
    {
        uint64_t tag;
        std::memcpy(&tag, address(qword, 0), sizeof(tag));
        if (!(tag & 0x8000u))
            return false;
        const unsigned format = (tag >> 58) & 3u;
        const unsigned regs = (tag >> 60) ? static_cast<unsigned>(tag >> 60) : 16u;
        const unsigned count = tag & 0x7fffu;
        const unsigned words = format == 0 ? count * regs : format == 1 ? (count * regs + 1) / 2 : count;
        return words < XgkickPipeline::kBufferSize / 16;
    }

#include "ae3_vu1_aot.inc"
};

const auto PS2X_AOT_NAME(runAot) = [&]() -> bool {
    const bool vu0 = m_unit == Unit::VU0;
    if (!vu0 && (!aot || codeSize != 0x4000 || dataSize != 0x4000 || maxCycles < 65536u))
        return false;
    if (!vuCode || !vuData || m_state.dBitEnabled || m_state.tBitEnabled || m_state.vi[0] != 0)
        return false;
    static const bool trace = std::getenv("PS2X_VU1_PC_LOG") || std::getenv("PS2X_VU1_EXEC_TRACE") ||
                              std::getenv("PS2X_VU1_STORE_WATCH") || std::getenv("PS2X_VU1_KICK_DEBUG") ||
                              std::getenv("PS2X_VU1_BLOCKS_DUMP");
    if (trace || g_vu1BlockStats.enabled || g_vu1OpStats.enabled)
        return false;
    unsigned image;
    if (vu0)
    {
#if defined(PS2X_HAS_VU0_AOT)
        if (!vu0AotRequested() || codeSize != 4096 || dataSize != 4096 || maxCycles < 4096u ||
            !memory || vuCode != memory->getVU0Code())
            return false;
        image = PS2X_AOT_NAME(Vu1AotKernel)::identifyVu0(vuCode);
#else
        return false;
#endif
    }
    else
    {
        const bool replay = memory == nullptr && vuCode == g_vu1ReplayCode;
        if (!replay && (!memory || vuCode != memory->getVU1Code()))
            return false;

        // A fresh interpreter has an invalid decode cache. Reuse its upload invalidation and
        // epoch so allocator reuse cannot resurrect an old image or another interpreter's code.
        static thread_local uint64_t matchedEpoch = ~0ull;
        static thread_local const VU1Interpreter *matchedOwner = nullptr;
        static thread_local unsigned cachedImage = 0;
        const uint64_t generation = replay ? g_vu1ReplayGeneration : memory->getVU1CodeGeneration();
        if (m_decodeEpoch == 0 || m_cachedVuCode != vuCode || m_cachedCodeSize != codeSize ||
            m_cachedMemory != memory || m_cachedCodeGeneration != generation)
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        if (matchedOwner != this || matchedEpoch != m_decodeEpoch)
        {
            cachedImage = PS2X_AOT_NAME(Vu1AotKernel)::identify(vuCode);
            matchedOwner = this;
            matchedEpoch = m_decodeEpoch;
        }
        image = cachedImage;
    }
    int block = PS2X_AOT_NAME(Vu1AotKernel)::entry(image, m_state.pc);
    if (block < 0)
        return false;

    const int rounding = std::fegetround();
    if (rounding == -1 || std::fesetround(FE_TOWARDZERO) != 0)
        return false;
    const RestoreVuRounding restoreRounding(rounding, PS2X_AOT_EXACT != 0);
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;
    ++vu1AotStats.entered;
    PS2X_AOT_NAME(Vu1AotKernel) kernel{*this, m_state, vuData, m_cycle + maxCycles};
    commitReadyPipelines();
    static const unsigned forceAfter = [] {
        const char *value = std::getenv("PS2X_VU1_AOT_EXIT");
        return value ? static_cast<unsigned>(std::strtoul(value, nullptr, 10)) : 0u;
    }();
    unsigned count = 0;
    kernel.singleStep = forceAfter != 0;
    while (block >= 0 && !m_stopRequested)
    {
        if (forceAfter && count == forceAfter)
        {
            ++vu1AotStats.forced;
            break;
        }
        block = kernel.step(block);
        ++count;
    }
    const bool ended = block == -2;
    if (ended)
    {
        ++vu1AotStats.finished;
        // The E-bit drain has no more stores or issue budget. Publish PATH1
        // on its own completion cycle before draining any later register writes.
        if (m_xgkick.active)
            kernel.advanceKick(std::numeric_limits<uint64_t>::max());
        // With PATH1 drained and eager execution disabled, only scheduled
        // register and flag deadlines can keep this program pending.
        while (m_schedule.next != std::numeric_limits<uint64_t>::max())
            kernel.advanceClock(m_schedule.next);
        m_state.ebit = false;
        m_state.cycles = m_cycle;
    }
    else
        maxCycles = static_cast<uint32_t>(kernel.limit - m_cycle);
    return ended;
};

#undef PS2X_AOT_NAME
#undef aotFmac
#undef aotMax
#undef aotMin
#undef aotAbs
#undef aotImmediate
