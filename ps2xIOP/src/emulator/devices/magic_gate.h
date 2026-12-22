#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ps2x::iop::detail::mg
{
    using Block = std::array<uint8_t, 8>;
    using Key = std::array<uint8_t, 16>;
    using Message = std::array<uint8_t, 24>;

    // The emulated devices share only a synthetic manufacturing profile.
    // Each sees the other device's nonces exclusively via the guest.
    bool random(Block &block) noexcept;
    bool derive(const Block &iv, const Block &seed, Key &key) noexcept;
    bool encrypt(const Key &key, Message &message) noexcept;
    bool decrypt(const Key &key, Message &message) noexcept;
}
