#pragma once

#include <cstdint>
#include <vector>

namespace ps2x::iop
{
    // The development interpreter takes ownership of the image for reset.
    [[nodiscard]] std::vector<uint8_t> cardResident();
}
