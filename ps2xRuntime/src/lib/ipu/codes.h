// The variable-length codes of MPEG-1 and MPEG-2 video (ISO/IEC 13818-2, annex B).
#pragma once

#include <array>
#include <cstdint>

namespace ipu {

struct Code {
    std::int8_t value = 0;
    std::uint8_t run = 0;    // coefficients only: zeros before this one, or one of the two below
    std::uint8_t length = 0; // in bits; 0: there is no such code
};
inline constexpr std::uint8_t end_of_block = 64, escape = 65;

// Every lookup takes the next 16 bits of the stream.

// Longest code of each table but the coefficients, whose longest is 16.
inline constexpr unsigned longest_increment = 11, longest_type = 6, longest_motion = 11, longest_dual_prime = 2,
                          longest_pattern = 9, longest_dc_size = 10;

inline constexpr int stuffing = 34, increment_escape = 35;
[[nodiscard]] Code address_increment(std::uint32_t bits);

// Bits of a macroblock type
inline constexpr int type_intra = 1, type_pattern = 2, type_backward = 4, type_forward = 8, type_quantizer = 16;
// `picture`: 1 I, 2 P, 3 B, 4 D
[[nodiscard]] Code macroblock_type(unsigned picture, std::uint32_t bits);

[[nodiscard]] Code motion_code(std::uint32_t bits); // with the sign
[[nodiscard]] Code dual_prime(std::uint32_t bits);
[[nodiscard]] Code coded_pattern(std::uint32_t bits);
[[nodiscard]] Code dc_size(bool luma, std::uint32_t bits);

// Coefficients, without the sign that follows the code. Codes of more than ten bits begin with seven zeros.
class Coefficients {
public:
    [[nodiscard]] const Code& operator()(std::uint32_t bits) const {
        return bits >= 0x200 ? short_[bits >> 6] : long_[bits];
    }
    std::array<Code, 1024> short_{};
    std::array<Code, 512> long_{};
};
extern const Coefficients table_zero, table_one; // B-14, and B-15 for intra blocks where the picture asks for it

// The order in which coefficients are sent, as places in a block of eight rows.
extern const std::array<std::uint8_t, 64> zigzag_scan, alternate_scan;

} // namespace ipu
