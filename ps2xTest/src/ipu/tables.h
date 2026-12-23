// The tables of ISO/IEC 13818-2 once more, as numbers: all codes of a table one behind the other, in the order of their
// values. The encoder of these tests takes its codes from the chip and would not notice a wrong one.
#pragma once

#include "check.h"

#include "codes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

class Packed {
public:
    explicit Packed(std::string_view digits) : digits_(digits) {}
    template <class Table>
    void expect(Table&& table, int value, int run = 0) {
        const ipu::Code code = table(look());
        CHECK(code.length && code.value == value && code.run == run);
        at_ += code.length;
    }
    [[nodiscard]] std::size_t used() const { return at_; } // bits

private:
    [[nodiscard]] std::uint32_t look() const { // the next 16 bits
        std::uint32_t value = 0;
        for (auto i = at_; i < at_ + 16; ++i) {
            const char digit = i / 4 < digits_.size() ? digits_[i / 4] : '0';
            const int number = digit <= '9' ? digit - '0' : digit - 'A' + 10;
            value = value << 1 | (static_cast<std::uint32_t>(number) >> (3 - i % 4) & 1);
        }
        return value;
    }
    std::string_view digits_;
    std::size_t at_ = 0;
};

inline void check_tables() {
    // B-1: 1 to 33, filling, escape
    Packed increments(
        "B46431070C161412100E0C0B82C0A8280982408C1102104007C0F01D03806C0D01903003C040");
    for (int i = 1; i <= 33; ++i) increments.expect(ipu::address_increment, i);
    increments.expect(ipu::address_increment, ipu::stuffing);
    increments.expect(ipu::address_increment, ipu::increment_escape);
    CHECK(increments.used() == 301);

    // B-2 to B-4: quantizer 16, forward 8, backward 4, pattern 2, intra 1
    const auto types = [](unsigned picture, std::string_view digits, std::size_t size, auto... values) {
        Packed codes(digits);
        for (const int value : {values...})
            codes.expect([=](std::uint32_t bits) { return ipu::macroblock_type(picture, bits); }, value);
        CHECK(codes.used() == size);
    };
    types(1, "A0", 3, 1, 17);
    types(2, "1A608440", 27, 1, 2, 8, 10, 17, 18, 26);
    types(3, "1A6476084188", 46, 1, 4, 6, 8, 10, 12, 14, 17, 22, 26, 30);

    // B-10 and B-11
    Packed motions(
        "03206C0E81F04208C130541707090B0E3374420C14100C0B028090220400780E01A030");
    for (int i = -16; i <= 16; ++i) motions.expect(ipu::motion_code, i);
    CHECK(motions.used() == 279);
    Packed dual_primes("D0");
    for (int i = -1; i <= 1; ++i) dual_primes.expect(ipu::dual_prime, i);

    // B-9
    Packed patterns(
        "00AD26E97263F85890F4C6C5C4ECA911D88C8A889E1E1A037858381E8A101C3838300501814107050301A4342C24D090502B02"
        "01009D4830");
    for (int i = 0; i < 64; ++i) patterns.expect(ipu::coded_pattern, i);
    CHECK(patterns.used() == 446);

    // B-12 and B-13
    Packed luma("83777BEFDFDFEFF8"), chroma("1B77BEFDFDFEFFBFF0");
    for (int i = 0; i < 12; ++i) {
        luma.expect([](std::uint32_t bits) { return ipu::dc_size(true, bits); }, i);
        chroma.expect([](std::uint32_t bits) { return ipu::dc_size(false, bits); }, i);
    }
    CHECK(luma.used() == 61 && chroma.used() == 68);

    // B-14 and B-15: for each run the values from 1 on, then the end of a block and the escape
    Packed zero(
        "D0A1898840A01D01801301000D0064030017007C01E007401C006C01A0064018005C0160054014004C01200440100030005C00"
        "B00150028004C00900110020C62503006C02C015003E007800E801C0036006800C800980090008800828402C05002872401C00"
        "9980F0121C090090A03C0028200A870110A0112700811800D11000C90000C01C002E06800B010002A03E03403202E02C01F00F"
        "007403801B001F001E001D001C001B81");
    Packed one(
        "B3F3A289EFE11917D7DFF7F803E00F003A00E003600D003200C002E00B002A00A002600900220080018002E005800A80140026"
        "0048008801046F24E4001600A801F003C007400E001B00340064004C004800440040A1FF00C00A1C9807002637E8090E040090"
        "601E00140802A14047C0047D00408400689400649000600A002E070016034005407C06806405C05803E01E00E8070036003E00"
        "3C003A00380036C080");
    static constexpr int largest[32] = {40, 18, 5, 4, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2,
                                        2,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    for (int run = 0; run < 32; ++run)
        for (int value = 1; value <= largest[run]; ++value) {
            zero.expect(ipu::table_zero, value, run);
            one.expect(ipu::table_one, value, run);
        }
    for (const int mark : {ipu::end_of_block, ipu::escape}) {
        zero.expect(ipu::table_zero, 0, mark);
        one.expect(ipu::table_one, 0, mark);
    }
    CHECK(zero.used() == 1352 && one.used() == 1289);

    // The scans: along the diagonals, up and down in turn, and figure 7-3.
    std::size_t next = 0;
    for (int sum = 0; sum < 15; ++sum)
        for (int i = 0; i <= sum; ++i) {
            const int down = sum % 2 ? i : sum - i, across = sum - down;
            if (down < 8 && across < 8) CHECK(ipu::zigzag_scan[next++] == 8 * down + across);
        }
    static constexpr std::array<std::array<std::size_t, 8>, 8> alternate = {{{0, 4, 6, 20, 22, 36, 38, 52},
                                                                             {1, 5, 7, 21, 23, 37, 39, 53},
                                                                             {2, 8, 19, 24, 34, 40, 50, 54},
                                                                             {3, 9, 18, 25, 35, 41, 51, 55},
                                                                             {10, 17, 26, 30, 42, 46, 56, 60},
                                                                             {11, 16, 27, 31, 43, 47, 57, 61},
                                                                             {12, 15, 28, 32, 44, 48, 58, 62},
                                                                             {13, 14, 29, 33, 45, 49, 59, 63}}};
    for (std::size_t place = 0; place < 64; ++place) CHECK(ipu::alternate_scan[alternate[place / 8][place % 8]] == place);
}
