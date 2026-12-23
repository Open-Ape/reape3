#include "picture.h"

#include <algorithm>
#include <utility>

namespace ipu {
namespace {

using Block = std::array<std::array<double, 8>, 8>;

// Eight transforms of eight values side by side: `in[frequency][lane]` to `out[place][lane]`. The values are too large by
// the square root of 8. With that scale the first and the fifth cosine are exactly 1, so that sums which end in a half,
// a frequent case, come out exact.
void transform(const Block& in, Block& out) {
    // cos(n * pi / 16) * sqrt(2)
    constexpr double c1 = 1.3870398453221474618, c2 = 1.3065629648763765279, c3 = 1.1758756024193587170,
                     c5 = 0.78569495838710218128, c6 = 0.54119610014619698440, c7 = 0.27589937928294301234;
    for (std::size_t i = 0; i < 8; ++i) {
        const double sum = in[0][i] + in[4][i], difference = in[0][i] - in[4][i];
        const double far = in[2][i] * c2 + in[6][i] * c6, near = in[2][i] * c6 - in[6][i] * c2;
        const double even0 = sum + far, even1 = difference + near, even2 = difference - near, even3 = sum - far;
        const double a = in[1][i], b = in[3][i], c = in[5][i], d = in[7][i];
        const double odd0 = (a * c1 + b * c3) + (c * c5 + d * c7);
        const double odd1 = (a * c3 - b * c7) - (c * c1 + d * c5);
        const double odd2 = (a * c5 - b * c1) + (c * c7 + d * c3);
        const double odd3 = (a * c7 - b * c5) + (c * c3 - d * c1);
        out[0][i] = even0 + odd0;
        out[1][i] = even1 + odd1;
        out[2][i] = even2 + odd2;
        out[3][i] = even3 + odd3;
        out[4][i] = even3 - odd3;
        out[5][i] = even2 - odd2;
        out[6][i] = even1 - odd1;
        out[7][i] = even0 - odd0;
    }
}

[[nodiscard]] int limited(int value) { return std::clamp(value, 0, 255); }

} // namespace

void inverse_transform(const std::array<std::int16_t, 64>& coefficients, std::array<std::int16_t, 64>& samples) {
    Block in, half, turned;
    for (std::size_t down = 0; down < 8; ++down)
        for (std::size_t across = 0; across < 8; ++across) in[down][across] = coefficients[8 * down + across];
    transform(in, half);
    for (std::size_t y = 0; y < 8; ++y)
        for (std::size_t across = 0; across < 8; ++across) turned[across][y] = half[y][across];
    transform(turned, in);
    // Moved above zero, where cutting off the fraction rounds down. No sum of 64 coefficients gets below -65536.
    constexpr double up = 65536;
    std::array<std::array<int, 8>, 8> whole;
    for (std::size_t x = 0; x < 8; ++x)
        for (std::size_t y = 0; y < 8; ++y) whole[x][y] = static_cast<int>(in[x][y] * 0.125 + (up + 0.5));
    for (std::size_t y = 0; y < 8; ++y)
        for (std::size_t x = 0; x < 8; ++x)
            samples[8 * y + x] = static_cast<std::int16_t>(std::clamp(whole[x][y] - static_cast<int>(up), -256, 255));
}

// The factors, in 128ths: 1.164 for luma; 1.594, -0.813, -0.391 and 2.016 for the colours.
template <class T>
void convert(const Macroblock<T>& from, const Thresholds& thresholds, bool signed_colours, Rgb32& to) {
    auto* at = to.data();
    for (std::size_t y = 0; y < 16; ++y)
        for (std::size_t x = 0; x < 16; ++x, at += 4) {
            const auto colour = y / 2 * 8 + x / 2;
            const int luma = 0x95 * std::max(from[16 * y + x] - 16, 0) >> 6;
            const int cb = from[256 + colour] - 128, cr = from[320 + colour] - 128;
            int red = limited((luma + (0xCC * cr >> 6) + 1) >> 1);
            int green = limited((luma + (-0x68 * cr >> 6) + (-0x32 * cb >> 6) + 1) >> 1);
            int blue = limited((luma + (0x102 * cb >> 6) + 1) >> 1);
            int alpha = 0x80;
            const int highest = std::max({red, green, blue});
            if (highest < thresholds.transparent) red = green = blue = alpha = 0;
            else if (highest < thresholds.translucent) alpha = 0x40;
            const int flip = signed_colours ? 0x80 : 0;
            at[0] = static_cast<std::uint8_t>(red ^ flip);
            at[1] = static_cast<std::uint8_t>(green ^ flip);
            at[2] = static_cast<std::uint8_t>(blue ^ flip);
            at[3] = static_cast<std::uint8_t>(alpha);
        }
}
template void convert(const Macroblock<std::uint8_t>&, const Thresholds&, bool, Rgb32&);
template void convert(const Macroblock<std::int16_t>&, const Thresholds&, bool, Rgb32&);

// The matrix is the GS's usual one. That it is added before the lower bits are cut off, and that the sum is limited, is
// how PCSX2 does it (see README.md); the manual does not say it. The same goes for the bit that alpha becomes.
void reduce(const Rgb32& from, bool dither, Rgb16& to) {
    static constexpr int matrix[4][4] = {{-4, 0, -3, 1}, {2, -2, 3, -1}, {-3, 1, -4, 0}, {3, -1, 2, -2}};
    const auto* at = from.data();
    for (std::size_t y = 0; y < 16; ++y)
        for (std::size_t x = 0; x < 16; ++x, at += 4) {
            const int add = dither ? matrix[y % 4][x % 4] : 0;
            const auto part = [&](std::size_t i) { return static_cast<unsigned>(limited(at[i] + add)) >> 3; };
            const unsigned alpha = at[3] == 0x40 ? 0x8000 : 0;
            to[16 * y + x] = static_cast<std::uint16_t>(part(0) | part(1) << 5 | part(2) << 10 | alpha);
        }
}

// Which of two equally near colours the chip takes is not known; here it is the first.
void reduce(const Rgb16& from, const std::array<std::uint16_t, 16>& palette, Index4& to) {
    const auto nearest = [&](unsigned pixel) {
        std::size_t best = 0;
        int best_distance = 1 << 30;
        for (std::size_t i = 0; i < palette.size(); ++i) {
            int distance = 0;
            for (unsigned shift = 0; shift < 15; shift += 5) {
                const int apart = static_cast<int>(pixel >> shift & 31) - (palette[i] >> shift & 31);
                distance += apart * apart;
            }
            if (distance < best_distance) best = i, best_distance = distance;
        }
        return best;
    };
    for (std::size_t i = 0; i < to.size(); ++i)
        to[i] = static_cast<std::uint8_t>(nearest(from[2 * i]) | nearest(from[2 * i + 1]) << 4);
}

} // namespace ipu
