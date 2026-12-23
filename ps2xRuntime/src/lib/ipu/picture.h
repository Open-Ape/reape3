// From coefficients to samples, and from samples to colours.
#pragma once

#include <array>
#include <cstdint>

namespace ipu {

// Inverse cosine transform of 8 x 8 coefficients, `coefficients[8 * down + across]`. The results are the exact values
// rounded to the nearest whole number, halves upwards, and limited to -256 ... 255.
void inverse_transform(const std::array<std::int16_t, 64>& coefficients, std::array<std::int16_t, 64>& samples);

// A macroblock: 16 x 16 luma, then 8 x 8 Cb, then 8 x 8 Cr.
template <class T>
using Macroblock = std::array<T, 256 + 64 + 64>;
using Rgb32 = std::array<std::uint8_t, 16 * 16 * 4>; // red, green, blue, alpha
using Rgb16 = std::array<std::uint16_t, 16 * 16>;    // 5 bits each from red on, alpha in the top bit
using Index4 = std::array<std::uint8_t, 16 * 16 / 2>; // the left pixel of each pair in the low half

// Colours below a threshold in all three parts: transparent black, or translucent (alpha 0x40 instead of 0x80).
struct Thresholds {
    int transparent = 0, translucent = 0;
};

template <class T>
void convert(const Macroblock<T>& from, const Thresholds& thresholds, bool signed_colours, Rgb32& to);
void reduce(const Rgb32& from, bool dither, Rgb16& to);
void reduce(const Rgb16& from, const std::array<std::uint16_t, 16>& palette, Index4& to); // the nearest colour of each

} // namespace ipu
