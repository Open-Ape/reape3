#pragma once
#include <array>
#include <cstdint>
#include <optional>

namespace iop {
// Disconnected i.LINK controller. Only the word registers used at boot
// are mapped. There is no cable, link traffic or interrupt source.
class ILink {
    using U = std::uint32_t;
    std::array<std::uint8_t, 16> phy{};
    U access{}, config{};

  public:
    static constexpr U base = 0x1f808400;
    std::optional<U> peek(U offset) const {
        switch (offset) {
        case 0x00:
            return 0xffc00001; // node ID
        case 0x14:
            return access;
        case 0x20:
        case 0x28:
        case 0x30:
            return 0; // no pending interrupts
        case 0x4c:
            return config;
        case 0x7c:
            return 0x10000001; // observation in PCSX2 FWread32
        }
        return {};
    }
    bool store(U offset, U value) {
        switch (offset) {
        case 0x14:
            // Synchronous PHY register access. Clear the request on completion.
            if ((value >> 30) == 1) {
                phy[(value >> 8) & 15] = static_cast<std::uint8_t>(value);
                access = value & 0x3fff0000;
            } else if ((value >> 30) == 2) {
                const auto index = (value >> 24) & 15;
                access = (value & 0x7fff0000) | (index << 8) | phy[index];
            } else {
                return false;
            }
            return true;
        case 0x20:
        case 0x28:
        case 0x30:
            return true; // W1C on idle status
        case 0x4c:
            config = value;
            return true;
        }
        return false;
    }
};
} // namespace iop
