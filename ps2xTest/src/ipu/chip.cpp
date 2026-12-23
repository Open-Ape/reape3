// Tests that need no data of a game: every stream here is made up.
#include "console.h"
#include "tables.h"

#include <iostream>
#include <iterator>
#include <random>
#include <string>

namespace {

std::mt19937 numbers(1);
int random(int from, int to) { return std::uniform_int_distribution(from, to)(numbers); }
bool coin() { return random(0, 1) == 1; }

Settings make_settings() {
    Settings with;
    with.mpeg1 = random(0, 3) == 0;
    with.alternate = coin();
    with.intra_codes = coin();
    with.uneven = !with.mpeg1 && coin();
    with.precision = with.mpeg1 ? 0u : static_cast<unsigned>(random(0, 2));
    return with;
}

Matrix make_matrix() {
    Matrix matrix;
    for (auto& value : matrix) value = static_cast<std::uint8_t>(random(1, 255));
    return matrix;
}

Coded make_macroblock(const Settings& with, bool intra) {
    Coded coded;
    coded.intra = intra;
    coded.field = coin();
    coded.scale_code = static_cast<unsigned>(random(1, 31));
    coded.pattern = intra ? 63 : random(1, 63);
    for (auto& block : coded.blocks) {
        block.dc = random(0, (256 << with.precision) - 1);
        const int wanted = random(intra ? 0 : 1, random(0, 3) ? 6 : 63);
        for (int place = intra ? 1 : 0, i = 0; i < wanted; ++i) {
            const int run = random(0, 4) ? random(0, 2) : random(0, 40);
            if (place + run > 63) break;
            const int size = random(0, 5) ? random(1, 6) : random(1, with.mpeg1 ? 255 : 2047);
            block.rest.push_back({run, coin() ? size : -size});
            place += run + 1;
        }
        if (!intra && block.rest.empty()) block.rest.push_back({0, 1});
    }
    return coded;
}

void encode(Encoder& to, const Coded& coded, std::array<int, 3>& prediction) {
    if (!coded.intra) to.pattern(coded.pattern);
    for (std::size_t number = 0; number < 6; ++number) {
        if (!(coded.pattern >> (5 - number) & 1)) continue;
        const auto& block = coded.blocks[number];
        if (coded.intra) {
            auto& before = prediction[number < 4 ? 0 : number - 3];
            to.dc(number < 4, block.dc - before);
            before = block.dc;
        }
        to.coefficients(block.rest, coded.intra);
    }
}

std::uint32_t bdec(const Coded& coded, bool reset, std::uint32_t skip) {
    return 0x20000000 | std::uint32_t{coded.intra} << 27 | std::uint32_t{reset} << 26 | std::uint32_t{coded.field} << 25 |
           coded.scale_code << 16 | skip;
}

// Macroblocks of an I picture with their headers, up to the next start code.
struct Slice {
    struct One {
        Coded coded;
        bool reset;         // of the prediction of DC values
        std::uint32_t skip; // bits of the header
    };
    Encoder to;
    std::vector<One> macroblocks;
    bool has_transform_type;
    unsigned scale_code; // of the first one, if it has none of its own
    [[nodiscard]] std::uint32_t idec() const {
        return 0x10000000 | std::uint32_t{has_transform_type} << 24 | scale_code << 16;
    }
};

Slice make_slice(const Settings& with, int count) {
    Slice slice{Encoder(with), {}, coin(), static_cast<unsigned>(random(1, 31))};
    auto& stream = slice.to.stream;
    std::array<int, 3> prediction{};
    unsigned scale_code = slice.scale_code;
    for (int i = 0; i < count; ++i) {
        const auto begin = stream.size();
        auto coded = make_macroblock(with, true);
        const int step = i && random(0, 2) == 0 ? random(1, 80) : 1;
        if (i) slice.to.increment(step);
        const bool new_scale = coin();
        slice.to.intra_type(new_scale);
        if (slice.has_transform_type) stream.put(coded.field, 1);
        else coded.field = false;
        if (new_scale) stream.put(coded.scale_code, 5);
        else coded.scale_code = scale_code;
        scale_code = coded.scale_code;
        const bool reset = !i || step != 1;
        if (reset) prediction.fill(128 << with.precision);
        const auto skip = static_cast<std::uint32_t>(stream.size() - begin);
        encode(slice.to, coded, prediction);
        slice.macroblocks.push_back({std::move(coded), reset, skip});
    }
    stream.put(0, 23);
    stream.start_code(2);
    stream.put(0, 32);
    return slice;
}

// ----

void every_code() {
    const auto check = [](auto table, std::uint32_t kind, std::uint32_t control, std::size_t count) {
        const auto codes = codes_of(table);
        CHECK(codes.size() == count);
        Bits stream;
        for (const auto& [name, code] : codes) stream.put(code.bits, code.length);
        Console console;
        console.write(control_register, control);
        console.start(stream);
        std::uint32_t used = 0;
        for (const auto& [name, code] : codes) {
            console.command(0x30000000 | kind << 26);
            CHECK(!console.busy() && !console.has(error_bit));
            CHECK(console.read(command_register) == ((static_cast<std::uint32_t>(name.second) & 0xFFFF) | code.length << 16));
            used += code.length;
            CHECK((console.read(position_register) & 127) == used % 128);
        }
        CHECK(used == stream.size());
    };
    const auto type = [](unsigned picture) {
        return [=](std::uint32_t bits) { return ipu::macroblock_type(picture, bits); };
    };
    check(ipu::address_increment, 0, 1u << 23, 35);
    check(type(1), 1, 1u << 24, 2);
    check(type(2), 1, 2u << 24, 7);
    check(type(3), 1, 3u << 24, 11);
    check(type(4), 1, 4u << 24, 1);
    check(ipu::motion_code, 2, 0, 33);
    check(ipu::dual_prime, 3, 0, 3);
    CHECK(codes_of(ipu::coded_pattern).size() == 64);
    CHECK(codes_of(ipu::table_zero).size() == 113 && codes_of(ipu::table_one).size() == 113);

    // Filling is a code only in MPEG-1. Otherwise, as for every unknown code, the answer is 0 and nothing is used up.
    Bits filling;
    filling.put(15, 11);
    filling.put(0, 32);
    Console console;
    console.start(filling);
    console.command(0x30000000);
    CHECK(console.read(command_register) == 0 && console.has(error_bit) && !(console.read(position_register) & 127));
    console.write(control_register, 1u << 23);
    console.command(0x30000000);
    CHECK(console.read(command_register) == (11u << 16 | 34) && !console.has(error_bit));
}

void registers() {
    Console console;
    CHECK(console.read(control_register) == 0 && console.read(top_register + 4) == busy_bit);
    std::vector<std::uint8_t> bytes(41 * 16);
    for (auto& byte : bytes) byte = static_cast<std::uint8_t>(random(0, 255));
    (void)console.lay(bytes);
    const auto word = [&](std::uint32_t bit) { // of the stream
        std::uint64_t value = 0;
        for (std::uint32_t i = 0; i < 5; ++i) value = value << 8 | console.main[stream_at + bit / 8 + i];
        return static_cast<std::uint32_t>(value >> (8 - bit % 8));
    };

    // The chip fills its FIFO as soon as the channel starts. Programs find the place it has read to from three registers.
    console.command(5);
    console.transfer(to_channel, stream_at, 40);
    const auto place = [&] {
        const auto position = console.read(position_register);
        const auto held = (position >> 16 & 3) + (position >> 8 & 15);
        return (console.read(to_channel + 0x10) - stream_at) * 8 - held * 128 + (position & 127);
    };
    CHECK(place() == 5 && (console.read(control_register) & 15) == 8);
    CHECK(console.read(command_register) == word(5)); // no code was asked for yet
    constexpr std::uint32_t all = 40 * 128;
    std::uint32_t at = 5;
    const auto skip = [&](std::uint32_t bits) {
        console.command(0x40000000 | bits);
        at += bits;
    };
    while (at + 63 + 32 <= all) {
        skip(static_cast<std::uint32_t>(random(0, 63)));
        CHECK(place() == at && console.read(command_register) == word(at) && console.read(top_register) == word(at));
        CHECK(!console.busy() && !console.read(command_register + 4) && !console.read(top_register + 4));
    }
    CHECK(console.read(to_channel + 0x20) == 0 && !(console.read(to_channel) & 0x100));

    // Fewer than 32 bits: the top bit says so, and those that are there can be read all the same.
    while (all - at > 20) skip(std::min(all - at - 20, 63u));
    CHECK(console.busy() && console.read(command_register + 4) == busy_bit && console.read(top_register + 4) == busy_bit);
    CHECK(console.read(top_register) >> 12 == word(at) >> 12);
    (void)console.chip.take_interrupts();
    console.transfer(to_channel, stream_at + 40 * 16, 1);
    CHECK(!console.busy() && console.read(command_register) == word(at));
    CHECK(console.chip.take_interrupts() == (ipu::command_ended | ipu::to_chip_ended));

    // A reset stops the command and empties the FIFOs. The settings that are written with it stay.
    while (!console.busy()) skip(63);
    console.write(control_register, 1u << 30 | 1u << 23 | 2u << 24);
    CHECK(console.read(control_register) == (1u << 23 | 2u << 24) && console.read(position_register) == 0);
    CHECK((console.chip.take_interrupts() & ipu::command_ended) != 0);
    console.write(control_register, 1u << 30);
    CHECK(console.read(control_register) == 0 && console.chip.take_interrupts() == 0);

    // After BCLR nothing is there, and bits that have not come are zero.
    console.transfer(to_channel, stream_at, 40);
    console.write(to_channel, 0);
    console.command(127);
    CHECK(console.read(top_register) == 0 && console.read(top_register + 4) == busy_bit);
    console.write(control_register, 1u << 30);

    // A chain: one block by reference, one behind its tag, and two by reference at the end.
    const auto tag = [&](std::uint32_t address, std::uint32_t kind, std::uint32_t count, std::uint32_t to) {
        const std::uint32_t words[2] = {kind << 28 | count, to};
        std::memcpy(&console.main[address], words, sizeof words);
    };
    tag(0x2000, 3, 1, stream_at + 16);
    tag(0x2010, 1, 1, 0);
    std::copy_n(console.main.begin() + stream_at + 64, 16, console.main.begin() + 0x2020);
    tag(0x2030, 0, 2, stream_at);
    console.write(to_channel + 0x20, 0);
    console.write(to_channel + 0x30, 0x2000);
    console.write(to_channel, 0x105);
    CHECK(!(console.read(to_channel) & 0x100) && console.read(to_channel + 0x30) == 0x2040);
    for (const std::uint32_t quadword : {1u, 4u, 0u, 1u})
        for (std::uint32_t i = 0; i < 4; ++i) {
            CHECK(console.read(top_register) == word(quadword * 128 + i * 32));
            console.command(0x40000000 | 32);
        }
    CHECK(console.busy());
}

// Single macroblocks of all kinds against the specification.
void macroblocks() {
    for (int round = 0; round < 1500; ++round) {
        const auto with = make_settings();
        const auto intra = make_matrix(), other = make_matrix();
        Encoder to(with);
        const auto first_skip = static_cast<unsigned>(random(0, 63));
        to.stream.put(0, first_skip);
        std::vector<Slice::One> all;
        std::array<int, 3> prediction{};
        for (int i = 0; i < 4; ++i) {
            const bool reset = !i || coin();
            all.push_back({make_macroblock(with, coin()), reset, i ? 1 : first_skip});
            if (reset) prediction.fill(128 << with.precision);
            encode(to, all.back().coded, prediction);
            to.stream.put(1, 1); // something that is not the end of a slice
        }
        to.stream.put(0x80, 8);

        Console console;
        console.load_matrices(intra, other);
        console.write(control_register, with.control());
        console.start(to.stream);
        for (const auto& [coded, reset, skip] : all) {
            console.transfer(from_channel, output_at, 48);
            (void)console.chip.take_interrupts();
            console.command(bdec(coded, reset, skip));
            CHECK(!console.busy() && !console.has(error_bit) && !console.has(start_code_bit));
            CHECK((console.read(control_register) >> 8 & 63) == static_cast<std::uint32_t>(coded.pattern));
            CHECK((console.chip.take_interrupts() & ~ipu::to_chip_ended) == (ipu::command_ended | ipu::from_chip_ended));
            check_samples(console.result<Samples>(), coded, with, coded.intra ? intra : other);
        }
    }
}

// A whole slice with one command gives the same as single macroblocks and a conversion of their samples.
void slices() {
    for (int round = 0; round < 200; ++round) {
        const auto with = make_settings();
        const auto matrix = make_matrix();
        const auto count = static_cast<std::uint32_t>(random(1, 6));
        const auto slice = make_slice(with, static_cast<int>(count));
        const bool small = coin();
        const auto format = small ? 1u << 27 | std::uint32_t{coin()} << 26 : 0u; // 16 bits, with or without dither
        const std::uint32_t quadwords = count * (small ? 32 : 64);
        Console whole, single;
        for (auto* console : {&whole, &single}) {
            console->load_matrices(matrix, matrix);
            console->write(control_register, with.control());
            console->start(slice.to.stream);
        }
        whole.transfer(from_channel, output_at, quadwords);
        whole.command(slice.idec() | format);
        CHECK(!whole.busy() && whole.has(start_code_bit) && !whole.has(error_bit) && whole.read(top_register) == 0x102);

        std::vector<std::uint8_t> samples;
        for (const auto& [coded, reset, skip] : slice.macroblocks) {
            single.transfer(from_channel, 0x80000000, 48); // to the scratchpad
            single.command(bdec(coded, reset, skip));
            CHECK(!single.busy() && !single.has(error_bit));
            CHECK(single.has(start_code_bit) == (&coded == &slice.macroblocks.back().coded));
            Samples got;
            std::memcpy(got.data(), single.scratchpad.data(), sizeof got);
            check_samples(got, coded, with, matrix);
            std::ranges::transform(got, std::back_inserter(samples), [](int s) { return static_cast<std::uint8_t>(s); });
        }
        const auto input = single.lay(samples);
        single.command(0);
        single.transfer(to_channel, stream_at, input);
        single.transfer(from_channel, output_at, quadwords);
        single.command(0x70000000 | format | count);
        CHECK(!single.busy());
        CHECK(std::equal(whole.main.begin() + output_at, whole.main.begin() + output_at + quadwords * 16,
                         single.main.begin() + output_at));
    }
}

// The result does not depend on when the input comes and when the output is taken.
void waiting() {
    for (int round = 0; round < 100; ++round) {
        const auto with = make_settings();
        const auto matrix = make_matrix();
        constexpr std::uint32_t count = 5, output = count * 64;
        const auto slice = make_slice(with, count);
        Console at_once, slow;
        for (auto* console : {&at_once, &slow}) {
            console->load_matrices(matrix, matrix);
            console->write(control_register, with.control());
        }
        at_once.start(slice.to.stream);
        at_once.transfer(from_channel, output_at, output);
        at_once.command(slice.idec());
        CHECK(!at_once.busy());

        const auto input = slow.lay(slice.to.stream.bytes) + 1;
        slow.command(0);
        slow.command(slice.idec());
        std::uint32_t given = 0, taken = 0;
        while (slow.busy() || taken < output) {
            CHECK(slow.busy() || output - taken <= 8); // the last quadwords wait in the FIFO
            const auto state = slow.read(control_register), position = slow.read(position_register);
            if (!(state >> 4 & 15) && !(slow.read(to_channel) & 0x100)) {
                // Nothing to take: the chip has used up its input, except the beginning of a code. A program can see that.
                CHECK((position >> 8 & 15) == 0 && (position >> 16 & 3) * 128 - (position & 127) < 32);
                CHECK(given < input);
                const auto next = std::min(input - given, static_cast<std::uint32_t>(random(1, 3)));
                slow.transfer(to_channel, stream_at + given * 16, next);
                given += next;
            } else if (coin()) {
                slow.transfer(from_channel, output_at + taken++ * 16, 1);
            } else if (const auto data = slow.chip.pop()) {
                std::ranges::copy(*data, slow.main.begin() + output_at + taken++ * 16);
            }
        }
        CHECK(slow.has(start_code_bit) && !slow.has(error_bit));
        CHECK(std::equal(at_once.main.begin() + output_at, at_once.main.begin() + output_at + output * 16,
                         slow.main.begin() + output_at));
    }
}

// The library of the games stops the stream to load other matrices and works out from the registers where to go on.
void stopping() {
    for (int round = 0; round < 100; ++round) {
        const auto with = make_settings();
        const auto matrix = make_matrix();
        const auto slice = make_slice(with, 6);
        Console console;
        console.load_matrices(matrix, matrix);
        console.write(control_register, with.control());
        console.start(slice.to.stream);
        for (const auto& [coded, reset, skip] : slice.macroblocks) {
            console.transfer(from_channel, output_at, 48);
            console.command(bdec(coded, reset, skip));
            CHECK(!console.busy());
            check_samples(console.result<Samples>(), coded, with, matrix);

            console.write(to_channel, 1);
            const auto address = console.read(to_channel + 0x10), count = console.read(to_channel + 0x20);
            const auto position = console.read(position_register), top = console.read(top_register);
            const auto held = (position >> 16 & 3) + (position >> 8 & 15);
            console.load_matrices(matrix, matrix);
            console.command(position & 127);
            console.transfer(to_channel, address - held * 16, count + held);
            CHECK(console.read(top_register) == top);
        }
    }
}

// A command that comes while the output of the one before still waits for room. The console's answer is not known; here
// both come out whole.
void full_output() {
    for (int round = 0; round < 50; ++round) {
        const auto with = make_settings();
        const auto matrix = make_matrix();
        const auto slice = make_slice(with, 1);
        const auto& [coded, reset, skip] = slice.macroblocks.front();
        const bool colours = coin();
        const auto command = colours ? slice.idec() : bdec(coded, reset, skip);
        const std::uint32_t quadwords = colours ? 64 : 48;
        Console console;
        console.load_matrices(matrix, matrix);
        console.write(control_register, with.control());
        for (int i = 0; i < 2; ++i) {
            console.start(slice.to.stream);
            console.command(command);
            CHECK(console.busy() && (console.read(control_register) >> 4 & 15) == 8);
        }
        console.transfer(from_channel, output_at, 2 * quadwords);
        CHECK(!console.busy() && console.has(start_code_bit) && console.read(from_channel + 0x20) == 0);
        if (!colours) check_samples(console.result<Samples>(), coded, with, matrix);
        const auto first = console.main.begin() + output_at, second = first + quadwords * 16;
        CHECK(std::equal(first, second, second));
    }
}

// Unknown codes and too many coefficients end the command with the error bit, and nothing is sent.
void errors() {
    const auto fails = [](const Bits& stream, std::uint32_t command) {
        Console console;
        console.start(stream);
        console.transfer(from_channel, output_at, 48);
        console.command(command);
        CHECK(!console.busy() && console.has(error_bit) && console.read(from_channel + 0x20) == 48);
        console.command(0x40000000); // the next command begins without it
        CHECK(!console.has(error_bit));
    };
    Bits zeros;
    zeros.put(0, 32);
    zeros.put(0, 32);
    fails(zeros, 0x10010000); // no type
    fails(zeros, 0x20010000); // no pattern
    fails(zeros, 0xF0000000); // no command
    Encoder unknown(Settings{}), many(Settings{});
    unknown.dc(true, 5);
    unknown.stream.put(0, 32);
    fails(unknown.stream, 0x2C010000);
    many.dc(true, 5);
    many.coefficients({{40, 1}, {40, 1}}, true);
    fails(many.stream, 0x2C010000);
}

void colours() {
    Console console;
    const auto convert = [&](int y, int cb, int cr, std::uint32_t options) {
        std::vector<std::uint8_t> samples(384, static_cast<std::uint8_t>(y));
        std::fill_n(samples.begin() + 256, 64, static_cast<std::uint8_t>(cb));
        std::fill_n(samples.begin() + 320, 64, static_cast<std::uint8_t>(cr));
        const auto input = console.lay(samples);
        console.command(0);
        console.transfer(to_channel, stream_at, input);
        console.transfer(from_channel, output_at, options ? 32 : 64);
        console.command(0x70000001 | options);
        CHECK(!console.busy());
        return console.result<std::uint32_t>();
    };
    constexpr std::uint32_t small = 1u << 27, dither = 1u << 26;
    CHECK(convert(0, 128, 128, 0) == 0x80000000 && convert(16, 128, 128, 0) == 0x80000000);
    CHECK(convert(235, 128, 128, 0) == 0x80FFFFFF);
    for (int round = 0; round < 500; ++round) {
        const int y = random(0, 255), cb = random(0, 255), cr = random(0, 255);
        const auto got = convert(y, cb, cr, 0);
        const double luma = 1.1640625 * std::max(y - 16, 0); // ITU-R BT.601
        const double exact[3] = {luma + 1.59375 * (cr - 128), luma - 0.8125 * (cr - 128) - 0.390625 * (cb - 128),
                                 luma + 2.015625 * (cb - 128)};
        for (unsigned i = 0; i < 3; ++i)
            CHECK(std::abs(static_cast<int>(got >> 8 * i & 255) - std::clamp(exact[i], 0.0, 255.0)) <= 1.5);
        CHECK(got >> 24 == 0x80);
        CHECK((convert(y, cb, cr, small) & 0xFFFF) == ((got >> 3 & 31) | (got >> 11 & 31) << 5 | (got >> 19 & 31) << 10));
    }
    console.command(0x90000000 | 20 | 60 << 16); // below 20 transparent, below 60 translucent
    CHECK(convert(32, 128, 128, 0) == 0 && convert(34, 128, 128, 0) == 0x40151515 && convert(80, 128, 128, 0) == 0x804B4B4B);
    CHECK((convert(34, 128, 128, small) & 0xFFFF) == 0x8842);
    console.command(0x90000000);

    // PACK: a ramp of greys to 16 bits, and to the numbers of the nearest in a palette of 16 greys.
    std::vector<std::uint8_t> palette, greys;
    for (unsigned i = 0; i < 16; ++i) {
        const auto grey = 2 * i * 0x421;
        palette.insert(palette.end(), {static_cast<std::uint8_t>(grey), static_cast<std::uint8_t>(grey >> 8)});
    }
    for (unsigned i = 0; i < 256; ++i) greys.insert(greys.end(), 4, static_cast<std::uint8_t>(i));
    auto input = console.lay(palette);
    console.command(0);
    console.transfer(to_channel, stream_at, input);
    console.command(0x60000000);
    input = console.lay(greys);
    const auto pack = [&](std::uint32_t options) {
        console.command(0);
        console.transfer(to_channel, stream_at, input);
        console.transfer(from_channel, output_at, options ? 32 : 8);
        console.command(0x80000001 | options);
        CHECK(!console.busy());
    };
    pack(small);
    const auto plain = console.result<ipu::Rgb16>();
    pack(small | dither);
    const auto dithered = console.result<ipu::Rgb16>();
    pack(0);
    const auto indexes = console.result<ipu::Index4>();
    CHECK(plain != dithered);
    for (unsigned i = 0; i < 256; ++i) {
        const unsigned alpha = i == 0x40 ? 0x8000 : 0;
        CHECK(plain[i] == (i / 8 * 0x421 | alpha));
        const unsigned lowest = i < 4 ? 0 : (i - 4) / 8, highest = std::min(i + 3, 255u) / 8;
        CHECK((dithered[i] & 31u) >= lowest && (dithered[i] & 31u) <= highest);
        CHECK((indexes[i / 2] >> i % 2 * 4 & 15u) == i / 16); // an odd grey lies between two, and the first is taken
    }
}

} // namespace

int main() try {
    const std::pair<const char*, void (*)()> tests[] = {
        {"tables", check_tables}, {"every code", every_code}, {"registers", registers},     {"macroblocks", macroblocks},
        {"slices", slices},       {"waiting", waiting},       {"stopping", stopping},       {"full output", full_output},
        {"errors", errors},       {"colours", colours}};
    for (const auto& [name, test] : tests) {
        std::cout << name << std::endl;
        test();
    }
    std::cout << "all good\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
