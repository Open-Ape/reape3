// Included by ps2_vu1_core.cpp after the reference SSE2 FMAC and pipeline helpers.
// The optional generated VU0/VU1 include is private to the build that supplied the microprogram images.
#pragma once

namespace
{
    struct Vu1AotStats
    {
        uint64_t entered = 0, finished = 0, blocks = 0, pairs = 0, forced = 0;
    };
    thread_local Vu1AotStats vu1AotStats;
    thread_local bool vu1AotReplay = false;

    // Process totals across the EE and deferred VIF1 worker. Hash only for reporting,
    // never to authorize execution. The generated dispatcher compares every byte.
    struct Vu1AotCoverage
    {
        struct Row
        {
            uint64_t image;
            uint32_t entry;
            uint64_t calls = 0, entered = 0, finished = 0, cycles = 0, finishedCycles = 0;
            // Where the kernel handed an entered call back to the interpreter: pc, calls, interpreter cycles.
            struct Exit
            {
                uint32_t pc;
                uint64_t calls = 0, cycles = 0;
            };
            std::vector<Exit> exits;
        };
        std::mutex mutex;
        std::vector<Row> rows;

        static uint64_t imageHash(const uint8_t *code, uint32_t size, uint64_t decodeEpoch)
        {
            static thread_local uint64_t epoch = ~0ull, hash = 0;
            static thread_local const uint8_t *lastCode = nullptr;
            if (!decodeEpoch || lastCode != code || epoch != decodeEpoch)
            {
                hash = fnv1a(code, size);
                epoch = decodeEpoch;
                lastCode = decodeEpoch ? code : nullptr;
            }
            return hash;
        }

        void record(uint64_t hash, uint32_t pc, uint64_t cycles, bool entered, bool finished,
                    uint32_t exitPc = 0, uint64_t exitCycles = 0)
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = std::find_if(rows.begin(), rows.end(), [&](const Row &row) {
                return row.image == hash && row.entry == pc;
            });
            Row &row = it == rows.end() ? rows.emplace_back(Row{hash, pc}) : *it;
            ++row.calls;
            row.entered += entered;
            row.finished += finished;
            row.cycles += cycles;
            row.finishedCycles += finished ? cycles : 0;
            if (entered && !finished)
            {
                auto at = std::find_if(row.exits.begin(), row.exits.end(), [&](const Row::Exit &e) { return e.pc == exitPc; });
                Row::Exit &e = at == row.exits.end() ? row.exits.emplace_back(Row::Exit{exitPc}) : *at;
                ++e.calls;
                e.cycles += exitCycles;
            }
        }

        void report()
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (const Row &r : rows)
            {
                std::fprintf(stderr, "[vu1-coverage] image=%016llx entry=0x%x calls=%llu entered=%llu "
                             "finished=%llu fallback=%llu partial=%llu cycles=%llu finishedCycles=%llu\n",
                             static_cast<unsigned long long>(r.image), r.entry,
                             static_cast<unsigned long long>(r.calls), static_cast<unsigned long long>(r.entered),
                             static_cast<unsigned long long>(r.finished), static_cast<unsigned long long>(r.calls - r.finished),
                             static_cast<unsigned long long>(r.entered - r.finished), static_cast<unsigned long long>(r.cycles),
                             static_cast<unsigned long long>(r.finishedCycles));
                for (const Row::Exit &e : r.exits)
                    std::fprintf(stderr, "[vu1-coverage]   image=%016llx entry=0x%x exit pc=0x%x calls=%llu interpreterCycles=%llu\n",
                                 static_cast<unsigned long long>(r.image), r.entry, e.pc,
                                 static_cast<unsigned long long>(e.calls), static_cast<unsigned long long>(e.cycles));
            }
        }
    };

    Vu1AotCoverage &vu1AotCoverage()
    {
        static Vu1AotCoverage coverage;
        return coverage;
    }

    bool vu1AotReportRequested()
    {
        static const bool enabled = [] {
            const char *value = std::getenv("PS2X_VU1_AOT_REPORT");
            return value && std::strcmp(value, "1") == 0;
        }();
        return enabled;
    }

    bool vu0AotRequested()
    {
        static const bool enabled = [] {
            const char *flag = std::getenv("PS2X_VU0_AOT");
            return flag && std::strcmp(flag, "1") == 0;
        }();
        return enabled;
    }

    bool vu1AotRequested()
    {
        if (g_vu1Eager.replayOverride)
            return vu1AotReplay;
        static const bool enabled = [] {
            const char *value = std::getenv("PS2X_VU1_AOT");
            return value && std::strcmp(value, "1") == 0;
        }();
        return enabled;
    }
}

#if defined(_MSC_VER) && defined(_M_X64) && __has_include("ae3_vu1_aot.inc")
#define PS2X_HAS_VU1_AOT 1
#pragma float_control(precise, on, push)
#pragma fp_contract(off)
namespace
{
    // Single precision produces the value. Classify the unrounded expression
    // for flags and clamping, including the MADD/MSUB product. Never fuse the two.
    struct AotFmac
    {
        __m128 value;
        uint32_t mac;
        uint32_t current;
        uint32_t sticky;
    };

    inline uint32_t aotConditions(FmacExactMasks m, uint32_t lanes)
    {
        return (((m.zero | m.under) & lanes) != 0u) |
               (((m.sign & lanes) != 0u) << 1) |
               (((m.under & lanes) != 0u) << 2) |
               (((m.over & lanes) != 0u) << 3);
    }

    inline __m128i aotHighWords(FmacLanesPd exact)
    {
        return _mm_castps_si128(_mm_shuffle_ps(_mm_castpd_ps(exact.lo), _mm_castpd_ps(exact.hi),
                                               _MM_SHUFFLE(3, 1, 3, 1)));
    }

    constexpr int aotHighWord(double x)
    {
        return static_cast<int>(std::bit_cast<uint64_t>(x) >> 32);
    }

    // The smallest nonzero product of two normalized inputs is 2^-252.
    // Products, sums and differences are multiples of that unit, including
    // after cancellation. High words therefore suffice for sign, zero and
    // the power-of-two underflow threshold. FLT_MAX also has low bits.
    inline FmacExactMasks aotMasks(FmacLanesPd exact)
    {
        const __m128i high = aotHighWords(exact);
        const __m128i magnitude = _mm_and_si128(high, _mm_set1_epi32(INT32_MAX));
        constexpr int minimum = aotHighWord(std::numeric_limits<float>::min());
        constexpr int maximum = aotHighWord(std::numeric_limits<float>::max());
        const auto mask = [](__m128i bits) { return static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(bits))); };
        // Defer the rare range near overflow to the full classifier.
        if (mask(_mm_cmpgt_epi32(magnitude, _mm_set1_epi32(maximum - 1))))
            return fmacExactMasks(exact);
        const auto zero = mask(_mm_cmpeq_epi32(magnitude, _mm_setzero_si128()));
        const auto small = mask(_mm_cmpgt_epi32(_mm_set1_epi32(minimum), magnitude));
        return {static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(high))), zero, 0u, small & ~zero};
    }

    inline uint32_t aotMac(FmacExactMasks m, unsigned dest)
    {
        constexpr uint8_t reverse[] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        return (reverse[m.zero | m.under] | (reverse[m.sign] << 4) | (reverse[m.under] << 8) |
                (reverse[m.over] << 12)) & (dest * 0x1111u);
    }

    template<FmacExactForm Form, unsigned Dest, bool WriteMac>
    PS2X_VU_NOINLINE AotFmac __vectorcall aotFmacWide(__m128 left, __m128 right, __m128 acc, __m128 value)
    {
        using F = FmacExactForm;
        const FmacLanesPd x = fmacWiden(left), y = fmacWiden(right);
        const uint32_t lanes = fmacDestLanes(Dest);
        uint32_t productFlags = 0;
        FmacLanesPd exact;
        if constexpr (Form == F::Add)
            exact = {_mm_add_pd(x.lo, y.lo), _mm_add_pd(x.hi, y.hi)};
        else if constexpr (Form == F::Sub)
            exact = {_mm_sub_pd(x.lo, y.lo), _mm_sub_pd(x.hi, y.hi)};
        else
        {
            exact = fmacMul(x, y);
            if constexpr (Form == F::MAdd || Form == F::MSub)
            {
                productFlags = aotConditions(aotMasks(exact), lanes);
                const FmacLanesPd z = fmacWiden(acc);
                if constexpr (Form == F::MAdd)
                    exact = {_mm_add_pd(z.lo, exact.lo), _mm_add_pd(z.hi, exact.hi)};
                else
                    exact = {_mm_sub_pd(z.lo, exact.lo), _mm_sub_pd(z.hi, exact.hi)};
            }
        }
        const FmacExactMasks m = aotMasks(exact);
        const uint32_t zero = m.zero | m.under;
        const uint32_t mac = WriteMac ? aotMac(m, Dest) : 0u;
        if ((zero | m.over) & lanes)
        {
            const __m128i bits = aotHighWords(exact);
            const __m128i sign = _mm_and_si128(bits, _mm_set1_epi32(INT32_MIN));
            constexpr int minimum = aotHighWord(std::numeric_limits<float>::min());
            const __m128i magnitude = _mm_and_si128(bits, _mm_set1_epi32(INT32_MAX));
            const __m128i small = _mm_cmpgt_epi32(_mm_set1_epi32(minimum), magnitude);
            __m128i result = _mm_or_si128(_mm_and_si128(small, sign), _mm_andnot_si128(small, _mm_castps_si128(value)));
            if (m.over & lanes)
            {
                const __m128i lanesByBit = _mm_set_epi32(8, 4, 2, 1);
                const __m128i select = _mm_cmpeq_epi32(_mm_and_si128(_mm_set1_epi32(m.over), lanesByBit), lanesByBit);
                const __m128i limit = _mm_or_si128(sign, _mm_set1_epi32(0x7f7fffff));
                result = _mm_or_si128(_mm_and_si128(select, limit), _mm_andnot_si128(select, result));
            }
            value = _mm_castsi128_ps(result);
        }
        return {value, mac, aotConditions(m, lanes), productFlags};
    }

    // With normalized inputs of zero or magnitude in [2^-32, 2^32), each
    // nonzero input is a multiple of 2^-55. Products and sums are multiples
    // of 2^-110 and below 2^65 in magnitude. Neither range flag can fire.
    inline __m128 aotOutsideRange(__m128 x)
    {
        // Test raw bits before doing any floating-point work. This catches
        // denormals even with DAZ enabled, and both infinities and NaNs.
        const auto magnitude = _mm_and_si128(_mm_castps_si128(x), _mm_set1_epi32(INT32_MAX));
        const auto tiny = _mm_cmplt_epi32(magnitude, _mm_set1_epi32(std::bit_cast<int>(0x1p-32f)));
        const auto large = _mm_cmpgt_epi32(magnitude, _mm_set1_epi32(std::bit_cast<int>(0x1p32f) - 1));
        const auto zero = _mm_cmpeq_epi32(magnitude, _mm_setzero_si128());
        return _mm_castsi128_ps(_mm_or_si128(large, _mm_andnot_si128(zero, tiny)));
    }

    inline uint32_t aotExactConditions(const ps2x_exact::Flags &f, uint32_t lanes)
    {
        return ((f.zero & lanes) != 0u) | (((f.sign & lanes) != 0u) << 1) | (((f.under & lanes) != 0u) << 2) | (((f.over & lanes) != 0u) << 3);
    }

    template<FmacExactForm Form>
    inline constexpr bool aotAccumulates = Form == FmacExactForm::MAdd || Form == FmacExactForm::MSub;

    // The console's arithmetic. aotFmacComplete does the rare cases: a result or a product that is too small or too large,
    // exponent 255, and products whose last bit needs the whole multiplier.
    template<FmacExactForm Form, unsigned Dest, bool WriteMac>
    PS2X_VU_NOINLINE AotFmac __vectorcall aotFmacComplete(__m128 left, __m128 right, const float *acc)
    {
        using F = FmacExactForm;
        const uint32_t lanes = fmacDestLanes(Dest);
        ps2x_exact::Flags f, product = {};
        __m128 value;
        if constexpr (Form == F::Add)
            value = ps2x_exact::add_complete(left, right, f);
        else if constexpr (Form == F::Sub)
            value = ps2x_exact::add_complete(left, _mm_xor_ps(right, _mm_set1_ps(-0.0f)), f);
        else if constexpr (aotAccumulates<Form>)
            value = ps2x_exact::madd_complete(_mm_loadu_ps(acc), left, right, Form == F::MSub ? _mm_set1_ps(-0.0f) : _mm_setzero_ps(), f, &product);
        else
            value = ps2x_exact::mul_complete(left, right, f);
        return {value, WriteMac ? aotMac({f.sign, f.zero, f.over, f.under}, Dest) : 0u, aotExactConditions(f, lanes), aotExactConditions(product, lanes)};
    }

    inline constexpr uint8_t kAotReverse[] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};

    template<FmacExactForm Form, unsigned Dest, bool WriteMac = true>
    PS2X_VU_NOINLINE AotFmac __vectorcall aotFmacExact(__m128 left, __m128 right, const float *acc)
    {
        using F = FmacExactForm;
        constexpr uint32_t lanes = ((Dest >> 3) & 1u) | ((Dest >> 1) & 2u) | ((Dest << 1) & 4u) | ((Dest << 3) & 8u);
        // Zero and sign of the used lanes as the two low condition bits.
        const auto conditions = [](uint32_t zero, uint32_t sign) { return ((zero & lanes) + 15u) >> 4 | ((((sign & lanes) + 15u) >> 3) & 2u); };
#if defined(__clang__)
        // Clang also makes copies of functions that are not inlined for operands it knows, and calculates with those as if MXCSR had its
        // ordinary setting. Hiding them takes no instruction.
        left = ps2x_exact::detail::hidden(left);
        right = ps2x_exact::detail::hidden(right);
#endif
        __m128 value;
        __m128i isZero;
        uint32_t productFlags = 0u;
        if constexpr (Form == F::Add || Form == F::Sub)
        {
            if (!ps2x_exact::try_add<lanes>(left, Form == F::Sub ? _mm_xor_ps(right, _mm_set1_ps(-0.0f)) : right, value, isZero))
                return aotFmacComplete<Form, Dest, WriteMac>(left, right, acc);
        }
        else
        {
            if (!ps2x_exact::try_mul<lanes>(left, right, value, isZero))
                return aotFmacComplete<Form, Dest, WriteMac>(left, right, acc);
            if constexpr (aotAccumulates<Form>)
            {
                productFlags = conditions(static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(isZero))), static_cast<uint32_t>(_mm_movemask_ps(value)));
                __m128 sum;
                if (!ps2x_exact::try_add<lanes>(_mm_loadu_ps(acc), Form == F::MSub ? _mm_xor_ps(value, _mm_set1_ps(-0.0f)) : value, sum, isZero))
                    return aotFmacComplete<Form, Dest, WriteMac>(left, right, acc);
                value = sum;
            }
        }
        const uint32_t zero = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(isZero))), sign = static_cast<uint32_t>(_mm_movemask_ps(value));
        return {value, WriteMac ? (kAotReverse[zero] | kAotReverse[sign] << 4) & (Dest * 0x11u) : 0u, conditions(zero, sign), productFlags};
    }

#if defined(__clang__)
#define PS2X_VU_AOT_FMAC inline // the profile decides where a copy is worth it
#else
#define PS2X_VU_AOT_FMAC PS2X_VU_NOINLINE
#endif
    template<FmacExactForm Form, unsigned Dest, bool WriteMac = true>
    PS2X_VU_AOT_FMAC AotFmac __vectorcall aotFmac(__m128 left, __m128 right, const float *acc)
    {
        using F = FmacExactForm;
        const uint32_t lanes = fmacDestLanes(Dest);
        auto outside = _mm_or_ps(aotOutsideRange(left), aotOutsideRange(right));
        constexpr bool accumulate = Form == F::MAdd || Form == F::MSub;
        __m128 a = _mm_setzero_ps();
        if constexpr (accumulate)
        {
            a = _mm_loadu_ps(acc);
            outside = _mm_or_ps(outside, aotOutsideRange(a));
        }
        // Inside the fast range normalization is the identity, including -0.
        if (_mm_movemask_ps(outside))
        {
            left = vuNormalizeOperands4ps(left);
            right = vuNormalizeOperands4ps(right);
            if constexpr (accumulate)
                a = vuNormalizeOperands4ps(a);
        }
        __m128 value;
        uint32_t productFlags = 0;
        if constexpr (Form == F::Add)
            value = _mm_add_ps(left, right);
        else if constexpr (Form == F::Sub)
            value = _mm_sub_ps(left, right);
        else
        {
            value = _mm_mul_ps(left, right);
            if constexpr (accumulate)
            {
                const auto zero = _mm_cmpeq_ps(value, _mm_setzero_ps());
                const auto negative = static_cast<uint32_t>(_mm_movemask_ps(value));
                value = Form == F::MAdd ? _mm_add_ps(a, value) : _mm_sub_ps(a, value);
                // Rounding the product toward zero cannot cross a representable
                // accumulator. It can land exactly on it. Recheck cancellation
                // against the unrounded product, including the sign of zero.
                const auto cancel = _mm_andnot_ps(zero, _mm_cmpeq_ps(value, _mm_setzero_ps()));
                outside = _mm_or_ps(outside, cancel);
                productFlags = aotConditions({negative, static_cast<uint32_t>(_mm_movemask_ps(zero)), 0u, 0u}, lanes);
            }
        }
        if (_mm_movemask_ps(outside))
            return aotFmacWide<Form, Dest, WriteMac>(left, right, a, value);

        const auto sign = static_cast<uint32_t>(_mm_movemask_ps(value));
        const auto zero = static_cast<uint32_t>(_mm_movemask_ps(_mm_cmpeq_ps(value, _mm_setzero_ps())));
        const FmacExactMasks masks{sign, zero, 0u, 0u};
        return {value, WriteMac ? aotMac(masks, Dest) : 0u, aotConditions(masks, lanes), productFlags};
    }

    inline __m128 aotOperand(const float *vf)
    {
        return vuNormalizeOperands4ps(_mm_loadu_ps(vf));
    }

    // Minimum, maximum, absolute value and immediate operands: on the console all bits count and stay.
    template<bool Exact>
    inline __m128 aotMaxOf(__m128 x, __m128 y)
    {
        return Exact ? ps2x_exact::maximum(x, y) : _mm_max_ps(vuNormalizeOperands4ps(x), vuNormalizeOperands4ps(y));
    }
    template<bool Exact>
    inline __m128 aotMinOf(__m128 x, __m128 y)
    {
        return Exact ? ps2x_exact::minimum(x, y) : _mm_min_ps(vuNormalizeOperands4ps(x), vuNormalizeOperands4ps(y));
    }
    template<bool Exact>
    inline __m128 aotAbsOf(__m128 x)
    {
        return _mm_andnot_ps(_mm_set1_ps(-0.0f), Exact ? x : vuNormalizeOperands4ps(x));
    }
    template<bool Exact>
    inline float aotImmediateOf(uint32_t bits)
    {
        const float value = std::bit_cast<float>(bits);
        return Exact ? value : vuNormalizeOperand(value);
    }

    template<int Lane>
    inline __m128 aotBroadcast(__m128 value)
    {
        return _mm_shuffle_ps(value, value, _MM_SHUFFLE(Lane, Lane, Lane, Lane));
    }

    template<unsigned Mask>
    inline void aotWrite(float *dst, __m128 value)
    {
        if constexpr (Mask == 15)
            _mm_storeu_ps(dst, value);
        else
        {
            const __m128 select = _mm_castsi128_ps(_mm_set_epi32(-(int)(Mask & 1), -(int)((Mask >> 1) & 1),
                                                                  -(int)((Mask >> 2) & 1), -(int)(Mask >> 3)));
            _mm_storeu_ps(dst, _mm_or_ps(_mm_and_ps(select, value), _mm_andnot_ps(select, _mm_loadu_ps(dst))));
        }
    }

    inline __m128 aotFtoi(__m128 value, float scale)
    {
        // cvttps returns INT_MIN on either overflow. Only positive saturation needs a correction.
        const __m128 scaled = _mm_mul_ps(value, _mm_set1_ps(scale));
        const __m128i positiveOverflow = _mm_castps_si128(_mm_cmpge_ps(scaled, _mm_set1_ps(2147483648.0f)));
        return _mm_castsi128_ps(_mm_xor_si128(_mm_cvttps_epi32(scaled), positiveOverflow));
    }

    inline void aotCommitFlags(VU1State &s, const AotFmac &f)
    {
        s.mac = f.mac;
        s.status = (s.status & 0xff0u) | f.current | ((f.current | f.sticky) << 6);
    }

    inline uint32_t aotClip(const float *vs, float w)
    {
        const uint32_t bits = std::bit_cast<uint32_t>(w);
        const int32_t limit = (bits & 0x7f800000u) ? (bits & 0x7fffffffu) : 0x007fffffu;
        uint32_t clip = 0u;
        for (int c = 0; c < 3; ++c)
        {
            const int32_t x = std::bit_cast<int32_t>(vs[c]);
            clip |= (x > limit) << (2 * c);
            clip |= ((x ^ INT32_MIN) > limit) << (2 * c + 1);
        }
        return clip;
    }
}
#pragma float_control(pop)
#else
#define PS2X_HAS_VU1_AOT 0
#endif
