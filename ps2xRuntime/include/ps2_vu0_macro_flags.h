#ifndef PS2_VU0_MACRO_FLAGS_H
#define PS2_VU0_MACRO_FLAGS_H

// MAC / status flag update for VU0 macro-mode (COP2) FMAC instructions.
//
// The recompiler used to emit only the arithmetic of ADD/SUB/MUL/MADD/MSUB (and their ACC,
// broadcast, I, Q and outer-product forms) and never the flags. Games read those flags with
// CFC2 from vi16 (status) / vi17 (MAC), typically after a flag-only instruction whose destination
// is vf0. That register is hard-wired to (0,0,0,1), so only the flags may change.
//
// Layout (same as the VU1 interpreter): MAC bits 0-3 = Z for w,z,y,x; 4-7 = S; 8-11 = U;
// 12-15 = O. Status bits 0-3 = Z,S,U,O (any written lane), bits 6-9 = their sticky copies.
// Lanes outside the destination mask have their MAC bits cleared.

#include <cstdint>
#include <immintrin.h>

#include "ps2_runtime.h"

// dest uses the instruction's field encoding: x = 8, y = 4, z = 2, w = 1.
inline void ps2_vu0_fmac_flags(R5900Context *ctx, __m128 result, uint32_t dest)
{
    alignas(16) uint32_t bits[4];
    _mm_store_si128(reinterpret_cast<__m128i *>(bits), _mm_castps_si128(result)); // [0]=x .. [3]=w

    uint32_t mac = 0u;
    for (uint32_t lane = 0u; lane < 4u; ++lane)
    {
        if ((dest & (8u >> lane)) == 0u)
            continue;
        const uint32_t shift = 3u - lane;
        const uint32_t value = bits[lane];
        const uint32_t exponent = (value >> 23) & 0xFFu;
        if ((value & 0x80000000u) != 0u)
            mac |= 0x0010u << shift; // S
        if ((value & 0x7FFFFFFFu) == 0u)
            mac |= 0x0001u << shift; // Z
        else if (exponent == 0u)
            mac |= 0x0101u << shift; // denormal result: underflow, written as zero
#if PS2X_EE_EXACT
        else if ((value & 0x7FFFFFFFu) == 0x7FFFFFFFu) // exponent 255 is an ordinary number
#else
        else if (exponent == 0xFFu)
#endif
            mac |= 0x1000u << shift; // overflow
    }

    uint32_t status = 0u;
    if ((mac & 0x000Fu) != 0u)
        status |= 0x1u;
    if ((mac & 0x00F0u) != 0u)
        status |= 0x2u;
    if ((mac & 0x0F00u) != 0u)
        status |= 0x4u;
    if ((mac & 0xF000u) != 0u)
        status |= 0x8u;

    ctx->vu0_mac_flags = mac;
    // Keep I/D (bits 4-5) and every sticky bit; replace Z/S/U/O and accumulate their stickies.
    ctx->vu0_status = static_cast<uint16_t>((ctx->vu0_status & 0x0FF0u) | status | (status << 6));
}

#endif // PS2_VU0_MACRO_FLAGS_H
