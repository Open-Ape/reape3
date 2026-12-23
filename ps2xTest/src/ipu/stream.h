// A small encoder: writes the pieces of an MPEG stream that the chip reads.
#pragma once

#include "codes.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

struct Bits {
    std::vector<std::uint8_t> bytes;
    unsigned used = 0; // of the last byte

    void put(std::uint32_t value, unsigned count) {
        while (count--) {
            if (!used) bytes.push_back(0);
            if (value >> count & 1) bytes.back() = static_cast<std::uint8_t>(bytes.back() | 0x80 >> used);
            used = (used + 1) % 8;
        }
    }
    void start_code(std::uint8_t kind) {
        used = 0;
        put(0x100u | kind, 32);
    }
    [[nodiscard]] std::size_t size() const { return bytes.size() * 8 - (8 - used) % 8; }
};

struct Written {
    std::uint32_t bits = 0;
    unsigned length = 0;
};
using Codes = std::map<std::pair<int, int>, Written>; // by run and value

// Turns a table for reading round.
template <class Table>
Codes codes_of(Table&& table) {
    Codes codes;
    for (std::uint32_t bits = 0; bits < 0x10000; ++bits) {
        const ipu::Code code = table(bits);
        if (code.length) codes[{code.run, code.value}] = {bits >> (16 - code.length), code.length};
    }
    return codes;
}

struct Settings {
    bool mpeg1 = false, alternate = false, intra_codes = false, uneven = false;
    unsigned precision = 0;
    [[nodiscard]] std::uint32_t control() const {
        return precision << 16 | std::uint32_t{alternate} << 20 | std::uint32_t{intra_codes} << 21 |
               std::uint32_t{uneven} << 22 | std::uint32_t{mpeg1} << 23;
    }
};

struct Coefficient {
    int run, level; // zeros before it, and its value
};

class Encoder {
public:
    explicit Encoder(Settings with) : settings(with) {}

    void increment(int value) {
        static const auto codes = codes_of(ipu::address_increment);
        for (; value > 33; value -= 33) put(codes.at({0, ipu::increment_escape}));
        put(codes.at({0, value}));
    }
    void intra_type(bool new_scale) { new_scale ? stream.put(1, 2) : stream.put(1, 1); }
    void pattern(int value) {
        static const auto codes = codes_of(ipu::coded_pattern);
        put(codes.at({0, value}));
    }
    void dc(bool luma, int difference) {
        static const auto lumas = codes_of([](std::uint32_t bits) { return ipu::dc_size(true, bits); });
        static const auto chromas = codes_of([](std::uint32_t bits) { return ipu::dc_size(false, bits); });
        unsigned size = 0;
        for (int rest = difference < 0 ? -difference : difference; rest; rest >>= 1) ++size;
        put((luma ? lumas : chromas).at({0, static_cast<int>(size)}));
        stream.put(static_cast<std::uint32_t>(difference > 0 ? difference : difference + (1 << size) - 1), size);
    }
    void coefficients(const std::vector<Coefficient>& block, bool intra) {
        static const auto zero = codes_of(ipu::table_zero), one = codes_of(ipu::table_one);
        const auto& codes = intra && settings.intra_codes && !settings.mpeg1 ? one : zero;
        bool first = !intra;
        for (const auto [run, level] : block) {
            const bool negative = level < 0;
            const int size = negative ? -level : level;
            const auto bits = static_cast<std::uint32_t>(level);
            const auto code = codes.find({run, size});
            if (first && run == 0 && size == 1) {
                stream.put(1, 1);
                stream.put(negative, 1);
            } else if (code != codes.end()) {
                put(code->second);
                stream.put(negative, 1);
            } else {
                put(codes.at({ipu::escape, 0}));
                stream.put(static_cast<std::uint32_t>(run), 6);
                if (!settings.mpeg1) stream.put(bits & 0xFFF, 12);
                else if (size < 128) stream.put(bits & 0xFF, 8);
                else stream.put((negative ? 0x8000u : 0u) | (bits & 0xFF), 16);
            }
            first = false;
        }
        put(codes.at({ipu::end_of_block, 0}));
    }

    Settings settings;
    Bits stream;

private:
    void put(const Written& code) { stream.put(code.bits, code.length); }
};
