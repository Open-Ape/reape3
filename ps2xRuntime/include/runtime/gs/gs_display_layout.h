#pragma once

#include "runtime/gs/gs_types.h"
#include <algorithm>

// Shared by the CPU scanout and the GPU mirror's page selection.
namespace GSDisplay
{
    inline constexpr uint32_t kDefaultDisplayWidth = 640u;
    inline constexpr uint32_t kDefaultDisplayHeight = 448u;
    inline constexpr uint32_t kHostFrameWidth = 640u;
    inline constexpr uint32_t kHostFrameHeight = 512u;

    inline void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        const uint32_t magv = static_cast<uint32_t>((display64 >> 27) & 0x03u);
        outWidth = (dw + 1u) / (magh + 1u);
        // DH is measured after vertical magnification. Both scanout and
        // mirror selection need the number of distinct framebuffer rows.
        outHeight = (dh + 1u) / (magv + 1u);
        if (outWidth < 64u || dh + 1u < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    inline GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    inline GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    inline bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    inline uint32_t displayStride(const GSFrameReg &frame)
    {
        return frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    }

    inline bool canUsePreferred(const GSPresentationRequest &request, const GSFrameReg &display)
    {
        return request.hasPreferredSource && request.preferredDestFbp == display.fbp &&
               (request.preferredSource.fbw != 0u || request.preferredSource.fbp != display.fbp);
    }

    inline bool sameSource(const GSFrameReg &a, const GSFrameReg &b)
    {
        return a.fbp == b.fbp && a.fbw == b.fbw && a.psm == b.psm;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    inline GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }
}
