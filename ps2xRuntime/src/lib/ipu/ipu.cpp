#include "ipu.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace ipu {
namespace {

static_assert(std::endian::native == std::endian::little);

// IPU_CTRL. The low half only shows what the chip does, the high half selects.
constexpr std::uint32_t alternate_scan_bit = 1u << 20, intra_codes_bit = 1u << 21, uneven_scale_bit = 1u << 22,
                        mpeg1_bit = 1u << 23, reset_bit = 1u << 30, modes = 0x07F30000;

// Commands, the top four bits of IPU_CMD
enum : unsigned { bclr, idec, bdec, vdec, fdec, setiq, setvq, csc, pack, setth };

constexpr std::uint32_t slice_has_transform_type = 1u << 24, slice_signed = 1u << 25;      // IDEC
constexpr std::uint32_t field_transform = 1u << 25, dc_reset = 1u << 26, intra = 1u << 27; // BDEC
constexpr std::uint32_t with_dither = 1u << 26, sixteen_bits = 1u << 27;                   // IDEC, CSC, PACK
constexpr std::uint32_t other_matrix = 1u << 27;                                           // SETIQ

} // namespace

// Registers

std::uint32_t* Chip::channel_register(std::uint32_t address) {
    auto& channel = (address & ~0xFFu) == 0x1000B400 ? to_ : from_;
    switch (address & 0xFF) {
    case 0x00: return &channel.control;
    case 0x10: return &channel.address;
    case 0x20: return &channel.count;
    case 0x30: return &channel == &to_ ? &channel.tag_address : nullptr;
    default: return nullptr;
    }
}

std::uint32_t Chip::read(std::uint32_t address) const {
    constexpr std::uint32_t top_bit = 1u << 31;
    const auto code = command_ >> 28;
    switch (address) {
    case 0x10002000:
        // After any other command this shows the stream, and some games rely on it (from ps2tek).
        return code == fdec || code == vdec || input_.available() < 32 ? data_ : input_.look();
    case 0x10002004: return busy_ ? top_bit : 0;
    case 0x10002010: return read_control();
    case 0x10002020: return input_.position() | input_.queued() << 8 | input_.held() << 16;
    // libmpeg takes the bits up to the next multiple of 32 from here even if the top bit says that not all are there.
    case 0x10002030: return input_.look();
    case 0x10002034: return busy_ || input_.available() < 32 ? top_bit : 0;
    default: break;
    }
    const auto* const place = has(address) ? const_cast<Chip*>(this)->channel_register(address) : nullptr;
    return place ? *place : 0;
}

std::uint32_t Chip::read_control() const {
    const auto output = std::min<std::size_t>((output_end_ - output_at_) / 16, 8);
    return input_.queued() | static_cast<std::uint32_t>(output) << 4 | pattern_ << 8 | std::uint32_t{error_} << 14 |
           std::uint32_t{start_code_} << 15 | control_ | std::uint32_t{busy_} << 31;
}

void Chip::write(std::uint32_t address, std::uint32_t value) {
    switch (address) {
    case 0x10002000: write_command(value); break;
    case 0x10002010: write_control(value); break;
    case 0x1000B000: case 0x1000B400:
        *channel_register(address) = value;
        if (address == 0x1000B400 && to_.started()) start_fetching();
        break;
    case 0x1000B010: case 0x1000B410: case 0x1000B430: *channel_register(address) = value & ~15u; return;
    case 0x1000B020: case 0x1000B420: *channel_register(address) = value & 0xFFFF; return;
    default: return;
    }
    run();
}

void Chip::write_control(std::uint32_t value) {
    if (value & reset_bit) {
        // The interrupt only if a command was running, as ps2tek says. That the thresholds go and the matrices stay is
        // what PCSX2 does.
        if (busy_) interrupts_ |= command_ended;
        input_.clear(0);
        output_at_ = output_end_ = 0;
        busy_ = error_ = start_code_ = false;
        pattern_ = command_ = data_ = 0;
        thresholds_ = {};
    }
    control_ = value & modes;
}

// What the console does with a command that comes while another one runs is not known. Here the new one replaces it, but
// what was decoded before still goes out first.
void Chip::write_command(std::uint32_t value) {
    command_ = value;
    error_ = start_code_ = false;
    busy_ = true;
    step_ = Step::start;
    received_ = 0;
    const auto code = value >> 28;
    skip_ = code >= idec && code <= setiq ? value & 63 : 0;
    macroblocks_ = value & 0x7FF;
    if (code == bclr) {
        input_.clear(value & 127);
        end();
    } else if (code == setth) {
        thresholds_ = {static_cast<int>(value & 0x1FF), static_cast<int>(value >> 16 & 0x1FF)};
        end();
    } else if (code == idec) {
        reset_prediction();
        scale_ = scale(value >> 16 & 31);
    } else if (code == bdec && value & dc_reset) {
        reset_prediction();
    }
}

int Chip::precision() const {
    const int bits = static_cast<int>(control_ >> 16 & 3);
    return bits == 3 ? 1 : bits; // 3 is not allowed; PCSX2 takes 1 then
}

int Chip::scale(unsigned code) const {
    static constexpr std::uint8_t uneven[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12, 14, 16, 18,  20,  22,
                                                24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};
    return mode(uneven_scale_bit) ? uneven[code] : static_cast<int>(code) * 2;
}

// FIFOs and channels

void Chip::push(const Quadword& data) {
    if (input_.queued() < Input::fifo_size) input_.add(data.data(), 1); // a full FIFO makes the console wait
    run();
}

std::optional<Quadword> Chip::pop() {
    if (output_end_ == output_at_) return std::nullopt;
    Quadword data;
    std::memcpy(data.data(), &output_[output_at_], data.size());
    output_at_ += data.size();
    run();
    return data;
}

unsigned Chip::take_interrupts() {
    const auto taken = interrupts_;
    interrupts_ = 0;
    return taken;
}

// Bit 31 selects the scratchpad, which repeats. The two bits that only matter to the processor's cache are ignored.
// Nothing: an address without memory. The console would raise a bus error; here the channel stands still.
std::uint8_t* Chip::at(std::uint32_t address, unsigned& quadwords) const {
    const bool pad = address >> 31;
    const auto memory = pad ? memory_.scratchpad : memory_.main;
    const std::size_t place = address & (pad ? 0x3FF0u : 0x1FFFFFF0u);
    if (place >= memory.size()) return nullptr;
    quadwords = std::min(quadwords, static_cast<unsigned>((memory.size() - place) / 16));
    return &memory[place];
}

void Chip::end_transfer(Channel& channel, Interrupt interrupt) {
    channel.control &= ~0x100u;
    interrupts_ |= interrupt;
}

// A chain that was stopped goes on with what is left of its block, one that begins reads its first tag.
void Chip::start_fetching() {
    if (to_.control & 4 && !to_.count) read_tag();
}

void Chip::read_tag() {
    unsigned one = 1;
    const auto* const place = at(to_.tag_address, one);
    if (!place) return end_transfer(to_, to_chip_ended);
    std::uint32_t tag, address;
    std::memcpy(&tag, place, 4);
    std::memcpy(&address, place + 4, 4);
    to_.control = (to_.control & 0xFFFF) | (tag & 0xFFFF0000);
    to_.count = tag & 0xFFFF;
    const auto behind = to_.tag_address + 16;
    switch (tag >> 28 & 7) {
    case 1: to_.address = behind, to_.tag_address = behind + to_.count * 16; break; // cnt
    case 2: to_.address = behind, to_.tag_address = address & ~15u; break;          // next
    case 0: case 3: case 4: to_.address = address & ~15u, to_.tag_address = behind; break; // refe, ref, refs
    case 7: to_.address = behind; break;                                                   // end
    default: end_transfer(to_, to_chip_ended); break; // call and ret need registers that this channel does not have
    }
}

void Chip::fetch() {
    unsigned tags = 0;
    while (to_.started()) {
        if (!to_.count) {
            const auto kind = to_.control >> 28 & 7;
            const bool asked = to_.control >> 31 && to_.control & 0x80;
            if (!(to_.control & 4) || kind == 0 || kind == 7 || asked) end_transfer(to_, to_chip_ended);
            else if (++tags > 4096) return; // an endless chain of empty blocks: only the channel hangs, as on the console
            else read_tag();
            continue;
        }
        auto quadwords = std::min(to_.count, Input::fifo_size - input_.queued());
        const auto* const from = at(to_.address, quadwords);
        if (!from || !quadwords) return;
        input_.add(from, quadwords);
        to_.address += quadwords * 16;
        to_.count -= quadwords;
    }
}

void Chip::deliver() {
    while (from_.started()) {
        auto quadwords = std::min(from_.count, static_cast<unsigned>((output_end_ - output_at_) / 16));
        if (from_.count) {
            auto* const to = at(from_.address, quadwords);
            if (!to || !quadwords) return;
            std::memcpy(to, &output_[output_at_], quadwords * 16);
            output_at_ += quadwords * 16;
            from_.address += quadwords * 16;
            from_.count -= quadwords;
        }
        if (!from_.count) end_transfer(from_, from_chip_ended);
    }
}

void Chip::send(const void* data, std::size_t size) {
    std::memmove(output_.data(), output_.data() + output_at_, output_end_ - output_at_);
    output_end_ -= output_at_;
    output_at_ = 0;
    std::memcpy(&output_[output_end_], data, size);
    output_end_ += size;
    deliver();
}

bool Chip::wait_for_room() { return output_end_ - output_at_ <= 8 * 16; }

void Chip::send_colours(const Rgb32& colours) {
    if (!(command_ & sixteen_bits)) return send(colours.data(), sizeof colours);
    Rgb16 reduced;
    reduce(colours, command_ & with_dither, reduced);
    send(reduced.data(), sizeof reduced);
}

// Commands

void Chip::run() {
    fetch();
    deliver();
    while (busy_ && go_on()) {}
    fetch();
}

bool Chip::end() {
    busy_ = false;
    interrupts_ |= command_ended;
    return true;
}

bool Chip::fail() {
    error_ = true;
    return end();
}

bool Chip::need(unsigned bits) {
    if (input_.available() < bits) fetch();
    return input_.available() >= bits;
}

// Looks a code up. It has length 0 if the stream holds none of the table.
bool Chip::find(Code (*table)(std::uint32_t), unsigned longest, Code& code) {
    const bool all = need(longest);
    code = table(input_.look() >> 16);
    return code.length ? code.length <= input_.available() : all;
}

bool Chip::go_on() {
    if (skip_) {
        (void)need(skip_);
        const auto bits = std::min(skip_, input_.available());
        input_.skip(bits);
        skip_ -= bits;
        if (skip_) return false;
    }
    switch (command_ >> 28) {
    case idec: return decode_slice();
    case bdec: return decode_macroblock();
    case vdec: return decode_code();
    case fdec:
        if (!need(32)) return false;
        data_ = input_.look();
        return end();
    case setiq: return load_matrix();
    case setvq: return load_palette();
    case csc: case pack: return convert_macroblocks();
    default: return fail(); // what the console does with the six codes that are not commands is not known
    }
}

// Shows the value in the low half and the length of the code in the high one, and 0 for an unknown code, which stays in
// the stream.
bool Chip::decode_code() {
    Code code;
    bool there;
    const auto picture = control_ >> 24 & 7;
    switch (command_ >> 26 & 3) {
    case 0:
        there = find(address_increment, longest_increment, code);
        if (code.value == stuffing && !mode(mpeg1_bit)) code = {};
        break;
    case 1: {
        const auto longest = picture == 2 || picture == 3 ? longest_type : picture == 4 ? 1 : 2;
        const bool all = need(longest);
        code = macroblock_type(picture, input_.look() >> 16);
        there = code.length ? code.length <= input_.available() : all;
        break;
    }
    case 2: there = find(motion_code, longest_motion, code); break;
    default: there = find(dual_prime, longest_dual_prime, code); break;
    }
    if (!there) return false;
    data_ = static_cast<std::uint16_t>(code.value) | std::uint32_t{code.length} << 16;
    if (!code.length) return fail();
    input_.skip(code.length);
    return end();
}

bool Chip::load_matrix() {
    auto& matrix = command_ & other_matrix ? other_matrix_ : intra_matrix_;
    for (; received_ < matrix.size(); ++received_) {
        if (!need(8)) return false;
        matrix[zigzag_scan[received_]] = static_cast<std::uint8_t>(input_.look() >> 24);
        input_.skip(8);
    }
    return end();
}

bool Chip::load_palette() {
    for (; received_ < palette_.size(); ++received_) {
        if (!need(16)) return false;
        const auto bits = input_.look();
        palette_[received_] = static_cast<std::uint16_t>(bits >> 24 | (bits >> 8 & 0xFF00)); // the low byte comes first
        input_.skip(16);
    }
    return end();
}

bool Chip::convert_macroblocks() {
    const bool from_samples = command_ >> 28 == csc;
    const unsigned size = from_samples ? sizeof(Macroblock<std::uint8_t>) : sizeof(Rgb32);
    for (;;) {
        if (!wait_for_room()) return false;
        if (!macroblocks_) return end();
        for (; received_ < size; received_ += 4) {
            if (!need(32)) return false;
            const auto bits = input_.look();
            for (unsigned i = 0; i < 4; ++i) raw_[received_ + i] = static_cast<std::uint8_t>(bits >> (24 - 8 * i));
            input_.skip(32);
        }
        received_ = 0;
        --macroblocks_;
        if (from_samples) {
            Macroblock<std::uint8_t> samples;
            std::copy_n(raw_.begin(), samples.size(), samples.begin());
            Rgb32 colours;
            convert(samples, thresholds_, false, colours);
            send_colours(colours);
        } else {
            Rgb16 reduced;
            reduce(raw_, command_ & with_dither, reduced);
            if (command_ & sixteen_bits) {
                send(reduced.data(), sizeof reduced);
            } else {
                Index4 indexes;
                reduce(reduced, palette_, indexes);
                send(indexes.data(), sizeof indexes);
            }
        }
    }
}

// One macroblock whose header the program has read.
bool Chip::decode_macroblock() {
    switch (step_) {
    case Step::start:
        begin_macroblock(command_ & intra, command_ & field_transform, scale(command_ >> 16 & 31));
        step_ = intra_ ? Step::blocks : Step::pattern;
        return true;
    case Step::pattern: {
        Code code;
        if (!find(coded_pattern, longest_pattern, code)) return false;
        if (!code.length) return fail();
        input_.skip(code.length);
        pattern_ = static_cast<unsigned>(code.value);
        step_ = Step::blocks;
        return true;
    }
    case Step::blocks: return decode_blocks();
    case Step::output:
        if (!wait_for_room()) return false; // the output of a command that this one replaced
        send(samples_.data(), sizeof samples_);
        step_ = Step::next;
        return true;
    default: return find_start_code();
    }
}

// Macroblocks of an I picture up to the end of the slice, as colours.
bool Chip::decode_slice() {
    switch (step_) {
    case Step::start: {
        (void)need(8);
        const auto bits = input_.look();
        const auto type = macroblock_type(1, bits >> 16);
        if (!type.length) return input_.available() >= 2 && fail();
        unsigned used = type.length;
        const bool field = command_ & slice_has_transform_type && bits << used++ >> 31;
        const bool new_scale = type.value & type_quantizer;
        const auto code = bits << used >> 27;
        if (new_scale) used += 5;
        if (used > input_.available()) return false;
        input_.skip(used);
        begin_macroblock(true, field, new_scale ? scale(code) : scale_);
        step_ = Step::blocks;
        return true;
    }
    case Step::blocks: return decode_blocks();
    case Step::output: {
        if (!wait_for_room()) return false;
        Rgb32 colours;
        convert(samples_, thresholds_, command_ & slice_signed, colours);
        send_colours(colours);
        step_ = Step::next;
        increment_ = 0;
        return true;
    }
    default: return step_ == Step::next ? find_next_macroblock() : find_start_code();
    }
}

bool Chip::find_next_macroblock() {
    if (!wait_for_room()) return false;
    Code code;
    if (!find(address_increment, longest_increment, code)) return false;
    if (!code.length) {
        step_ = Step::zeros;
        return true;
    }
    input_.skip(code.length);
    if (code.value == stuffing) return true;
    if (code.value == increment_escape) {
        increment_ += 33;
        return true;
    }
    if (increment_ + static_cast<unsigned>(code.value) != 1) reset_prediction();
    step_ = Step::start;
    return true;
}

// Behind a macroblock, a byte of zeros can only be the end of the slice. The chip then passes over the zeros up to the
// next start code and stops before it.
bool Chip::find_start_code() {
    if (!wait_for_room()) return false;
    if (step_ != Step::searching) {
        if (!need(8)) return false;
        if (input_.look() >> 24) return end();
        input_.skip((8 - input_.position() % 8) % 8);
        step_ = Step::searching;
    }
    for (;;) {
        if (!need(24)) return false;
        const auto bits = input_.look() >> 8;
        if (bits) {
            (bits == 1 ? start_code_ : error_) = true;
            return end();
        }
        input_.skip(8);
    }
}

// Macroblocks

void Chip::begin_macroblock(bool is_intra, bool field, int new_scale) {
    intra_ = is_intra;
    field_transform_ = field;
    scale_ = new_scale;
    if (is_intra) pattern_ = 0x3F;
    else samples_.fill(0); // some blocks may not be sent
    block_ = 0;
    begin_block();
}

void Chip::begin_block() {
    coefficients_.fill(0);
    coefficient_ = 0;
    parity_ = 0;
}

bool Chip::decode_blocks() {
    for (; block_ < 6; ++block_) {
        if (!(pattern_ << block_ & 0x20)) continue;
        if (!decode_block()) return false;
        if (!busy_) return true; // an error ended the command, and nothing is sent
        finish_block();
        begin_block();
    }
    step_ = Step::output;
    return true;
}

bool Chip::decode_dc() {
    const auto component = block_ < 4 ? 0 : block_ - 3;
    (void)need(longest_dc_size + 11);
    const auto bits = input_.look();
    const auto size = dc_size(component == 0, bits >> 16); // every row of bits is a code
    const auto used = unsigned{size.length} + static_cast<unsigned>(size.value);
    if (used > input_.available()) return false;
    input_.skip(used);
    if (size.value) {
        const int value = static_cast<int>(bits << size.length >> (32 - size.value));
        const int half = 1 << (size.value - 1);
        prediction_[component] += value >= half ? value : value - 2 * half + 1;
    }
    coefficients_[0] = static_cast<std::int16_t>(prediction_[component] << (3 - precision()));
    parity_ = coefficients_[0] & 1;
    coefficient_ = 1;
    only_dc_ = true;
    return true;
}

bool Chip::decode_block() {
    if (intra_ && !coefficient_ && !decode_dc()) return false;
    const bool mpeg1 = mode(mpeg1_bit);
    const auto& table = intra_ && mode(intra_codes_bit) && !mpeg1 ? table_one : table_zero;
    const auto& scan = mode(alternate_scan_bit) ? alternate_scan : zigzag_scan;
    const auto& matrix = intra_ ? intra_matrix_ : other_matrix_;
    for (;;) {
        const bool all = need(32);
        const auto bits = input_.look();
        const auto available = input_.available();
        auto code = table(bits >> 16);
        // A block that is sent has at least one coefficient, so the first one may have the code that ends the others.
        if (!coefficient_ && bits >> 31) code = {1, 0, 1};
        if (!code.length) return (all || available >= 16) && fail();
        unsigned used = code.length;
        if (code.run == end_of_block) {
            if (used > available) return false;
            input_.skip(used);
            return true;
        }
        unsigned run = code.run;
        int level = code.value;
        bool negative;
        if (code.run == escape) {
            run = bits >> 20 & 63;
            used = mpeg1 ? 20 : 24;
            level = static_cast<int>(bits << 12) >> (mpeg1 ? 24 : 20);
            if (mpeg1 && !(level & 127)) { // the value does not fit into eight bits and follows
                level = level * 2 + static_cast<int>(bits >> 4 & 255);
                used = 28;
            }
            negative = level < 0;
            if (negative) level = -level;
        } else {
            negative = bits << used >> 31;
            ++used;
        }
        if (used > available) return false;
        input_.skip(used);
        coefficient_ += run;
        if (coefficient_ > 63) return fail();
        const auto place = scan[coefficient_++];
        const int weight = scale_ * matrix[place];
        int value = intra_ ? level * weight >> 4 : (level ? (2 * level + 1) * weight >> 5 : 0);
        if (mpeg1 && value) value = (value - 1) | 1;
        value = negative ? std::max(-value, -2048) : std::min(value, 2047);
        coefficients_[place] = static_cast<std::int16_t>(value);
        parity_ ^= value & 1;
        only_dc_ = false;
    }
}

void Chip::finish_block() {
    // MPEG-2 changes the last coefficient if the sum of all is even. That the console does it too is not proven: PCSX2
    // leaves it out.
    const bool changed = !mode(mpeg1_bit) && !parity_;
    std::array<std::int16_t, 64> block;
    // With the last coefficient at most 1, a lone DC value gives one and the same sample unless it ends in a half.
    if (intra_ && only_dc_ && (coefficients_[0] & 7) != 4) {
        block.fill(static_cast<std::int16_t>(std::clamp((coefficients_[0] + 4) >> 3, 0, 255)));
    } else {
        if (changed) coefficients_[63] ^= 1;
        inverse_transform(coefficients_, block);
        if (intra_)
            for (auto& sample : block) sample = std::max<std::int16_t>(sample, 0);
    }
    const bool luma = block_ < 4;
    const unsigned width = luma ? 16 : 8;
    auto* to = &samples_[luma ? block_ % 2 * 8 + block_ / 2 * (field_transform_ ? 16 : 128) : 64 * block_];
    for (unsigned y = 0; y < 8; ++y, to += luma && field_transform_ ? 32 : width)
        std::copy_n(&block[8 * y], 8, to);
}

} // namespace ipu
