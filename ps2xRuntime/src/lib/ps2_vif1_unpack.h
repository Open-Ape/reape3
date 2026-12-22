#pragma once

#include <cstdint>
#include <cstring>

namespace ps2x::vif1defer
{
    // Only contiguous, disjoint transfers reach this helper. Each accepted
    // format overwrites every destination lane and leaves ROW unchanged.
    inline bool unpackLinear(uint8_t *dst, const uint8_t *src, uint32_t count,
                             uint8_t format, bool zeroExtend, uint32_t mask,
                             const uint32_t *row, uint32_t column)
    {
        if (format == 0x0c && !mask) // V4-32
        {
            std::memcpy(dst, src, count * 16u);
            return true;
        }
        if (format == 0x05 && !mask) // V2-16 repeats XY in ZW
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                uint16_t pair[2];
                std::memcpy(pair, src + i * 4u, sizeof(pair));
                const auto extend = [zeroExtend](uint16_t x) -> uint32_t {
                    return zeroExtend ? x : static_cast<int16_t>(x);
                };
                const uint32_t x = extend(pair[0]), y = extend(pair[1]);
                const uint32_t lanes[4]{x, y, x, y};
                std::memcpy(dst + i * 16u, lanes, sizeof(lanes));
            }
            return true;
        }
        // One mask byte repeats when WL=1. For XY or XYZ with ROW/COL
        // supplying the tail there is no need to read a V3 padding word.
        const uint32_t fields = format == 0x04 ? 2u : format == 0x08 ? 3u : 0u;
        if (!fields)
            return false;
        const uint32_t tail = fields == 2 ? 0x50u : 0x40u;
        if (mask != tail && mask != 2u * tail)
            return false;
        uint32_t lanes[4]{0u, 0u, row[2], row[3]};
        if (mask == 2u * tail)
            lanes[2] = lanes[3] = column;
        for (uint32_t i = 0; i < count; ++i)
        {
            std::memcpy(lanes, src + i * fields * 4u, fields * 4u);
            std::memcpy(dst + i * 16u, lanes, sizeof(lanes));
        }
        return true;
    }

    inline bool unpackFill(uint8_t *dst, uint32_t count, uint32_t mask,
                           const uint32_t *row, const uint32_t *col)
    {
        // CL=0 consumes no source. All raw-data selections become ROW.
        const bool useColumn = mask == 0xaaaaaaaau && col[0] == col[1] && col[0] == col[2] && col[0] == col[3];
        if (!useColumn && (mask & 0xaaaaaaaau))
            return false;
        const uint32_t column[4]{col[0], col[0], col[0], col[0]};
        const auto *fill = useColumn ? column : row;
        for (uint32_t i = 0; i < count; ++i)
            std::memcpy(dst + i * 16u, fill, 16u);
        return true;
    }
}
