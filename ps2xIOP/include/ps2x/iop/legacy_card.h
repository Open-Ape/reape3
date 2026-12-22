#pragma once

#include <cstdlib>
#include <string_view>

namespace ps2x::iop
{
    inline bool legacyCardEnabled() noexcept
    {
#ifdef REAPE3_DEV_LEGACY_MC
        const auto *value = std::getenv("PS2X_HOST_MEMORY_CARD");
        return value && std::string_view(value) == "1";
#else
        return false;
#endif
    }
}
