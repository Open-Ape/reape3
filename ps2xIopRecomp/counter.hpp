#pragma once
#include <cstdint>
#include <array>

namespace iop {
enum class Blank {
    horizontal,
    vertical
};
class Counter {
    using U = std::uint32_t;
    U count{}, mode{0x400}, target{}, phase{};
    bool high{}, fired{}, started{};

  public:
    static constexpr unsigned index(U p) {
        if (!(p & 3) && (p & 15) <= 8) {
            if (p - 0x1f801100 < 0x30)
                return (p - 0x1f801100) / 16;
            if (p - 0x1f801480 < 0x30)
                return (p - 0x1f801480) / 16 + 3;
        }
        return 6;
    }
    U peek(U p) const {
        switch (p & 15) {
        case 0:
            return count;
        case 4:
            return mode;
        default:
            return target;
        }
    }
    void acknowledge() {
        mode &= ~0x1800u;
    }
    void store(U p, U value) {
        if (index(p) < 3)
            value &= 65535;
        switch (p & 15) {
        case 0:
            count = value;
            phase = 0;
            break;
        case 4:
            mode = (value & 0x63ff) | 0x400;
            count = phase = 0;
            fired = started = false;
            break;
        default:
            target = value;
        }
    }
    void gate(bool blank) {
        if (blank && !high && (mode & 1)) {
            const auto selection = (mode >> 1) & 3;
            if (selection == 1 || selection == 2)
                count = phase = 0;
            if (selection == 3)
                started = true;
        }
        high = blank;
    }
    U step(unsigned i, bool external = false) {
        const bool gated = i == 0 || i == 1 || i == 3;
        if (external != (gated && (mode & 256) != 0))
            return 0;
        if (mode & 1) {
            const auto selection = (mode >> 1) & 3;
            if (gated
                    ? ((selection == 0 && high) || (selection == 2 && !high) || (selection == 3 && !started))
                    : (selection == 0 || selection == 3))
                return 0;
        }
        constexpr U rates[] = {1, 8, 16, 256};
        const U rate = i >= 4 ? rates[(mode >> 13) & 3] : (i == 2 && (mode & 512) ? 8u : 1u);
        if (++phase < rate)
            return 0;
        phase = 0;
        count = (count + 1) & (i < 3 ? 65535u : ~0u);
        const bool overflow = count == 0, match = count == target;
        if (match) {
            mode |= 0x800;
            if (mode & 8)
                count = 0;
        }
        if (overflow)
            mode |= 0x1000;
        if (!((match && (mode & 16)) || (overflow && (mode & 32))) || (fired && !(mode & 64)))
            return 0;
        fired = true;
        if (mode & 128) {
            mode ^= 0x400;
            if (mode & 0x400)
                return 0;
        }
        return 1u << (i < 3 ? i + 4 : i + 11);
    }
};
} // namespace iop
