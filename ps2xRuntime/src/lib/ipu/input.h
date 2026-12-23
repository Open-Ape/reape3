// What the chip has fetched but not used yet.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace ipu {

// A FIFO of eight quadwords, and behind it the one or two that the decoder works on. All of them lie in one row here.
class Input {
public:
    static constexpr unsigned fifo_size = 8;

    void clear(unsigned position) {
        first_ = last_ = 0;
        position_ = position;
        std::memset(bytes_.data(), 0, 32); // look() may reach into the second quadword
    }

    // Bit position in the first quadword that the decoder holds.
    [[nodiscard]] unsigned position() const { return position_; }
    // Quadwords with the decoder. It always wants to see the next 32 bits. When exactly the console's chip takes the
    // second one is not known; programs only use the sum with queued().
    [[nodiscard]] unsigned held() const { return std::min(last_ - first_, position_ > 128 - 32 ? 2u : 1u); }
    [[nodiscard]] unsigned queued() const { return last_ - first_ - held(); }
    [[nodiscard]] unsigned available() const { // bits
        const auto all = (last_ - first_) * 128;
        return all > position_ ? all - position_ : 0;
    }

    // The next 32 bits. Those that have not come yet are zero.
    [[nodiscard]] std::uint32_t look() const {
        const auto* at = &bytes_[first_ * 16 + position_ / 8];
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 5; ++i) value = value << 8 | at[i];
        return static_cast<std::uint32_t>(value >> (8 - position_ % 8));
    }
    void skip(unsigned bits) { // at most available()
        position_ += bits;
        first_ += position_ / 128;
        position_ %= 128;
    }

    void add(const std::uint8_t* from, unsigned quadwords) { // at most fifo_size - queued()
        if (last_ + quadwords > room) {
            std::memmove(bytes_.data(), &bytes_[first_ * 16], (last_ - first_) * 16);
            last_ -= first_;
            first_ = 0;
        }
        std::memcpy(&bytes_[last_ * 16], from, quadwords * 16);
        last_ += quadwords;
        std::memset(&bytes_[last_ * 16], 0, 16);
    }

private:
    static constexpr unsigned room = 256;
    std::array<std::uint8_t, (room + 2) * 16> bytes_{};
    unsigned first_ = 0, last_ = 0; // quadwords
    unsigned position_ = 0;
};

} // namespace ipu
