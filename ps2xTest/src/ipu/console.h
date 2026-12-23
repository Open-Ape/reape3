// What a program does with the chip, and what the specification says must come out.
#pragma once

#include "check.h"

#include "ipu.h"
#include "stream.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numbers>
#include <vector>

inline constexpr std::uint32_t command_register = 0x10002000, control_register = 0x10002010,
                               position_register = 0x10002020, top_register = 0x10002030, from_channel = 0x1000B000,
                               to_channel = 0x1000B400;
inline constexpr std::uint32_t busy_bit = 1u << 31, error_bit = 1u << 14, start_code_bit = 1u << 15;
inline constexpr std::uint32_t matrix_at = 0x1000, stream_at = 0x10000, output_at = 0x80000; // in main memory

using Samples = ipu::Macroblock<std::int16_t>;
using Matrix = std::array<std::uint8_t, 64>; // in the order of the stream, which is always the zigzag

struct Console {
    std::vector<std::uint8_t> main = std::vector<std::uint8_t>(1 << 20);
    std::array<std::uint8_t, 0x4000> scratchpad{};
    ipu::Chip chip{{main, scratchpad}};

    [[nodiscard]] std::uint32_t read(std::uint32_t address) const { return chip.read(address); }
    [[nodiscard]] bool has(std::uint32_t bit) const { return read(control_register) & bit; }
    [[nodiscard]] bool busy() const { return has(busy_bit); }
    void write(std::uint32_t address, std::uint32_t value) { chip.write(address, value); }
    void command(std::uint32_t value) { write(command_register, value); }
    void transfer(std::uint32_t channel, std::uint32_t address, std::uint32_t quadwords) {
        write(channel + 0x10, address);
        write(channel + 0x20, quadwords);
        write(channel, 0x100);
    }
    // Lays bytes into memory, with zeros behind them, and tells how many quadwords they are.
    std::uint32_t lay(const std::vector<std::uint8_t>& bytes) {
        const auto quadwords = static_cast<std::uint32_t>(bytes.size() + 15) / 16;
        CHECK(stream_at + (quadwords + 1) * 16 <= output_at);
        std::fill_n(main.begin() + stream_at, (quadwords + 1) * 16, std::uint8_t{0});
        std::ranges::copy(bytes, main.begin() + stream_at);
        return quadwords;
    }
    void start(const Bits& stream) {
        const auto quadwords = lay(stream.bytes);
        command(0);
        transfer(to_channel, stream_at, quadwords + 1);
    }
    void load_matrices(const Matrix& intra, const Matrix& other) {
        for (const auto* matrix : {&intra, &other}) {
            std::ranges::copy(*matrix, main.begin() + matrix_at);
            command(0);
            transfer(to_channel, matrix_at, 4);
            command(matrix == &intra ? 0x50000000 : 0x58000000);
            CHECK(!busy());
        }
    }
    template <class T>
    [[nodiscard]] T result() const {
        T value;
        std::memcpy(&value, &main[output_at], sizeof value);
        return value;
    }
};

struct Block {
    int dc = 0; // the whole value, for intra blocks
    std::vector<Coefficient> rest;
};
struct Coded {
    bool intra = true, field = false;
    unsigned scale_code = 1;
    int pattern = 63;
    std::array<Block, 6> blocks;
};

// The specification once more, in the plainest way: coefficients of one block, by place.
inline std::array<int, 64> dequantize(const Block& block, const Coded& coded, const Settings& with, const Matrix& matrix) {
    static constexpr int uneven[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12, 14, 16, 18,  20,  22,
                                       24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};
    const int scale = with.uneven ? uneven[coded.scale_code] : static_cast<int>(coded.scale_code) * 2;
    std::array<int, 64> values{};
    std::size_t index = 0;
    int sum = 0;
    if (coded.intra) values[0] = sum = block.dc << (3 - with.precision), index = 1;
    for (const auto [run, level] : block.rest) {
        index += static_cast<std::size_t>(run);
        const auto place = (with.alternate ? ipu::alternate_scan : ipu::zigzag_scan)[index++];
        const int weight = matrix[static_cast<std::size_t>(std::ranges::find(ipu::zigzag_scan, place) - ipu::zigzag_scan.begin())];
        const int sign = level > 0 ? 1 : -1;
        int value = (2 * level + (coded.intra ? 0 : sign)) * scale * weight / 32;
        if (with.mpeg1 && value % 2 == 0 && value) value -= value > 0 ? 1 : -1;
        value = std::clamp(value, -2048, 2047);
        values[place] = value;
        sum += value;
    }
    if (!with.mpeg1 && sum % 2 == 0) values[63] += values[63] % 2 ? -1 : 1;
    return values;
}

// Compares a macroblock with the sum of cosines from the textbook. A sum so close to a half that the last digits decide
// may go either way.
inline void check_samples(const Samples& got, const Coded& coded, const Settings& with, const Matrix& matrix) {
    static const auto cosines = [] {
        std::array<std::array<double, 8>, 8> table;
        for (std::size_t place = 0; place < 8; ++place)
            for (std::size_t frequency = 0; frequency < 8; ++frequency)
                table[place][frequency] = (frequency ? 0.5 : std::numbers::sqrt2 / 4) *
                                          std::cos(static_cast<double>((2 * place + 1) * frequency) * std::numbers::pi / 16);
        return table;
    }();
    const int lowest = coded.intra ? 0 : -256;
    for (std::size_t number = 0; number < 6; ++number) {
        std::array<int, 64> values{};
        if (coded.pattern >> (5 - number) & 1) values = dequantize(coded.blocks[number], coded, with, matrix);
        for (std::size_t y = 0; y < 8; ++y)
            for (std::size_t x = 0; x < 8; ++x) {
                double exact = 0;
                for (std::size_t v = 0; v < 8; ++v)
                    for (std::size_t u = 0; u < 8; ++u) exact += values[8 * v + u] * cosines[y][v] * cosines[x][u];
                const auto whole = [&](double nearly) {
                    return std::clamp(static_cast<int>(std::floor(exact + 0.5 + nearly)), lowest, 255);
                };
                const auto line = coded.field ? 2 * y + number / 2 : 8 * (number / 2) + y;
                const int sample = got[number < 4 ? 16 * line + 8 * (number % 2) + x : 64 * number + 8 * y + x];
                CHECK(sample == whole(-1e-7) || sample == whole(1e-7));
            }
    }
}
