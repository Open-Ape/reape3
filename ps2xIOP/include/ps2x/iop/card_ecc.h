#pragma once

#include "card_store.h"

#include <algorithm>
#include <bit>

namespace ps2x::iop
{
    // Ross Ridge's 20-bit ECC convention. Offline validation only. Guest MCMAN
    // owns error correction and must see the original spare bytes on the wire.
    inline bool validCardEcc(std::span<const uint8_t, nand::pageSize> page) noexcept
    {
        if (std::ranges::all_of(page, [](auto byte) { return byte == 0xFF; }))
            return true;
        constexpr uint8_t masks[] = {0x55, 0x33, 0x0F, 0, 0xAA, 0xCC, 0xF0};
        for (size_t quarter = 0; quarter < 4; ++quarter)
        {
            uint8_t parity = 0, even = 0x7F, odd = 0x7F;
            for (uint8_t i = 0; i < 128; ++i)
            {
                const auto byte = page[128 * quarter + i];
                parity ^= byte;
                if (std::popcount(byte) & 1)
                {
                    even ^= 0x7F ^ i;
                    odd ^= i;
                }
            }
            uint8_t column = 0x77;
            for (unsigned bit = 0; bit < 7; ++bit)
                column ^= static_cast<uint8_t>((std::popcount(unsigned(parity & masks[bit])) & 1) << bit);
            const auto ecc = page.subspan(nand::dataSize + 3 * quarter, 3);
            if (ecc[0] != column || ecc[1] != even || ecc[2] != odd)
                return false;
        }
        return true;
    }
}
