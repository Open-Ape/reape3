#pragma once
#include "dma.hpp"
#include "../ps2xIOP/src/emulator/devices/mechacon.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace iop {
enum class MechaCon { unknown, us77001 };
struct DriveProfile {
    MechaCon model{};
    std::optional<std::chrono::sys_seconds> utc{};
};

// The owner keeps the read-only ISO lease alive across machine resets.
class Drive {
    using U = std::uint32_t;
    using Byte = std::uint8_t;
    using Block = std::array<Byte, 16>;
    std::span<const Byte> iso;
    DriveProfile profile;
    static constexpr U ticksPerSecond = 36864000;
    std::array<Byte, 11> args{};
    enum class Phase { idle, seek, read, finish };
    Phase phase{};
    U used{}, error{}, reason{}, ncommand{}, pendingError{};
    U delay{}, period{}, sectors{}, offset{};
    std::size_t sector{};
    std::array<Block, 13> config{};
    std::array<Byte, 3> parameters{};
    Block result{};
    U taken{}, length{}, count{}, remaining{}, index{};
    bool opened{};
    Byte sticky{};
    U command{};
    static constexpr U nport = 0x1f402004, sport = 0x1f402014, data = 0x1f402018;

    U argument(unsigned i) const {
        return U{args[i]} | (U{args[i + 1]} << 8) | (U{args[i + 2]} << 16) | (U{args[i + 3]} << 24);
    }
    Byte status() const {
        if (phase == Phase::seek)
            return 0x12;
        if (phase == Phase::read)
            return 0x06;
        return iso.empty() ? 0 : 0x0a;
    }
    void transition(Phase next) {
        phase = next;
        sticky |= status();
    }
    void finish(U code) {
        pendingError = code;
        transition(Phase::finish);
    }
    bool start(U cmd) {
        if (phase != Phase::idle || cmd != 6)
            return false;
        ncommand = cmd;
        error = 0;
        const auto countBytes = used;
        used = 0;
        sector = argument(0);
        sectors = argument(4);
        offset = 0;
        const U speed = args[9] & 0x3f;
        if (iso.empty())
            finish(0x12);
        else if (countBytes != args.size() || args[10] || speed > 3)
            finish(0x22);
        else if (!sectors)
            finish(0x21);
        else if (sector >= iso.size() / 2048)
            finish(0x30);
        else {
            // Nominal DVD sector interval. Drive rotation and seek timing
            // are uncalibrated. Each sector still needs 512 DMA grants.
            const U multiplier = speed == 1 ? 1 : speed == 2 ? 2 : 4;
            period = ticksPerSecond / (675 * multiplier);
            delay = period;
            transition(Phase::seek);
        }
        return true;
    }

    static Byte bcd(std::int64_t n) {
        return static_cast<Byte>(n / 10 * 16 + n % 10);
    }
    bool readClock(std::uint64_t cycle) {
        using namespace std::chrono;
        if (!profile.utc)
            return false;
        const auto local = *profile.utc + hours{9} + seconds{cycle / ticksPerSecond};
        const auto day = floor<days>(local);
        const year_month_day date{day};
        const hh_mm_ss time{local - day};
        result = {0, bcd(time.seconds().count()), bcd(time.minutes().count()), bcd(time.hours().count()),
                  0, bcd(unsigned(date.day())), bcd(unsigned(date.month())), bcd(int(date.year()) % 100)};
        return reply(8, 8);
    }
    bool reply(U cmd, U size) {
        command = cmd;
        count = taken = 0;
        length = size;
        return true;
    }
    bool subcommand(U cmd, std::uint64_t cycle) {
        if (opened != (cmd == 0x41 || cmd == 0x43))
            return false;
        switch (cmd) {
        case 3:
            if (count != 1 || parameters[0] != 0 || profile.model != MechaCon::us77001)
                return false;
            // sceCdMV wire order for the retail US M chassis. See the documented profile.
            result = {0x01, 0x06, 0x0a, 0x00};
            return reply(cmd, 4);
        case 5:
            if (count)
                return false;
            sticky = status() & 1; // Retain only the current tray-open bit.
            break;
        case 8:
            return !count && readClock(cycle);
        case 0x40: {
            constexpr U start[] = {0, 4, 6, 13};
            const U group = parameters[1];
            if (count != 3 || parameters[0] || group >= 3 || !parameters[2] ||
                parameters[2] > start[group + 1] - start[group])
                return false;
            index = start[group];
            remaining = parameters[2];
            opened = true;
            break;
        }
        case 0x41:
            if (count || !remaining)
                return false;
            result = config[index++];
            --remaining;
            return reply(cmd, 16);
        case 0x43:
            if (count)
                return false;
            opened = false;
            break;
        default:
            if (profile.model != MechaCon::us77001 || !ps2x::iop::detail::MechaCon::cancelsPowerOff(cmd, count))
                return false;
            break;
        }
        result[0] = 0;
        return reply(cmd, 1);
    }

  public:
    void configure(DriveProfile hardware) {
        profile = hardware;
    }
    bool mount(std::span<const Byte> bytes) {
        if (!iso.empty() || phase != Phase::idle || bytes.empty() || bytes.size() % 2048)
            return false;
        iso = bytes;
        sticky = status();
        return true;
    }
    void reset() {
        const auto media = iso;
        const auto hardware = profile;
        *this = {};
        iso = media;
        profile = hardware;
        sticky = status();
    }
    U tick() {
        if (phase == Phase::seek && !--delay)
            transition(Phase::read);
        if (phase != Phase::finish)
            return 0;
        transition(Phase::idle);
        error = pendingError;
        const bool edge = !reason;
        reason |= 1;
        return edge ? 4u : 0u;
    }
    std::optional<DmaRequest> request() const {
        if (phase != Phase::read)
            return {};
        U word;
        std::memcpy(&word, iso.data() + sector * 2048 + offset, sizeof word);
        return DmaRequest{3, word};
    }
    void accept() {
        offset += 4;
        if (offset != 2048)
            return;
        offset = 0;
        if (!--sectors)
            finish(0);
        else if (++sector == iso.size() / 2048)
            finish(0x32);
        else {
            delay = period;
            transition(Phase::seek);
        }
    }
    void abort() {
        if (phase != Phase::idle)
            finish(1);
    }
    static bool owns(U p) {
        return p - nport <= 8 || p == sport || p == data;
    }
    std::optional<U> read(U p, U mask) {
        if (p == nport && mask == 255)
            return ncommand;
        if (p == nport && mask == 0xff0000) {
            const auto value = error;
            error = 0;
            return value << 16;
        }
        if (p == nport + 4 && mask == 0xff)
            return reason;
        if (p == nport + 8 && mask == 0xff000000)
            return iso.empty() ? 0u : 0x14000000u;
        if (p == nport + 4 && mask == 0xff0000)
            return U{status()} << 16;
        if (p == nport + 4 && mask == 0xff000000)
            return U{sticky} << 24;
        if (p == nport && mask == 0xff00)
            return phase == Phase::idle ? (error ? 0x4d00u : 0x4c00u) : 0x8c00u;
        if (p == sport && mask == 0xff0000)
            return command << 16;
        if (p == sport && mask == 0xff000000)
            return taken == length ? 0x40000000 : 0;
        if (p == data && mask == 255)
            return taken < length ? result[taken++] : 0u;
        return {};
    }
    bool store(U p, U value, U mask, std::uint64_t cycle) {
        if (p == nport && mask == 255)
            return start(value & 255);
        if (p == nport && mask == 0xff000000) {
            abort();
            return true;
        }
        if (p == nport && mask == 0xff0000)
            return (value & mask) == 0x800000; // only the observed HOWTO mode
        if (p == nport + 4 && mask == 0xff) {
            reason &= ~value;
            return true;
        }
        if (p == nport && mask == 0xff00 && phase == Phase::idle && used < args.size()) {
            args[used++] = static_cast<Byte>(value >> 8);
            return true;
        }
        if (p != sport || taken != length)
            return false;
        if (mask == 0xff000000 && count < parameters.size()) {
            parameters[count++] = static_cast<Byte>(value >> 24);
            return true;
        }
        return mask == 0xff0000 && subcommand((value >> 16) & 255, cycle);
    }
};
} // namespace iop
