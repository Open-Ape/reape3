#include "MiniTest.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/types.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2_runtime_macros.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

using namespace ps2recomp;

namespace
{
    constexpr uint32_t kPlusMax = 0x7FFFFFFFu;
    constexpr uint32_t kMinusMax = 0xFFFFFFFFu;
    // 2^128: the host's +Inf pattern, an ordinary number on the PS2.
    constexpr uint32_t kTwoPow128 = 0x7F800000u;

    uint32_t bitsOf(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, sizeof(b));
        return b;
    }

    float floatOf(uint32_t b)
    {
        float f;
        std::memcpy(&f, &b, sizeof(f));
        return f;
    }

    Instruction makeCop1S(uint32_t function, uint8_t fd, uint8_t fs, uint8_t ft)
    {
        Instruction inst{};
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_S;
        inst.rt = ft;
        inst.rd = fs;
        inst.sa = fd;
        inst.function = function;
        return inst;
    }

    uint32_t laneBits(__m128 v, int lane)
    {
        float lanes[4];
        _mm_storeu_ps(lanes, v);
        return bitsOf(lanes[lane]);
    }

    struct HardwareVector
    {
        const char *op;
        uint32_t fs;
        uint32_t ft;
        uint32_t result;
        // What the ordinary form does with the row. The exact form (PS2X_EE_EXACT) has to match every one.
        // 0: must match exactly.
        // 1: the hardware does not round to nearest (ADD.S and MUL.S drop the low bits, the divide unit has its
        //    own rule); rounding is not emulated, so the row differs in the last mantissa bit.
        // 2: an ADD.S/SUB.S/MUL.S operand has exponent 0 and a non-zero mantissa. The hardware reads it as
        //    zero; the fast path does not look for it. Not checked.
        int known;
    };

    const HardwareVector kHardwareVectors[] = {
#include "ps2_float_hw_vectors.inc"
    };

    uint32_t runHardwareOp(const HardwareVector &v)
    {
        const float fs = floatOf(v.fs);
        const float ft = floatOf(v.ft);
        const std::string op = v.op;
        if (op == "add")
            return bitsOf(FPU_ADD_S(fs, ft));
        if (op == "sub")
            return bitsOf(FPU_SUB_S(fs, ft));
        if (op == "mul")
            return bitsOf(FPU_MUL_S(fs, ft));
        if (op == "div")
            return bitsOf(FPU_DIV_S(fs, ft));
        if (op == "sqrt")
            return bitsOf(FPU_SQRT_S(fs));
        return bitsOf(FPU_RSQRT_S(fs, ft));
    }

    std::string describe(const HardwareVector &v, uint32_t got)
    {
        char text[160];
        std::snprintf(text, sizeof(text), "%s %08x, %08x: PS2 gives %08x, got %08x", v.op, v.fs, v.ft, v.result, got);
        return text;
    }
}

void register_ps2_float_semantics_tests()
{
    MiniTest::Case("PS2FloatSemantics", [](TestCase &tc)
    {
        tc.Run("FPU results match the PS2 hardware results from ps2autotests", [](TestCase &t)
        {
            for (const HardwareVector &v : kHardwareVectors)
            {
                const int known = PS2X_EE_EXACT ? 0 : v.known;
                if (known == 2)
                    continue;
                const uint32_t got = runHardwareOp(v);
                if (known == 1)
                {
                    const uint32_t distance = got > v.result ? got - v.result : v.result - got;
                    t.IsTrue(distance == 1u, describe(v, got));
                }
                else
                {
                    t.Equals(got, v.result, describe(v, got));
                }
            }
        });

        tc.Run("FPU compares order values by sign and magnitude (ps2_fcmp_key)", [](TestCase &t)
        {
            const uint32_t finite[] = {0x3F800000u, 0xBF800000u, 0x00800000u, 0x80800000u, 0x7F7FFFFFu,
                                       0xFF7FFFFFu, 0x7F800000u, 0xFF800000u, 0x42F60000u, 0xC2F60000u};
            const uint32_t zeros[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00400000u};
            for (uint32_t b : finite)
            {
                if (b != kPlusMax)
                    t.IsTrue(ps2_fcmp_key(floatOf(kPlusMax)) > ps2_fcmp_key(floatOf(b)), "0x7FFFFFFF above value");
                t.IsTrue(ps2_fcmp_key(floatOf(kMinusMax)) < ps2_fcmp_key(floatOf(b)), "0xFFFFFFFF below value");
            }
            for (uint32_t z : zeros)
            {
                t.Equals(ps2_fcmp_key(floatOf(z)), static_cast<int64_t>(0), "exponent 0 compares as zero");
                t.IsTrue(FPU_C_EQ_S(floatOf(z), 0.0f) && FPU_C_EQ_S(floatOf(z), -0.0f), "exponent 0 == 0 and == -0");
                t.IsTrue(!FPU_C_LT_S(floatOf(z), -0.0f) && FPU_C_LE_S(floatOf(z), -0.0f), "exponent 0 not below -0");
            }
            const float ordered[] = {-1.0e30f, -123.5f, -1.0f, -1.0e-30f, 0.0f, 1.0e-30f, 0.5f, 1.0f, 123.5f, 3.0e38f};
            for (float a : ordered)
                for (float b : ordered)
                {
                    t.Equals(FPU_C_LT_S(a, b), a < b ? 1 : 0, "LT matches float order");
                    t.Equals(FPU_C_LE_S(a, b), a <= b ? 1 : 0, "LE matches float order");
                    t.Equals(FPU_C_EQ_S(a, b), a == b ? 1 : 0, "EQ matches float order");
                }
            t.IsTrue(FPU_C_LT_S(floatOf(0x7F7FFFFFu), floatOf(kTwoPow128)), "FLT_MAX below 2^128");
            t.IsTrue(FPU_C_LT_S(floatOf(kTwoPow128), floatOf(kPlusMax)), "2^128 below 0x7FFFFFFF");
            t.IsTrue(FPU_C_EQ_S(floatOf(kPlusMax), floatOf(kPlusMax)), "0x7FFFFFFF equals itself");
            t.IsTrue(!FPU_C_UN_S(floatOf(kPlusMax), 1.0f), "no unordered compares on the PS2");
        });

        tc.Run("MIN.S/MAX.S, CVT.S.W and CTC1 follow the PS2 hardware rows", [](TestCase &t)
        {
            // ps2autotests cpu/ee_fpu rows that host std::max/min, nearest conversion and the old mask got wrong.
            t.Equals(bitsOf(FPU_MAX_S(floatOf(0x80000000u), 0.0f)), 0x00000000u, "max(-0, +0) is +0");
            t.Equals(bitsOf(FPU_MIN_S(0.0f, floatOf(0x80000000u))), 0x80000000u, "min(+0, -0) is -0");
            t.Equals(bitsOf(FPU_MAX_S(floatOf(kPlusMax), 1.0f)), kPlusMax, "max keeps 0x7FFFFFFF");
            t.Equals(bitsOf(FPU_MIN_S(floatOf(kPlusMax), 1.0f)), 0x3F800000u, "min drops 0x7FFFFFFF");
            t.Equals(bitsOf(FPU_MIN_S(floatOf(kMinusMax), -1.0f)), kMinusMax, "min keeps 0xFFFFFFFF");
            t.Equals(bitsOf(FPU_MAX_S(2.0f, 3.0f)), bitsOf(3.0f), "ordinary max");
            t.Equals(bitsOf(FPU_MIN_S(-2.0f, 3.0f)), bitsOf(-2.0f), "ordinary min");
            const uint32_t cvt[][2] = {{0x7FFFFFFFu, 0x4EFFFFFFu}, {0x4EFFFFFFu, 0x4E9DFFFFu}, {0x3FC147AEu, 0x4E7F051Eu},
                                       {0xBFC147AEu, 0xCE807D70u}, {0x3FFFFFFFu, 0x4E7FFFFFu}, {0x00000003u, 0x40400000u}};
            for (const auto &c : cvt)
                t.Equals(bitsOf(FPU_CVT_S_W(c[0])), c[1], "CVT.S.W rounds toward zero");
            const uint32_t fcr[][2] = {{0x3u, 0x01000001u}, {0x7Cu, 0x01000079u}, {0xF80u, 0x01000001u},
                                       {0x1F000u, 0x0101C001u}, {0x20000u, 0x01020001u}, {0x400000u, 0x01000001u},
                                       {0x800000u, 0x01800001u}, {0xFE000000u, 0x01000001u}, {0x1C0000u, 0x01000001u}};
            for (const auto &c : fcr)
                t.Equals(static_cast<uint32_t>(FPU_CTC1_FCR31(c[0])), c[1], "CTC1 FCR31 writable bits");
        });

        tc.Run("exponent 255 is an ordinary exponent, not Inf or NaN", [](TestCase &t)
        {
            const float twoPow128 = floatOf(kTwoPow128);
            t.Equals(bitsOf(FPU_ADD_S(twoPow128, 0.0f)), kTwoPow128, "2^128 + 0 should stay 2^128");
            t.Equals(bitsOf(FPU_MUL_S(twoPow128, 0.5f)), 0x7F000000u, "2^128 * 0.5 should be 2^127");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x7F000000u), 2.0f)), kTwoPow128, "2^127 * 2 should be 2^128, not saturated");
            t.Equals(bitsOf(FPU_ADD_S(floatOf(0x7F000000u), floatOf(0x7F000000u))), kTwoPow128, "2^127 + 2^127 should be 2^128");
            t.Equals(bitsOf(FPU_SUB_S(floatOf(0x7FC00000u), twoPow128)), 0x7F000000u, "1.5*2^128 - 2^128 should be 2^127");
            t.Equals(bitsOf(FPU_DIV_S(floatOf(0x7FC00000u), 3.0f)), 0x7F000000u, "1.5*2^128 / 3 should be 2^127");
            t.Equals(bitsOf(FPU_SQRT_S(twoPow128)), 0x5F800000u, "sqrt(2^128) should be 2^64");
        });

        tc.Run("FPU results saturate at 0x7FFFFFFF and flush below 2^-126", [](TestCase &t)
        {
            const float maxf = floatOf(kPlusMax);
            const float minf = floatOf(kMinusMax);
            t.Equals(bitsOf(FPU_ADD_S(maxf, maxf)), kPlusMax, "max + max should saturate to +max");
            t.Equals(bitsOf(FPU_ADD_S(minf, minf)), kMinusMax, "-max + -max should saturate to -max");
            t.Equals(bitsOf(FPU_SUB_S(maxf, minf)), kPlusMax, "max - (-max) should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, 2.0f)), kPlusMax, "max * 2 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(maxf, -2.0f)), kMinusMax, "max * -2 should saturate to -max");
            t.Equals(bitsOf(FPU_DIV_S(maxf, 0.5f)), kPlusMax, "max / 0.5 should saturate to +max");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00800000u), 0.5f)), 0x00000000u, "2^-126 * 0.5 should flush to +0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x80800000u), 0.5f)), 0x80000000u, "-2^-126 * 0.5 should flush to -0");
            t.Equals(bitsOf(FPU_MUL_S(floatOf(0x00000001u), 1.0f)), 0x00000000u, "a result with exponent 0 should flush to +0");
            t.Equals(bitsOf(FPU_ADD_S(1.0f, 2.0f)), bitsOf(3.0f), "ordinary addition should be unchanged");
            t.Equals(bitsOf(FPU_MUL_S(1.5f, 4.0f)), bitsOf(6.0f), "ordinary multiplication should be unchanged");
        });

        tc.Run("FPU DIV.S by zero gives +-max with the sign of fs xor ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_DIV_S(1.0f, 0.0f)), kPlusMax, "1/+0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, 0.0f)), kMinusMax, "-1/+0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, -0.0f)), kMinusMax, "1/-0 should be -max");
            t.Equals(bitsOf(FPU_DIV_S(-1.0f, -0.0f)), kPlusMax, "-1/-0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(0.0f, 0.0f)), kPlusMax, "0/0 should be +max");
            t.Equals(bitsOf(FPU_DIV_S(1.0f, floatOf(0x00000001u))), kPlusMax, "an exponent-0 divisor should count as zero");
            t.Equals(bitsOf(FPU_DIV_S(6.0f, 3.0f)), bitsOf(2.0f), "ordinary division should be unchanged");
        });

        tc.Run("FPU RSQRT.S computes fs / sqrt(|ft|) and takes the sign of fs alone on a zero ft", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_RSQRT_S(4.0f, 16.0f)), bitsOf(1.0f), "4 / sqrt(16) should be 1");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, 4.0f)), bitsOf(0.5f), "1 / sqrt(4) should be 0.5");
            t.Equals(bitsOf(FPU_RSQRT_S(1.0f, -4.0f)), bitsOf(0.5f), "the sign of the radicand should be ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, 0.0f)), kPlusMax, "x / sqrt(+0) should be +max");
            t.Equals(bitsOf(FPU_RSQRT_S(2.0f, -0.0f)), kPlusMax, "x / sqrt(-0) should be +max: the sign of ft is ignored");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, 0.0f)), kMinusMax, "-x / sqrt(+0) should be -max");
            t.Equals(bitsOf(FPU_RSQRT_S(-2.0f, -0.0f)), kMinusMax, "-x / sqrt(-0) should be -max");
        });

        tc.Run("FPU SQRT.S takes the square root of the magnitude", [](TestCase &t)
        {
            t.Equals(bitsOf(FPU_SQRT_S(16.0f)), bitsOf(4.0f), "sqrt(16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-16.0f)), bitsOf(4.0f), "sqrt(-16) should be 4");
            t.Equals(bitsOf(FPU_SQRT_S(-0.0f)), bitsOf(0.0f), "sqrt(-0) should be +0");
        });

        tc.Run("VU vector ADD/SUB/MUL follow the same rules in every lane", [](TestCase &t)
        {
            // _mm_set_ps lists lanes 3..0
            const __m128 a = _mm_set_ps(1.0f, floatOf(kTwoPow128), floatOf(kMinusMax), floatOf(kPlusMax));
            const __m128 b = _mm_set_ps(2.0f, 1.0f, floatOf(kMinusMax), floatOf(kPlusMax));

            const __m128 sum = PS2_VADD(a, b);
            t.Equals(laneBits(sum, 0), kPlusMax, "lane 0: max + max should saturate to +max");
            t.Equals(laneBits(sum, 1), kMinusMax, "lane 1: -max + -max should saturate to -max");
            t.Equals(laneBits(sum, 2), kTwoPow128, "lane 2: 2^128 + 1 should stay 2^128");
            t.Equals(laneBits(sum, 3), bitsOf(3.0f), "lane 3: 1 + 2 should be 3");

            const __m128 diff = PS2_VSUB(a, b);
            t.Equals(laneBits(diff, 0), bitsOf(0.0f), "lane 0: max - max should be 0");
            t.Equals(laneBits(diff, 2), kTwoPow128, "lane 2: 2^128 - 1 should stay 2^128");
            t.Equals(laneBits(diff, 3), bitsOf(-1.0f), "lane 3: 1 - 2 should be -1");

            const __m128 prod = PS2_VMUL(a, b);
            t.Equals(laneBits(prod, 0), kPlusMax, "lane 0: max * max should saturate to +max");
            t.Equals(laneBits(prod, 1), kPlusMax, "lane 1: -max * -max should saturate to +max");
            t.Equals(laneBits(prod, 2), kTwoPow128, "lane 2: 2^128 * 1 should stay 2^128");
            t.Equals(laneBits(prod, 3), bitsOf(2.0f), "lane 3: 1 * 2 should be 2");

            const __m128 tiny = _mm_set_ps(1.0f, floatOf(0x80800000u), floatOf(0x00800000u), 3.0f);
            const __m128 half = _mm_set1_ps(0.5f);
            const __m128 flushed = PS2_VMUL(tiny, half);
            t.Equals(laneBits(flushed, 0), bitsOf(1.5f), "lane 0: 3 * 0.5 should be 1.5");
            t.Equals(laneBits(flushed, 1), 0x00000000u, "lane 1: 2^-126 * 0.5 should flush to +0");
            t.Equals(laneBits(flushed, 2), 0x80000000u, "lane 2: -2^-126 * 0.5 should flush to -0");
            t.Equals(laneBits(flushed, 3), bitsOf(0.5f), "lane 3: 1 * 0.5 should be 0.5");
        });

        tc.Run("VCLIPw packs positive planes in even bits and keeps four results", [](TestCase &t)
        {
            const __m128 zero = _mm_setzero_ps();
            const __m128 inside = _mm_set_ps(42.0f, -3.0f, -2.0f, -1.0f);
            t.Equals(ps2_vclipw(0, inside, zero), 0x2Au, "negative distances clear the positive plane mask");
            const __m128 ft = _mm_set_ps(-2.0f, 0.0f, 0.0f, 0.0f);
            t.Equals(ps2_vclipw(0, _mm_set_ps(0, 2, -3, 4), ft), 0x09u, "+X and -Y exceed |w|, Z equals it");
            t.Equals(ps2_vclipw(0, _mm_set_ps(0, 3, 4, -2), ft), 0x14u, "+Y and +Z exceed |w|, X equals -|w|");
            t.Equals(ps2_vclipw(0xFC0123u, inside, zero), (0x123u << 6) | 0x2Au, "discard the oldest six bits");
            const __m128 edges = _mm_set_ps(0, floatOf(kMinusMax), floatOf(0x007FFFFFu), -0.0f);
            t.Equals(ps2_vclipw(0, edges, zero), 0x20u, "only the exponent 255 lane exceeds zero");

            CodeGenerator gen({}, {});
            const auto inst = R5900Decoder{}.decodeInstruction(0, 0x4BC209FFu, false);
            const std::string out = gen.translateInstruction(inst);
            t.IsTrue(out.find("ps2_vclipw(ctx->vu0_clip_flags, ctx->vu0_vf[1], ctx->vu0_vf[2])") != std::string::npos,
                     "VCLIPw must use the source vector and the second operand's W");
        });

        tc.Run("VU R register helpers keep R in [1, 2) and step the VU LFSR", [](TestCase &t)
        {
            const auto lane = [](__m128 v, int i) { return static_cast<uint32_t>(Ps2ExtractEpi32(_mm_castps_si128(v), i)); };
            const __m128 seeded = ps2_vu_rinit(_mm_castsi128_ps(_mm_set_epi32(0, 0, 0, static_cast<int32_t>(0xC0A5F00Du))), 0);
            for (int i = 0; i < 4; ++i)
                t.Equals(lane(seeded, i), 0x3FA5F00Du, "RINIT keeps the low 23 bits under exponent 127 in every lane");
            t.Equals(ps2_vu_r_bits(ps2_vu_rxor(seeded, _mm_castsi128_ps(_mm_set_epi32(0, 0, 0x00123456, 0)), 1)), 0x3FB7C45Bu,
                     "RXOR mixes the low 23 bits of fs.y");
            // Bit 22 set, bit 4 clear: the shifted-out bit returns as bit 0.
            t.Equals(ps2_vu_r_bits(ps2_vu_rnext(ps2_vu_r_make(0x3FC00000u))), 0x3F800001u, "RNEXT feeds bit 4 xor bit 22 into bit 0");
            t.Equals(ps2_vu_r_bits(ps2_vu_rnext(ps2_vu_r_make(0x3F800010u))), 0x3F800021u, "bit 4 alone also feeds a one");
            t.Equals(ps2_vu_r_bits(ps2_vu_rnext(ps2_vu_r_make(0x3FC00010u))), 0x3F800020u, "bits 4 and 22 together cancel");
            t.Equals(ps2_vu_r_bits(_mm_castsi128_ps(_mm_set1_epi32(0x12345678))), 0x3FB45678u, "reads mask stray exponent bits");
            uint32_t r = 0x3F800001u;
            for (int i = 0; i < 1000; ++i)
            {
                r = ps2_vu_r_bits(ps2_vu_rnext(ps2_vu_r_make(r)));
                if (r < 0x3F800000u || r > 0x3FFFFFFFu || floatOf(r) < 1.0f || floatOf(r) >= 2.0f)
                {
                    t.IsTrue(false, "every RNEXT value is a float in [1, 2)");
                    break;
                }
            }
        });

        tc.Run("DIV.S and RSQRT.S translate to the PS2 semantics helpers", [](TestCase &t)
        {
            CodeGenerator gen({}, {});

            // fd = f2, fs = f3, ft = f4 (all distinct so a wrong operand shows up)
            const std::string div = gen.translateInstruction(makeCop1S(COP1_S_DIV, 2, 3, 4));
            t.IsTrue(div.find("ctx->f[2] = FPU_DIV_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "DIV.S should write fs / ft to fd but got: " + div);
            t.IsTrue(div.find("INFINITY") == std::string::npos, "DIV.S must not produce IEEE infinity but got: " + div);

            const std::string rsqrt = gen.translateInstruction(makeCop1S(COP1_S_RSQRT, 2, 3, 4));
            t.IsTrue(rsqrt.find("ctx->f[2] = FPU_RSQRT_S(ctx->f[3], ctx->f[4])") != std::string::npos,
                     "RSQRT.S should compute fs / sqrt(ft) but got: " + rsqrt);
        });

        tc.Run("SQRT.S reads its operand from ft (sqrt.s fd, ft; fs is zero)", [](TestCase &t)
        {
            CodeGenerator gen({}, {});
            // 0x460c0304 = sqrt.s $f12, $f12 as encoded by the EE: ft=12, fs=0, fd=12.
            const std::string a = gen.translateInstruction(makeCop1S(COP1_S_SQRT, 12, 0, 12));
            t.IsTrue(a.find("ctx->f[12] = FPU_SQRT_S(ctx->f[12])") != std::string::npos,
                     "sqrt.s f12, f12 must read f12, not f0, but got: " + a);
            const std::string b = gen.translateInstruction(makeCop1S(COP1_S_SQRT, 2, 0, 7));
            t.IsTrue(b.find("ctx->f[2] = FPU_SQRT_S(ctx->f[7])") != std::string::npos,
                     "sqrt.s f2, f7 must read f7 but got: " + b);
        });

        tc.Run("MMI exchange permutations match the EE definitions", [](TestCase &t)
        {
            const __m128i words = _mm_setr_epi32(0x00000000, 0x11111111, 0x22222222, 0x33333333);
            auto word = [](__m128i v, int i) {
                alignas(16) uint32_t w[4];
                _mm_store_si128(reinterpret_cast<__m128i *>(w), v);
                return w[i];
            };
            const __m128i pexcw = PS2_PEXCW(words);
            t.Equals(word(pexcw, 0), 0x00000000u, "PEXCW w0");
            t.Equals(word(pexcw, 1), 0x22222222u, "PEXCW w1 = rt.w2");
            t.Equals(word(pexcw, 2), 0x11111111u, "PEXCW w2 = rt.w1");
            t.Equals(word(pexcw, 3), 0x33333333u, "PEXCW w3");
            const __m128i pexew = PS2_PEXEW(words);
            t.Equals(word(pexew, 0), 0x22222222u, "PEXEW w0 = rt.w2");
            t.Equals(word(pexew, 1), 0x11111111u, "PEXEW w1");
            t.Equals(word(pexew, 2), 0x00000000u, "PEXEW w2 = rt.w0");
            t.Equals(word(pexew, 3), 0x33333333u, "PEXEW w3");

            const __m128i halves = _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7);
            auto half = [](__m128i v, int i) {
                alignas(16) uint16_t h[8];
                _mm_store_si128(reinterpret_cast<__m128i *>(h), v);
                return static_cast<uint32_t>(h[i]);
            };
            const uint32_t expectEh[8] = {2, 1, 0, 3, 6, 5, 4, 7};
            const uint32_t expectCh[8] = {0, 2, 1, 3, 4, 6, 5, 7};
            const __m128i pexeh = PS2_PEXEH(halves);
            const __m128i pexch = PS2_PEXCH(halves);
            for (int i = 0; i < 8; ++i)
            {
                t.Equals(half(pexeh, i), expectEh[i], "PEXEH halfword " + std::to_string(i));
                t.Equals(half(pexch, i), expectCh[i], "PEXCH halfword " + std::to_string(i));
            }

            CodeGenerator gen({}, {});
            Instruction inst{};
            inst.isMMI = true;
            inst.opcode = OPCODE_MMI;
            inst.function = MMI_MMI3;
            inst.sa = MMI3_PEXCW;
            inst.rd = 3;
            inst.rt = 5;
            const std::string out = gen.translateInstruction(inst);
            t.IsTrue(out.find("PS2_PEXCW(GPR_VEC(ctx, 5))") != std::string::npos,
                     "PEXCW should translate to PS2_PEXCW but got: " + out);
        });
    });
}
