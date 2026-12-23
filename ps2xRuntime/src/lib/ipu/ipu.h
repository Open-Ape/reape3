// The console's picture chip, the IPU: registers, commands, FIFOs, and its two DMA channels.
#pragma once

#include "codes.h"
#include "input.h"
#include "picture.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace ipu {

struct Memory {
    std::span<std::uint8_t> main, scratchpad;
};

// What the chip asks the interrupt controllers for: the end of a command (INTC 8), of a transfer from the chip (DMAC 3)
// and of one to the chip (DMAC 4).
enum Interrupt : unsigned { command_ended = 1, from_chip_ended = 2, to_chip_ended = 4 };

using Quadword = std::array<std::uint8_t, 16>;

// Works a command off at once, as far as input has come and output is taken, and goes on when a register is written.
class Chip {
public:
    explicit Chip(Memory memory = {}) : memory_(memory) {}
    void set_memory(Memory memory) { memory_ = memory; }

    // The chip's registers at 0x10002000 to 0x1000203F, and those of DMA channels 3 and 4 at 0x1000B000 and 0x1000B400.
    [[nodiscard]] static constexpr bool has(std::uint32_t address) {
        return (address & ~0x3Fu) == 0x10002000 || (address & ~0xFFu) == 0x1000B000 || (address & ~0xFFu) == 0x1000B400;
    }
    [[nodiscard]] std::uint32_t read(std::uint32_t address) const;
    void write(std::uint32_t address, std::uint32_t value);

    void push(const Quadword& data);           // to the FIFO at 0x10007010
    [[nodiscard]] std::optional<Quadword> pop(); // from the FIFO at 0x10007000; nothing: it was empty

    // The interrupts since the last call.
    [[nodiscard]] unsigned take_interrupts();

    [[nodiscard]] bool busy() const { return busy_; }

private:
    // A DMA channel's registers. The transfer moves them along, as the console does.
    struct Channel {
        std::uint32_t control = 0, address = 0, count = 0, tag_address = 0;
        [[nodiscard]] bool started() const { return control & 0x100; }
    };
    enum class Step { start, pattern, blocks, output, next, zeros, searching };

    void write_command(std::uint32_t value);
    void write_control(std::uint32_t value);
    [[nodiscard]] std::uint32_t read_control() const;
    [[nodiscard]] std::uint32_t* channel_register(std::uint32_t address);

    [[nodiscard]] std::uint8_t* at(std::uint32_t address, unsigned& quadwords) const;
    void start_fetching();
    void fetch();   // channel 4
    void deliver(); // channel 3
    void read_tag();
    void end_transfer(Channel& channel, Interrupt interrupt);
    void run();

    // Each of these returns false if the command has to wait, for input or for room in the output.
    [[nodiscard]] bool need(unsigned bits);
    [[nodiscard]] bool find(Code (*table)(std::uint32_t), unsigned longest, Code& code);
    [[nodiscard]] bool go_on();
    [[nodiscard]] bool decode_slice();
    [[nodiscard]] bool decode_macroblock();
    [[nodiscard]] bool decode_blocks();
    [[nodiscard]] bool decode_block();
    [[nodiscard]] bool decode_dc();
    [[nodiscard]] bool wait_for_room();
    [[nodiscard]] bool find_next_macroblock();
    [[nodiscard]] bool find_start_code();
    [[nodiscard]] bool decode_code();
    [[nodiscard]] bool load_matrix();
    [[nodiscard]] bool load_palette();
    [[nodiscard]] bool convert_macroblocks();

    bool end();  // always true, like fail(): the command does not wait
    bool fail();
    void begin_macroblock(bool intra, bool field_transform, int scale);
    void begin_block();
    void finish_block();
    void reset_prediction() { prediction_.fill(128 << precision()); }
    [[nodiscard]] int precision() const; // bits of a DC value above 8
    [[nodiscard]] int scale(unsigned code) const;
    [[nodiscard]] bool mode(std::uint32_t bit) const { return control_ & bit; }
    void send(const void* data, std::size_t size);
    void send_colours(const Rgb32& colours);

    Memory memory_;
    Channel from_, to_; // channels 3 and 4
    unsigned interrupts_ = 0;

    Input input_;
    std::array<std::uint8_t, (64 + 8) * 16> output_{}; // the FIFO of eight quadwords and what waits for a place in it
    std::size_t output_at_ = 0, output_end_ = 0;

    std::uint32_t control_ = 0, command_ = 0, data_ = 0;
    bool busy_ = false, error_ = false, start_code_ = false;

    // The command that runs
    Step step_ = Step::start;
    unsigned skip_ = 0;     // bits to pass over before it begins
    unsigned received_ = 0; // values of a matrix or a palette, or bytes of a macroblock to convert
    unsigned macroblocks_ = 0; // still to convert
    unsigned increment_ = 0;   // to the next macroblock of a slice

    // The macroblock
    bool intra_ = false, field_transform_ = false;
    int scale_ = 0;
    unsigned pattern_ = 0, block_ = 0;
    unsigned coefficient_ = 0; // the next one
    bool only_dc_ = false;
    int parity_ = 0; // of the sum of the coefficients
    std::array<int, 3> prediction_{};
    std::array<std::int16_t, 64> coefficients_{};
    Macroblock<std::int16_t> samples_{};
    Rgb32 raw_{}; // what CSC or PACK converts

    // Kept from command to command
    std::array<std::uint8_t, 64> intra_matrix_{}, other_matrix_{}; // by place in the block
    std::array<std::uint16_t, 16> palette_{};
    Thresholds thresholds_;
};

} // namespace ipu
