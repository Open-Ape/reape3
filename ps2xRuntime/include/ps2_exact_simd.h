// The float arithmetic of the PlayStation 2's vector units and FPU, four numbers at a time, with exactly the console's bits.
//
// Add, subtract, multiply, multiply-add and multiply-subtract, with and without the MAC flags, scalar forms of the same
// for the FPU, division, square root, reciprocal root, minimum and maximum. The comments below give the rules and say why they hold.
//
// The rules were read from ps2float, the software arithmetic of the PCSX2 Dev Team (C version: parallel-ps2), with which all of this was
// also compared. The digit loops of division and root and the multiplier's last bit follow its code.
// Copyright (C) 2002-2024 PCSX2 Dev Team for these parts. License: LGPL-3.0-or-later.
//
// THE CALLER SETS MXCSR: truncate, flush to zero, denormals are zero. That is `_mm_setcsr(_mm_getcsr() | ps2x_exact::kMxcsr)`
// or the class Scope below. All three bits matter. Only the functions in ps2x_exact::any work with every MXCSR; they cost
// about twice as much. Division, roots, minimum and maximum use integers and do not care either.
//
// Two versions with the same results: AVX2, and SSE4.1. The compiler's switches choose (__AVX2__); PS2X_EXACT_AVX2 set to
// 0 or 1 before the include chooses by hand (MSVC takes the AVX2 intrinsics without /arch:AVX2).
#ifndef PS2_EXACT_SIMD_H
#define PS2_EXACT_SIMD_H

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <smmintrin.h>

#ifndef PS2X_EXACT_AVX2
#ifdef __AVX2__
#define PS2X_EXACT_AVX2 1
#else
#define PS2X_EXACT_AVX2 0
#endif
#endif
#if PS2X_EXACT_AVX2
#include <immintrin.h>
#endif

#if defined(_MSC_VER)
#define PS2X_EXACT_COLD static __declspec(noinline)
#define PS2X_EXACT_CALL __vectorcall
#define PS2X_EXACT_INLINE __forceinline
#define PS2X_EXACT_RARE(x) (x)
#else
#define PS2X_EXACT_COLD [[maybe_unused]] static __attribute__((noinline, cold))
#define PS2X_EXACT_CALL
#define PS2X_EXACT_INLINE inline __attribute__((always_inline))
#define PS2X_EXACT_RARE(x) __builtin_expect(!!(x), 0)
#endif

// The inner name differs, so that files with the two versions can be linked into one program.
#if PS2X_EXACT_AVX2
#define PS2X_EXACT_VERSION avx2
#else
#define PS2X_EXACT_VERSION sse41
#endif

namespace ps2x_exact {
inline namespace PS2X_EXACT_VERSION {

constexpr unsigned kMxcsr = 0xE040; // truncate | flush to zero | denormals are zero

class Scope {
    unsigned m_old;
public:
    Scope() : m_old(_mm_getcsr()) { _mm_setcsr(m_old | kMxcsr); }
    ~Scope() { _mm_setcsr(m_old); }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
};

// Bit i belongs to lane i. `zero` is also set where `under` is, as in the MAC register.
struct Flags {
    uint32_t zero, sign, under, over;
};

// What the slow, complete forms return. Lane of `flags`: bit 31 overflow, bit 30 underflow.
struct Full {
    __m128 value, flags;
};

namespace detail {

PS2X_EXACT_INLINE __m128i bits(__m128 v) { return _mm_castps_si128(v); }
PS2X_EXACT_INLINE __m128 floats(__m128i v) { return _mm_castsi128_ps(v); }
PS2X_EXACT_INLINE __m128i all(int v) { return _mm_set1_epi32(v); }
PS2X_EXACT_INLINE __m128i is_zero(__m128i v) { return _mm_cmpeq_epi32(v, _mm_setzero_si128()); }
PS2X_EXACT_INLINE __m128i no_size(__m128i v) { return is_zero(_mm_and_si128(v, all(0x7FFFFFFF))); } // 0 or -0
PS2X_EXACT_INLINE __m128i pick(__m128i mask, __m128i yes, __m128i no) { return _mm_or_si128(_mm_and_si128(mask, yes), _mm_andnot_si128(mask, no)); }
PS2X_EXACT_INLINE uint32_t lanes(__m128i mask) { return static_cast<uint32_t>(_mm_movemask_ps(floats(mask))); }
constexpr int kSign = static_cast<int>(0x80000000u);

// What a compiler knows about an operand it uses, and it calculates as if MXCSR had its ordinary setting: x + 0 and x * 1 become x
// (wrong for -0 and denormals), and constants are multiplied and rounded to nearest. MSVC 14.51 even takes the product of a float
// constant for one of integers. So every function that is inlined hides its operands first. This costs nothing with GCC and Clang and
// one instruction per operand with MSVC.
#if defined(__GNUC__) || defined(__clang__)
PS2X_EXACT_INLINE __m128 hidden(__m128 v)
{
    __asm__("" : "+x"(v));
    return v;
}
#else
inline __m128 nothing = {}; // always 0, but not const, so the compiler has to read it
PS2X_EXACT_INLINE __m128 hidden(__m128 v) { return _mm_xor_ps(v, nothing); }
#endif

// ---- the adder
//
// With d = exponent of a - exponent of b the adder clears the low d - 1 bits of b before it adds, and all of b from d = 25
// on. Below: y = 24 - d. The mask has d - 1 low bits for d = 1 .. 24, none for d < 1, and all 32 from d = 25 on.
PS2X_EXACT_INLINE __m128i dropped(__m128i y)
{
#if PS2X_EXACT_AVX2
    // y | 7FFFFF is 7FFFFF for y >= 0 and -1 for y < 0; a count of 32 or more (also a negative one) leaves only the sign.
    return _mm_srav_epi32(_mm_or_si128(y, all(0x007FFFFF)), y);
#else
    // The same with 2^(d-1) made as a float: 2^(23-y), too small gives 0, d >= 25 is set apart.
    const __m128i one = _mm_slli_epi32(_mm_sub_epi32(all(127 + 23), y), 23);
    const __m128i low = _mm_max_epi32(_mm_add_epi32(_mm_cvttps_epi32(floats(one)), all(-1)), _mm_setzero_si128());
    const __m128i none = _mm_cmpgt_epi32(y, all(23)), every = _mm_srai_epi32(y, 31);
    return _mm_or_si128(_mm_andnot_si128(none, low), every);
#endif
}

struct Aligned {
    __m128 a, b;
};

PS2X_EXACT_INLINE Aligned align(__m128 a, __m128 b)
{
    const __m128i exponent = all(0x7F800000);
    const __m128i d = _mm_srai_epi32(_mm_sub_epi32(_mm_and_si128(bits(a), exponent), _mm_and_si128(bits(b), exponent)), 23);
    return {floats(_mm_andnot_si128(dropped(_mm_add_epi32(all(24), d)), bits(a))),
            floats(_mm_andnot_si128(dropped(_mm_sub_epi32(all(24), d)), bits(b)))};
}

// SSE cannot take operands with exponent 255 and cannot give results of 2^128 and more. Every such case leaves infinity,
// NaN or, because the sum is truncated, 7F7FFFFF.
PS2X_EXACT_INLINE __m128i out_of_range(__m128 v)
{
    return _mm_cmpgt_epi32(_mm_and_si128(bits(v), all(0x7FFFFFFF)), all(0x7F7FFFFE));
}

// The sum for all operands. Both exponents are moved so that the larger one is 128.
PS2X_EXACT_INLINE Full add_full(__m128 fa, __m128 fb)
{
    const __m128i a = bits(fa), b = bits(fb), field = all(0x7F800000), zero = _mm_setzero_si128(), sign = all(kSign);
    const __m128i ea = _mm_and_si128(a, field), eb = _mm_and_si128(b, field);
    const __m128i d = _mm_srai_epi32(_mm_sub_epi32(ea, eb), 23), most = _mm_max_epi32(ea, eb);
    const __m128i move = _mm_sub_epi32(all(128 << 23), most);
    const auto moved = [&](__m128i v, __m128i e, __m128i y) {
        const __m128i m = _mm_andnot_si128(dropped(y), _mm_add_epi32(v, move));
        return floats(pick(_mm_cmpeq_epi32(e, zero), _mm_and_si128(v, sign), m));
    };
    const __m128i s = bits(_mm_add_ps(moved(a, ea, _mm_add_epi32(all(24), d)), moved(b, eb, _mm_sub_epi32(all(24), d))));
    const __m128i none = no_size(s);
    const __m128i e = _mm_add_epi32(_mm_srli_epi32(_mm_and_si128(s, field), 23), _mm_sub_epi32(_mm_srli_epi32(most, 23), all(128)));
    const __m128i over = _mm_andnot_si128(none, _mm_cmpgt_epi32(e, all(255)));
    const __m128i under = _mm_andnot_si128(none, _mm_cmpgt_epi32(all(1), e));
    const __m128i number = _mm_or_si128(_mm_andnot_si128(field, s), _mm_slli_epi32(e, 23));
    __m128i r = _mm_andnot_si128(_mm_or_si128(_mm_or_si128(none, under), over), number);
    r = _mm_or_si128(_mm_or_si128(r, _mm_srli_epi32(over, 1)), _mm_and_si128(s, sign));
    return {floats(r), floats(_mm_or_si128(_mm_and_si128(over, sign), _mm_and_si128(under, all(0x40000000))))};
}

// ---- the multiplier
//
// The multiplier recodes the low 16 bits of b into eight digits -2 .. 2 (Booth), adds the eight multiples of a without
// passing carries on, and drops the lowest bits and most of the +1 of negative multiples. Bit 15 of the product comes out of
// that sum. If it is 1 where the true product has 0, the console's product is 2^15 too small. That reaches the result only
// if bits 15 .. 22 of the true product (15 .. 23 if the product is 2^47 or more) are all 0; then the result is one unit in
// the last place smaller. This function returns that bit 15, as bit 15 of each 16-bit lane 0 .. 3.
//
// Everything below bit 16 depends only on the low 16 bits of a and b, so 16-bit lanes do: four products and two multiples
// of each fit into one register.
PS2X_EXACT_INLINE __m128i carries(__m128i a, __m128i b, __m128i c)
{
    const __m128i m = _mm_or_si128(_mm_and_si128(a, b), _mm_and_si128(_mm_xor_si128(a, b), c));
    return _mm_add_epi16(m, m);
}

PS2X_EXACT_INLINE __m128i product_bit15(__m128i a, __m128i b)
{
    const __m128i low = _mm_setr_epi8(0, 1, 4, 5, 8, 9, 12, 13, 0, 1, 4, 5, 8, 9, 12, 13);
    const auto halves = [](int l, int h) { return _mm_setr_epi16(short(l), short(l), short(l), short(l), short(h), short(h), short(h), short(h)); };
    const __m128i x = _mm_shuffle_epi8(a, low), y = _mm_shuffle_epi8(b, low), y2 = _mm_add_epi16(y, y);
    // Bit 2i: digit i is negative.
    const __m128i negative = _mm_andnot_si128(_mm_and_si128(y, y2), _mm_srli_epi16(y, 1));
    // The multiples as the hardware has them: a negative one is the inverted positive one, without the + 1.
    const auto multiple = [&](int l, int h) {
        const __m128i one = halves(l, h), two = _mm_add_epi16(one, one);
        const __m128i digit = _mm_sub_epi16(_mm_add_epi16(_mm_and_si128(y, one), _mm_and_si128(y2, one)), _mm_and_si128(y, two));
        return _mm_sub_epi16(_mm_mullo_epi16(x, digit), _mm_and_si128(negative, one));
    };
    const __m128i m07 = multiple(1 << 0, 1 << 14), m14 = multiple(1 << 2, 1 << 8), m25 = multiple(1 << 4, 1 << 10), m36 = multiple(1 << 6, 1 << 12);
    // First step: multiples 1 + 2 + 3 and 4 + 5 + 6. The low bits of 4 are lost, those of 5 and two of the + 1 come later.
    const __m128i m14c = _mm_and_si128(m14, halves(-1, ~0x7FF)), m25c = _mm_and_si128(m25, halves(-1, ~0xFFF));
    const __m128i s1 = _mm_xor_si128(_mm_xor_si128(m14c, m25c), m36);
    const __m128i c1 = _mm_or_si128(carries(m14c, m25c, m36), _mm_or_si128(_mm_and_si128(negative, halves(0, 1 << 12)), _mm_and_si128(m25, halves(0, 0x800))));
    const __m128i m07c = _mm_add_epi16(m07, _mm_add_epi16(_mm_and_si128(m25, halves(0, 0x400)), _mm_and_si128(negative, halves(0, 1 << 10))));
    // Second step: + multiple 0 and + multiple 7. Third and fourth: the two halves together.
    const __m128i s2 = _mm_xor_si128(_mm_xor_si128(m07c, s1), c1), c2 = carries(m07c, s1, c1);
    const __m128i s2h = _mm_unpackhi_epi64(s2, s2), c2h = _mm_unpackhi_epi64(c2, c2);
    const __m128i s3 = _mm_xor_si128(_mm_xor_si128(c2, s2h), c2h), c3 = carries(c2, s2h, c2h);
    const __m128i s4 = _mm_xor_si128(_mm_xor_si128(s2, s3), c3), c4 = carries(s2, s3, c3);
    return _mm_xor_si128(s4, _mm_add_epi16(c4, _mm_and_si128(negative, all(0x40004000))));
}

// The product for all operands, from the mantissas as numbers in [1, 2).
PS2X_EXACT_INLINE Full mul_full(__m128 fa, __m128 fb)
{
    const __m128i a = bits(fa), b = bits(fb), field = all(0x7F800000), mantissa = all(0x007FFFFF), zero = _mm_setzero_si128();
    const __m128i ma = _mm_and_si128(a, mantissa), mb = _mm_and_si128(b, mantissa), one = all(127 << 23), hidden = all(0x00800000);
    const __m128i ea = _mm_and_si128(a, field), eb = _mm_and_si128(b, field);
    const __m128i none = _mm_or_si128(_mm_cmpeq_epi32(ea, zero), _mm_cmpeq_epi32(eb, zero));
    __m128i p = bits(_mm_mul_ps(floats(_mm_or_si128(ma, one)), floats(_mm_or_si128(mb, one))));
    // Bit 30 of p: the product is 2 or more. Then bit 23 of the integer product is below the result too.
    const __m128i rest = _mm_or_si128(all(0x007F8000), _mm_srli_epi32(_mm_and_si128(p, all(0x40000000)), 7));
    const __m128i product = _mm_mullo_epi32(_mm_or_si128(ma, hidden), _mm_or_si128(mb, hidden));
    const __m128i bit15 = product_bit15(a, b), wrong = _mm_srai_epi32(_mm_unpacklo_epi16(bit15, bit15), 31);
    p = _mm_add_epi32(p, _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(product, rest), zero), wrong));
    const __m128i e = _mm_add_epi32(_mm_srli_epi32(p, 23), _mm_sub_epi32(_mm_add_epi32(_mm_srli_epi32(ea, 23), _mm_srli_epi32(eb, 23)), all(254)));
    const __m128i over = _mm_andnot_si128(none, _mm_cmpgt_epi32(e, all(255)));
    const __m128i under = _mm_andnot_si128(none, _mm_cmpgt_epi32(all(1), e));
    __m128i r = _mm_andnot_si128(_mm_or_si128(none, under), _mm_or_si128(_mm_and_si128(p, mantissa), _mm_slli_epi32(e, 23)));
    r = _mm_or_si128(pick(over, all(0x7FFFFFFF), r), _mm_and_si128(_mm_xor_si128(a, b), all(kSign)));
    return {floats(r), floats(_mm_or_si128(_mm_and_si128(over, all(kSign)), _mm_and_si128(under, all(0x40000000))))};
}

// acc + a * b. A product that is too large decides the result alone.
PS2X_EXACT_INLINE Full madd_full(__m128 acc, __m128 a, __m128 b, __m128i flip)
{
    const Full p = mul_full(a, b);
    const __m128i product = _mm_xor_si128(bits(p.value), flip), over = _mm_srai_epi32(bits(p.flags), 31);
    const Full s = add_full(acc, floats(product));
    return {floats(pick(over, product, bits(s.value))), floats(pick(over, all(kSign), bits(s.flags)))};
}

// The complete forms as functions of their own: rarely needed, and large.
PS2X_EXACT_COLD Full PS2X_EXACT_CALL add_slow(__m128 a, __m128 b) { return add_full(a, b); }
PS2X_EXACT_COLD Full PS2X_EXACT_CALL mul_slow(__m128 a, __m128 b) { return mul_full(a, b); }
PS2X_EXACT_COLD Full PS2X_EXACT_CALL madd_slow(__m128 acc, __m128 a, __m128 b, __m128 flip) { return madd_full(acc, a, b, bits(flip)); }

// ---- the ordinary cases: SSE's product and sum, and tests that find every lane where they are not the console's


// Lanes whose product p can be one unit too large: bits 15 .. 22 of the exact product are 0. The low 23 bits of a product
// depend only on the low 23 bits of the factors, so the numbers can be multiplied as they are. Nothing is lost if the low
// 16 bits of b are 0 (1.0, 0.5, 100.0), or if the product is 0.
PS2X_EXACT_INLINE __m128i one_too_large(__m128 a, __m128 b, __m128i zero_product)
{
    const __m128i low = is_zero(_mm_and_si128(_mm_mullo_epi32(bits(a), bits(b)), all(0x007F8000)));
    return _mm_andnot_si128(_mm_or_si128(zero_product, is_zero(_mm_slli_epi32(bits(b), 16))), low);
}

// The usual reason is a factor a that is a power of two. Then the low bits of all multiples come from the inverted ones alone:
// the unit is missing if one of the digits 0 .. 4 is negative, or just one of the digits 5 and 7. (Never at 2^47, so bit 23
// does not matter.) True: the lanes of `wrong` are of this kind, and p is now correct.
PS2X_EXACT_INLINE bool correct_power_of_two(__m128 a, __m128 b, __m128i wrong, unsigned used, __m128 &p)
{
    if (PS2X_EXACT_RARE(lanes(_mm_andnot_si128(is_zero(_mm_slli_epi32(bits(a), 9)), wrong)) & used)) return false;
    const __m128i y = bits(b), negative = _mm_andnot_si128(_mm_and_si128(y, _mm_add_epi32(y, y)), _mm_srli_epi32(y, 1));
    const __m128i one = _mm_and_si128(_mm_xor_si128(negative, _mm_slli_epi32(negative, 4)), all(1 << 14));
    const __m128i none = is_zero(_mm_or_si128(_mm_and_si128(negative, all(0x155)), one));
    p = floats(_mm_add_epi32(bits(p), _mm_andnot_si128(none, wrong)));
    return true;
}

// Zero although neither factor is.
PS2X_EXACT_INLINE __m128i product_too_small(__m128 a, __m128 b, __m128i zero_product)
{
    const __m128 none = _mm_setzero_ps();
    return _mm_and_si128(zero_product, bits(_mm_and_ps(_mm_cmpneq_ps(a, none), _mm_cmpneq_ps(b, none))));
}

PS2X_EXACT_INLINE Flags flags_of(const Full &r)
{
    const __m128i v = bits(r.value), f = bits(r.flags);
    return {lanes(no_size(v)), lanes(v), lanes(_mm_slli_epi32(f, 1)), lanes(f)};
}

} // namespace detail

// ---------------------------------------------------------------- the operations
//
// `Lanes`: only these lanes of the result are used (bit 0 = lane 0 = x). The others are not checked and may be wrong.

template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 add(__m128 a, __m128 b)
{
    a = detail::hidden(a);
    b = detail::hidden(b);
    const detail::Aligned x = detail::align(a, b);
    const __m128 r = _mm_add_ps(x.a, x.b);
    if (PS2X_EXACT_RARE(detail::lanes(detail::out_of_range(r)) & Lanes)) return detail::add_slow(a, b).value;
    return r;
}

template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 mul(__m128 a, __m128 b)
{
    using namespace detail;
    a = hidden(a);
    b = hidden(b);
    __m128 p = _mm_mul_ps(a, b);
    const __m128i wrong = one_too_large(a, b, no_size(bits(p))), far = out_of_range(p);
    if (PS2X_EXACT_RARE(lanes(_mm_or_si128(wrong, far)) & Lanes))
        if ((lanes(far) & Lanes) || !correct_power_of_two(a, b, wrong, Lanes, p)) return mul_slow(a, b).value;
    return p;
}

namespace detail {
template <unsigned Lanes>
PS2X_EXACT_INLINE __m128 madd_any(__m128 acc, __m128 a, __m128 b, __m128 flip)
{
    acc = hidden(acc);
    a = hidden(a);
    b = hidden(b);
    __m128 p = _mm_mul_ps(a, b);
    const __m128i wrong = one_too_large(a, b, no_size(bits(p))), far = out_of_range(p);
    if (PS2X_EXACT_RARE(lanes(_mm_or_si128(wrong, far)) & Lanes))
        if ((lanes(far) & Lanes) || !correct_power_of_two(a, b, wrong, Lanes, p)) return madd_slow(acc, a, b, flip).value;
    const Aligned x = align(acc, _mm_xor_ps(p, flip));
    const __m128 r = _mm_add_ps(x.a, x.b);
    if (PS2X_EXACT_RARE(lanes(out_of_range(r)) & Lanes)) return madd_slow(acc, a, b, flip).value;
    return r;
}
PS2X_EXACT_INLINE __m128 minus() { return floats(all(kSign)); }
} // namespace detail

template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 sub(__m128 a, __m128 b) { return add<Lanes>(a, _mm_xor_ps(b, detail::minus())); }
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 madd(__m128 acc, __m128 a, __m128 b) { return detail::madd_any<Lanes>(acc, a, b, _mm_setzero_ps()); } // acc + a * b
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 msub(__m128 acc, __m128 a, __m128 b) { return detail::madd_any<Lanes>(acc, a, b, detail::minus()); } // acc - a * b

// ---- with flags

// The ordinary case alone, for callers that treat the rest apart: false if a used lane needs the complete form (`add_complete`
// and so on below). If true, no used lane is too small or too large. `zero` has all bits of the lanes with a result of 0.
// These two do not hide their operands: call them where the compiler cannot know the values, in a function that is not inlined.

template <unsigned Lanes = 15>
PS2X_EXACT_INLINE bool try_add(__m128 a, __m128 b, __m128 &value, __m128i &zero)
{
    using namespace detail;
    const Aligned x = align(a, b);
    value = _mm_add_ps(x.a, x.b);
    zero = no_size(bits(value));
    // Zero is too small if the operands are not each other's negative. (Denormals are zero in this comparison too.)
    const __m128i small = _mm_and_si128(zero, bits(_mm_cmpneq_ps(x.a, _mm_xor_ps(x.b, minus()))));
    return !PS2X_EXACT_RARE(lanes(_mm_or_si128(small, out_of_range(value))) & Lanes);
}
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE bool try_mul(__m128 a, __m128 b, __m128 &value, __m128i &zero)
{
    using namespace detail;
    value = _mm_mul_ps(a, b);
    zero = no_size(bits(value));
    const __m128i wrong = one_too_large(a, b, zero), rare = _mm_or_si128(product_too_small(a, b, zero), out_of_range(value));
    if (PS2X_EXACT_RARE(lanes(_mm_or_si128(wrong, rare)) & Lanes)) return !(lanes(rare) & Lanes) && correct_power_of_two(a, b, wrong, Lanes, value);
    return true;
}

PS2X_EXACT_COLD __m128 PS2X_EXACT_CALL add_complete(__m128 a, __m128 b, Flags &f)
{
    const Full r = detail::add_full(a, b);
    f = detail::flags_of(r);
    return r.value;
}
PS2X_EXACT_COLD __m128 PS2X_EXACT_CALL mul_complete(__m128 a, __m128 b, Flags &f)
{
    const Full r = detail::mul_full(a, b);
    f = detail::flags_of(r);
    return r.value;
}
// flip: 0 for acc + a * b, the sign bits for acc - a * b. `product`: the flags of the product alone, or null.
PS2X_EXACT_COLD __m128 PS2X_EXACT_CALL madd_complete(__m128 acc, __m128 a, __m128 b, __m128 flip, Flags &f, Flags *product)
{
    const Full r = detail::madd_full(acc, a, b, detail::bits(flip));
    f = detail::flags_of(r);
    if (product) *product = detail::flags_of(detail::mul_full(a, b));
    return r.value;
}

namespace detail {
PS2X_EXACT_INLINE Flags ordinary(__m128 value, __m128i zero) { return {lanes(zero), static_cast<uint32_t>(_mm_movemask_ps(value)), 0u, 0u}; }

template <unsigned Lanes>
PS2X_EXACT_INLINE __m128 madd_any(__m128 acc, __m128 a, __m128 b, __m128 flip, Flags &f, Flags *product)
{
    acc = hidden(acc);
    a = hidden(a);
    b = hidden(b);
    __m128 p, r;
    __m128i zero_product, zero;
    if (PS2X_EXACT_RARE(!try_mul<Lanes>(a, b, p, zero_product)) || PS2X_EXACT_RARE(!try_add<Lanes>(acc, _mm_xor_ps(p, flip), r, zero)))
        return madd_complete(acc, a, b, flip, f, product);
    f = ordinary(r, zero);
    if (product) *product = ordinary(p, zero_product);
    return r;
}
} // namespace detail

template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 add(__m128 a, __m128 b, Flags &f)
{
    a = detail::hidden(a);
    b = detail::hidden(b);
    __m128 r;
    __m128i zero;
    if (PS2X_EXACT_RARE(!try_add<Lanes>(a, b, r, zero))) return add_complete(a, b, f);
    f = detail::ordinary(r, zero);
    return r;
}
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 sub(__m128 a, __m128 b, Flags &f) { return add<Lanes>(a, _mm_xor_ps(b, detail::minus()), f); }
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 mul(__m128 a, __m128 b, Flags &f)
{
    a = detail::hidden(a);
    b = detail::hidden(b);
    __m128 r;
    __m128i zero;
    if (PS2X_EXACT_RARE(!try_mul<Lanes>(a, b, r, zero))) return mul_complete(a, b, f);
    f = detail::ordinary(r, zero);
    return r;
}
// `product`: the flags of the product alone (the sticky status bits of MADD and MSUB take them too).
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 madd(__m128 acc, __m128 a, __m128 b, Flags &f, Flags *product = nullptr)
{
    return detail::madd_any<Lanes>(acc, a, b, _mm_setzero_ps(), f, product);
}
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 msub(__m128 acc, __m128 a, __m128 b, Flags &f, Flags *product = nullptr)
{
    return detail::madd_any<Lanes>(acc, a, b, detail::minus(), f, product);
}

// ---- minimum and maximum: all 32 bits count, exponent 0 and 255 too, and -0 is less than +0

PS2X_EXACT_INLINE __m128 maximum(__m128 a, __m128 b)
{
    using namespace detail;
    // As integers negative numbers are in the wrong order: turn the bits below their sign around, both ways.
    const auto turn = [](__m128i v) { return _mm_xor_si128(v, _mm_srli_epi32(_mm_srai_epi32(v, 31), 1)); };
    return floats(turn(_mm_max_epi32(turn(bits(a)), turn(bits(b)))));
}
PS2X_EXACT_INLINE __m128 minimum(__m128 a, __m128 b)
{
    using namespace detail;
    const auto turn = [](__m128i v) { return _mm_xor_si128(v, _mm_srli_epi32(_mm_srai_epi32(v, 31), 1)); };
    return floats(turn(_mm_min_epi32(turn(bits(a)), turn(bits(b)))));
}

// ---------------------------------------------------------------- the same without any demand on MXCSR
//
// For code that shares its thread with other code, like the EE's instructions among the functions of the runtime. The sums and
// products are made in double, where they are exact, and cut off with a mask. It costs about twice as much. Nothing is rounded, so
// operands that the compiler knows do no harm here.

namespace any {
namespace detail {
using namespace ps2x_exact::detail;

// Denormals become zero with their sign.
PS2X_EXACT_INLINE __m128 flushed(__m128 v)
{
    const __m128i small = is_zero(_mm_and_si128(bits(v), all(0x7F800000)));
    return floats(_mm_andnot_si128(_mm_srli_epi32(small, 1), bits(v)));
}

enum class Kind { Sum, Product };
PS2X_EXACT_INLINE __m128d cut_off(__m128d v) { return _mm_and_pd(v, _mm_castsi128_pd(_mm_set1_epi64x(~0x1FFFFFFFll))); }

// The exact sum or product, cut off to 24 bits. Out of range: infinity, a denormal, or the smallest normal number (the
// conversion rounds a smaller number up to it).
template <Kind What, unsigned Lanes>
PS2X_EXACT_INLINE __m128 exact(__m128 a, __m128 b)
{
    if constexpr (Lanes == 1) {
        const __m128d x = _mm_cvtps_pd(a), y = _mm_cvtps_pd(b);
        return _mm_cvtpd_ps(cut_off(What == Kind::Sum ? _mm_add_sd(x, y) : _mm_mul_sd(x, y)));
    } else {
#if PS2X_EXACT_AVX2
        const __m256d x = _mm256_cvtps_pd(a), y = _mm256_cvtps_pd(b), r = What == Kind::Sum ? _mm256_add_pd(x, y) : _mm256_mul_pd(x, y);
        return _mm256_cvtpd_ps(_mm256_and_pd(r, _mm256_castsi256_pd(_mm256_set1_epi64x(~0x1FFFFFFFll))));
#else
        const auto half = [](__m128 u, __m128 v) {
            const __m128d x = _mm_cvtps_pd(u), y = _mm_cvtps_pd(v);
            return _mm_cvtpd_ps(cut_off(What == Kind::Sum ? _mm_add_pd(x, y) : _mm_mul_pd(x, y)));
        };
        return _mm_movelh_ps(half(a, b), half(_mm_movehl_ps(a, a), _mm_movehl_ps(b, b)));
#endif
    }
}

PS2X_EXACT_INLINE __m128i out_of_range_or_tiny(__m128 v)
{
    const __m128i size = _mm_and_si128(bits(v), all(0x7FFFFFFF)), less = _mm_add_epi32(size, all(-1));
    return _mm_or_si128(_mm_cmpgt_epi32(size, all(0x7F7FFFFE)), is_zero(_mm_and_si128(less, all(static_cast<int>(0xFF800000u)))));
}

PS2X_EXACT_COLD __m128 PS2X_EXACT_CALL add_slow(__m128 a, __m128 b) { const Scope scope; return add_full(a, b).value; }
PS2X_EXACT_COLD __m128 PS2X_EXACT_CALL mul_slow(__m128 a, __m128 b) { const Scope scope; return mul_full(a, b).value; }
PS2X_EXACT_COLD __m128 PS2X_EXACT_CALL madd_slow(__m128 acc, __m128 a, __m128 b, __m128 flip) { const Scope scope; return madd_full(acc, a, b, bits(flip)).value; }

template <unsigned Lanes>
PS2X_EXACT_INLINE bool try_mul(__m128 a, __m128 b, __m128 &p)
{
    p = exact<Kind::Product, Lanes>(flushed(a), flushed(b));
    const __m128i wrong = one_too_large(a, b, no_size(bits(p))), far = out_of_range_or_tiny(p);
    if (PS2X_EXACT_RARE(lanes(_mm_or_si128(wrong, far)) & Lanes)) return !(lanes(far) & Lanes) && correct_power_of_two(a, b, wrong, Lanes, p);
    return true;
}
template <unsigned Lanes>
PS2X_EXACT_INLINE bool try_add(__m128 a, __m128 b, __m128 &r)
{
    const Aligned x = align(flushed(a), flushed(b));
    r = exact<Kind::Sum, Lanes>(x.a, x.b);
    // x + -x is +0. SSE gives -0 there if MXCSR rounds down. (A sum that is only too small keeps its sign.)
    r = floats(_mm_andnot_si128(_mm_cmpeq_epi32(_mm_xor_si128(bits(x.a), bits(x.b)), all(kSign)), bits(r)));
    return !PS2X_EXACT_RARE(lanes(out_of_range_or_tiny(r)) & Lanes);
}
template <unsigned Lanes>
PS2X_EXACT_INLINE __m128 madd(__m128 acc, __m128 a, __m128 b, __m128 flip)
{
    __m128 p, r;
    if (!try_mul<Lanes>(a, b, p) || !try_add<Lanes>(acc, _mm_xor_ps(p, flip), r)) return madd_slow(acc, a, b, flip);
    return r;
}
} // namespace detail

template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 add(__m128 a, __m128 b) { __m128 r; return detail::try_add<Lanes>(a, b, r) ? r : detail::add_slow(a, b); }
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 sub(__m128 a, __m128 b) { return any::add<Lanes>(a, _mm_xor_ps(b, detail::minus())); }
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 mul(__m128 a, __m128 b) { __m128 r; return detail::try_mul<Lanes>(a, b, r) ? r : detail::mul_slow(a, b); }
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 madd(__m128 acc, __m128 a, __m128 b) { return detail::madd<Lanes>(acc, a, b, _mm_setzero_ps()); } // acc + a * b
template <unsigned Lanes = 15>
PS2X_EXACT_INLINE __m128 msub(__m128 acc, __m128 a, __m128 b) { return detail::madd<Lanes>(acc, a, b, detail::minus()); }   // acc - a * b

// The FPU's instructions. A float in a register keeps its bits, so these take and return floats.
PS2X_EXACT_INLINE float add(float a, float b) { return _mm_cvtss_f32(any::add<1>(_mm_set_ss(a), _mm_set_ss(b))); }
PS2X_EXACT_INLINE float sub(float a, float b) { return _mm_cvtss_f32(any::sub<1>(_mm_set_ss(a), _mm_set_ss(b))); }
PS2X_EXACT_INLINE float mul(float a, float b) { return _mm_cvtss_f32(any::mul<1>(_mm_set_ss(a), _mm_set_ss(b))); }
PS2X_EXACT_INLINE float madd(float acc, float a, float b) { return _mm_cvtss_f32(any::madd<1>(_mm_set_ss(acc), _mm_set_ss(a), _mm_set_ss(b))); }
PS2X_EXACT_INLINE float msub(float acc, float a, float b) { return _mm_cvtss_f32(any::msub<1>(_mm_set_ss(acc), _mm_set_ss(a), _mm_set_ss(b))); }
} // namespace any

// ---------------------------------------------------------------- one number at a time
//
// Numbers are their 32 bits here, so that no compiler and no register touches them on the way.

struct Scalar {
    uint32_t bits;
    uint32_t flags;
};
enum : uint32_t { kOverflow = 1, kUnderflow = 2, kDivideByZero = 4, kInvalid = 8 };

PS2X_EXACT_INLINE __m128 lane(uint32_t v) { return _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(v))); }
PS2X_EXACT_INLINE uint32_t lane(__m128 v) { return static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(v))); }
PS2X_EXACT_INLINE uint32_t add(uint32_t a, uint32_t b) { return lane(add<1>(lane(a), lane(b))); }
PS2X_EXACT_INLINE uint32_t sub(uint32_t a, uint32_t b) { return lane(sub<1>(lane(a), lane(b))); }
PS2X_EXACT_INLINE uint32_t mul(uint32_t a, uint32_t b) { return lane(mul<1>(lane(a), lane(b))); }
PS2X_EXACT_INLINE uint32_t madd(uint32_t acc, uint32_t a, uint32_t b) { return lane(madd<1>(lane(acc), lane(a), lane(b))); }
PS2X_EXACT_INLINE uint32_t msub(uint32_t acc, uint32_t a, uint32_t b) { return lane(msub<1>(lane(acc), lane(a), lane(b))); }

namespace detail {

PS2X_EXACT_INLINE Scalar with_flags(uint32_t bits, const Flags &f) { return {bits, (f.over & 1) | (f.under & 1) << 1}; }

// The divider finds one digit -1, 0 or 1 of the quotient per step, from an estimate of the remainder. The remainder is kept
// as sum and carry, and the estimate leaves out the carries inside the low 24 bits. The digits, and with them the last bit
// of the result, depend on that, so the steps have to be the same.
PS2X_EXACT_INLINE int32_t estimate(uint32_t sum, uint32_t carry) { return static_cast<int32_t>(((sum & 0xFF000000u) + carry) | (sum & 0x00FFFFFFu)); }

// Digits as masks: `plus` for 1, `any` for 1 and -1. No branches, the digits are as good as random. The numbers sum and carry
// are even, so the + 1 of a negated divisor fits into the lowest bit.
PS2X_EXACT_INLINE uint32_t quotient_steps(uint32_t a, uint32_t b)
{
    uint32_t sum = a << 2, carry = 0, quotient = 0, plus = ~0u, any = ~0u;
    const uint32_t divisor = b << 2;
    for (int i = 0; i < 25; i++) {
        quotient = 2 * quotient - plus + (any & ~plus);
        const uint32_t less = (divisor ^ plus) & any, x = sum ^ carry, both = sum & carry;
        const uint32_t s = x ^ less ^ (plus & 1u), c = (both | (x & less)) << 1 | (plus & 2u);
        const uint32_t before = static_cast<uint32_t>(estimate(sum, carry)), after = static_cast<uint32_t>(estimate(s, c));
        const int32_t e = static_cast<int32_t>(before ^ ((before ^ after) & any)); // digit 0: of the numbers before the step
        plus = static_cast<uint32_t>((0x007FFFFF - e) >> 31);
        any = plus | static_cast<uint32_t>((e + 0x01000000) >> 31);
        sum = s << 1;
        carry = c << 1;
    }
    return quotient;
}

PS2X_EXACT_INLINE uint32_t root_steps(uint32_t m)
{
    uint32_t sum = m, carry = 0, root = 0, plus = ~0u, any = ~0u;
    for (int i = 0; i < 25; i++) {
        const uint32_t d = (any & ~plus) - plus; // 1, 0 or -1
        const uint32_t adjust = root + (d << (24 - i));
        root += d << (25 - i);
        const uint32_t less = (adjust ^ plus) & any, c1 = carry + (plus & 1u), x = sum ^ c1, both = sum & c1;
        const uint32_t s = x ^ less, c = (both | (x & less)) << 1;
        const uint32_t before = static_cast<uint32_t>(estimate(sum, c1)), after = static_cast<uint32_t>(estimate(s, c));
        const int32_t e = static_cast<int32_t>(before ^ ((before ^ after) & any));
        plus = static_cast<uint32_t>((0x007FFFFF - e) >> 31);
        any = plus | static_cast<uint32_t>((e + 0x01000000) >> 31);
        sum = s << 1;
        carry = c << 1;
    }
    return root;
}

} // namespace detail

inline Scalar div(uint32_t a, uint32_t b)
{
    const uint32_t sign = (a ^ b) & 0x80000000u;
    const int32_t ea = (a >> 23) & 255, eb = (b >> 23) & 255;
    if (PS2X_EXACT_RARE(eb == 0)) return {sign | 0x7FFFFFFFu, ea == 0 ? kInvalid : kDivideByZero};
    if (PS2X_EXACT_RARE(ea == 0)) return {sign, 0};
    const uint32_t q = detail::quotient_steps((a & 0x7FFFFFu) | 0x800000u, (b & 0x7FFFFFu) | 0x800000u);
    const uint32_t more = q >> 24;
    const int32_t e = ea - eb + 126 + static_cast<int32_t>(more);
    if (PS2X_EXACT_RARE(e > 255)) return {sign | 0x7FFFFFFFu, kOverflow};
    if (PS2X_EXACT_RARE(e < 1)) return {sign, kUnderflow};
    return {sign | static_cast<uint32_t>(e) << 23 | ((q >> more) & 0x7FFFFFu), 0};
}

// The root of the absolute value. A negative number sets the invalid flag.
inline Scalar sqrt(uint32_t a)
{
    const uint32_t e = (a >> 23) & 255, invalid = (a >> 31) ? kInvalid : 0u;
    if (PS2X_EXACT_RARE(e == 0)) return {0, invalid};
    const uint32_t root = detail::root_steps(((a & 0x7FFFFFu) | 0x800000u) << ((a & 0x800000u) ? 1 : 2));
    return {((root >> 2) & 0x7FFFFFu) | ((e + 127) >> 1) << 23, invalid};
}

// a / root of |b|. Flags: of the division, and invalid if the root had it; ps2float ignores the sign of b here.
inline Scalar rsqrt(uint32_t a, uint32_t b) { return div(a, sqrt(b & 0x7FFFFFFFu).bits); }

// The same three for floats; they use no float arithmetic, so MXCSR does not matter.
namespace any {
PS2X_EXACT_INLINE float div(float a, float b) { return _mm_cvtss_f32(lane(ps2x_exact::div(lane(_mm_set_ss(a)), lane(_mm_set_ss(b))).bits)); }
PS2X_EXACT_INLINE float sqrt(float a) { return _mm_cvtss_f32(lane(ps2x_exact::sqrt(lane(_mm_set_ss(a))).bits)); }
PS2X_EXACT_INLINE float rsqrt(float a, float b) { return _mm_cvtss_f32(lane(ps2x_exact::rsqrt(lane(_mm_set_ss(a)), lane(_mm_set_ss(b))).bits)); }
} // namespace any

// ---- VU1's elementary function unit: the order of the steps is the one that gives the console's recorded results.
// Operands are lanes x, y, z (, w) of a register, as bits.
namespace efu {
constexpr uint32_t kOne = 0x3F800000u;
inline uint32_t esadd(const uint32_t *v)
{
    alignas(16) uint32_t s[4];
    const __m128 x = _mm_loadu_ps(reinterpret_cast<const float *>(v));
    _mm_store_ps(reinterpret_cast<float *>(s), mul<7>(x, x));
    return add(add(s[0], s[1]), s[2]);
}
inline uint32_t esum(const uint32_t *v) { return add(add(add(v[0], v[1]), v[2]), v[3]); }
inline uint32_t ersadd(const uint32_t *v) { return div(kOne, esadd(v)).bits; }
inline uint32_t eleng(const uint32_t *v) { return sqrt(esadd(v)).bits; }
inline uint32_t erleng(const uint32_t *v) { return rsqrt(kOne, esadd(v)).bits; }
inline uint32_t ercpr(uint32_t a) { return div(kOne, a).bits; }
inline uint32_t esqrt(uint32_t a) { return sqrt(a).bits; }
inline uint32_t ersqrt(uint32_t a) { return rsqrt(kOne, a).bits; }
// The three functions with a series. The unit adds up powers, power times coefficient, and puts the constant in before the last
// term, as 1 * constant. Every order of steps and factors was tried against the recorded results; these give all of them. The
// recordings leave open only the order of the factors inside the powers and of EEXP's first term.
inline uint32_t esin(uint32_t x)
{
    const uint32_t x2 = mul(x, x), x3 = mul(x2, x), x5 = mul(x3, x2), x7 = mul(x5, x2), x9 = mul(x7, x2);
    return madd(madd(madd(madd(x, x3, 0xBE2AAAA4u), x5, 0x3C08873Eu), x7, 0xB94FB21Fu), x9, 0x362E9C14u);
}
// The angle of (x, y): EATANxy, EATANxz with z as y, and EATAN with x = 1.
inline uint32_t eatan(uint32_t y, uint32_t x = kOne)
{
    const uint32_t t = div(sub(y, x), add(y, x)).bits, t2 = mul(t, t);
    uint32_t power = mul(t2, t), sum = mul(0x3F7FFFF5u, t);
    for (const uint32_t c : {0xBEAAA61Cu, 0x3E4C40A6u, 0xBE0E6C63u, 0x3DC577DFu, 0xBD6501C4u, 0x3CB31652u}) {
        sum = madd(sum, power, c);
        power = mul(power, t2);
    }
    return madd(madd(sum, kOne, 0x3F490FDBu), power, 0xBB84D7E7u);
}
inline uint32_t eexp(uint32_t x) // e to the power of -x
{
    uint32_t power = x, sum = mul(x, 0x3E7FFFA8u);
    for (const uint32_t c : {0x3D0007F4u, 0x3B29D3FFu, 0x3933E553u, 0x36B63510u}) {
        power = mul(power, x);
        sum = madd(sum, power, c);
    }
    sum = madd(madd(sum, kOne, kOne), mul(power, x), 0x353961ACu);
    sum = mul(sum, sum);
    return div(kOne, mul(sum, sum)).bits;
}
} // namespace efu

} // inline namespace
} // namespace ps2x_exact

#endif
