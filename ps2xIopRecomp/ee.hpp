#pragma once
#include "bus.hpp"
#include <cstring>
#include <stdexcept>

namespace iop::ee {
using Scalar = std::uint64_t;
constexpr Scalar extend(Word low) {
    return static_cast<Scalar>(static_cast<std::int32_t>(low));
}

struct State {
    std::array<Scalar, 32> r{}, upper{};
    std::array<Word, 32> cop{}, fpr{};
    Scalar hi{}, lo{}, hi1{}, lo1{};
    Word tlbWrites{};
    Word pc{0x80000000};
    bool scratchMapped{};
    std::optional<Word> slot;
    // Only bits 30..0 of the scalar lane are unknown. Zero means no live poll.
    unsigned partial{};
    Word pollPc{};
    bool operator==(const State&) const = default;
    bool sameDefined(const State& other) const {
        if (!partial)
            return *this == other;
        auto normalized = other;
        constexpr Scalar mask = 0x7fffffff;
        normalized.r[partial] = (other.r[partial] & ~mask) | (r[partial] & mask);
        return *this == normalized;
    }
};

struct PollTrial {
    // Test inputs. The first sample and latency are unknown.
    Word fill{}, busySamples{};
};

struct Cpu;
struct UnknownRead final : std::runtime_error {
    Word address, width;
    UnknownRead(Word at, Word bytes) : std::runtime_error("unknown EE read"), address(at), width(bytes) {}
};
struct Program {
    std::span<const unsigned char> original;
    Word (*execute)(Cpu&, Bus&);
    Word base{0x80000000};
};

// Scalar writes leave the upper lanes alone. DMA and EE share RAM.
struct Cpu {
    State state;
    static constexpr Word pollStatus = 0x70400000; // verified boot window, IE and EIE clear
    PollTrial trial;
    Word busy{}, samples{};
    std::vector<Word> ram;
    static constexpr Word scratchBase = 0x70000000, scratchSize = 0x4000;
    std::vector<unsigned char> scratch = std::vector<unsigned char>(scratchSize);
    struct Mapping {
        Word mask{}, high{}, even{}, odd{};
        bool operator==(const Mapping&) const = default;
    };
    std::array<Mapping, 48> tlb{};
    explicit Cpu(Word bytes) : ram(bytes / 4) {}

    void tlbwi() {
        // Record the complete guest table. This prefix only accesses direct
        // segments and the global scratchpad. Other mapped uses fail closed.
        const auto& c = state.cop;
        if (c[0] >= tlb.size() || ((c[2] >> 31) &&
            (c[0] || c[5] || c[10] != scratchBase || c[2] != 0x80000007 || c[3] != 7)))
            throw std::runtime_error("unsupported EE TLB entry");
        tlb[c[0]] = {c[5], c[10], c[2], c[3]};
        if (!c[0])
            state.scratchMapped = (c[2] >> 31) != 0;
        ++state.tlbWrites;
    }
    Word addressOf(Word address) const {
        if (state.tlbWrites && address >> 30 != 2 &&
            !(state.scratchMapped && address - scratchBase < scratchSize))
            throw std::runtime_error("unsupported mapped EE address");
        return physical(address);
    }
    void install(const Program& program) {
        const auto first = physical(program.base) / 4;
        if ((program.base & 3) || program.original.empty() || program.original.size() % 4 ||
            first > ram.size() || program.original.size() / 4 > ram.size() - first)
            throw std::runtime_error("EE kernel extent");
        std::memcpy(&ram[first], program.original.data(), program.original.size());
    }
    void step(const Program& program, Bus& bus) {
        if (state.partial && state.cop[12] != pollStatus)
            throw std::runtime_error("EE interrupt context changed during RDRAM poll");
        const auto offset = state.pc - program.base;
        const auto p = addressOf(state.pc);
        if ((state.pc & 3) || (offset & 3) || offset / 4 >= program.original.size() / 4)
            throw std::runtime_error("EE fetch outside image");
        const auto* expected = program.original.data() + offset;
        if (p - romBase.value < romSize) {
            const auto actual = bus.peek(p);
            if (!actual || std::memcmp(&*actual, expected, 4))
                throw std::runtime_error("missing or mutated EE ROM");
        } else if (p / 4 >= ram.size() || std::memcmp(&ram[p / 4], expected, 4)) {
            throw std::runtime_error("missing or mutated EE code");
        }
        const auto pending = state.slot;
        const auto next = program.execute(*this, bus);
        // A failed delay slot has not retired the transfer. The offline
        // compiler rejects control transfers inside a slot.
        if (pending)
            state.slot.reset();
        state.pc = pending.value_or(next);
        bus.eeTick();
        if (++state.cop[9] == state.cop[11])
            state.cop[13] |= 0x8000;
    }
    Word syscall() {
        auto& cop = state.cop;
        if (cop[12] & 0x400006)
            throw std::runtime_error("unsupported nested or bootstrap EE syscall");
        cop[14] = state.pc;
        cop[13] = (cop[13] & 0x0000ff00) | (8u << 2);
        cop[12] |= 2;
        return 0x80000180;
    }
    Word eret() {
        auto& cop = state.cop;
        if ((cop[12] & 6) != 2)
            throw std::runtime_error("unsupported EE exception return");
        cop[12] &= ~2u;
        return cop[14];
    }
    Scalar read(unsigned reg) const {
        if (reg && state.partial == reg)
            throw std::runtime_error("consumed undefined RDRAM poll bits");
        return state.r[reg];
    }
    void write(unsigned reg, Scalar value) {
        if (reg) {
            state.r[reg] = value;
            if (state.partial == reg)
                state.partial = state.pollPc = 0;
        }
    }
    // The offline compiler opts in individual sites. Never expose a general
    // F430 read. INFERRED from firmware progress only: bit 31 eventually clears.
    void pollWord(const Bus& bus, Word address, unsigned reg) {
        if (address != 0xb000f430 || bus.eeRdram().model != EeModel::mChassis ||
            state.slot || state.cop[12] != pollStatus || !reg ||
            (state.partial && state.partial != reg))
            throw std::runtime_error("unproved EE RDRAM poll context");
        const bool waiting = busy < trial.busySamples;
        busy = waiting ? busy + 1 : 0;
        ++samples;
        write(reg, extend((trial.fill & 0x7fffffff) | (Word(waiting) << 31)));
        state.partial = reg;
        state.pollPc = state.pc;
    }
    Scalar pollOperand(unsigned reg) const {
        if (state.partial != reg || state.pc != state.pollPc + 20)
            throw std::runtime_error("unproved EE RDRAM sign test");
        return state.r[reg];
    }
    void multiply(unsigned dest, Word left, Word right) {
        const auto product = std::int64_t(std::int32_t(left)) * std::int32_t(right);
        state.hi = extend(Word(Scalar(product) >> 32));
        state.lo = extend(Word(product));
        write(dest, state.lo);
    }
    void divideUnsigned(Word left, Word right) {
        if (!right)
            throw std::runtime_error("unsupported EE division by zero");
        state.hi = extend(left % right);
        state.lo = extend(left / right);
    }
    void divide(Word left, Word right, bool secondary) {
        const std::int64_t a = static_cast<std::int32_t>(left);
        const std::int64_t b = static_cast<std::int32_t>(right);
        if (!b)
            throw std::runtime_error("unsupported EE division by zero");
        (secondary ? state.hi1 : state.hi) = static_cast<Scalar>(a % b);
        (secondary ? state.lo1 : state.lo) = extend(Word(a / b));
    }
    void branch(bool taken, Word destination, bool likely = false) {
        if (!taken && likely)
            state.pc += 4;
        else
            state.slot = taken ? destination : state.pc + 8;
    }
    template <unsigned size> Scalar load(const Bus& bus, Word address) const {
        static_assert(size == 1 || size == 2 || size == 4 || size == 8);
        const auto p = addressOf(address);
        if (p % size)
            throw std::runtime_error("unaligned EE load");
        if (p - romBase.value <= romSize - size) {
            const auto lo = bus.peek(p & ~3u);
            if (!lo)
                throw std::runtime_error("missing EE ROM");
            if constexpr (size == 8)
                return *lo | (Scalar(bus.peek(p + 4).value()) << 32);
            if constexpr (size == 4)
                return extend(*lo);
            if constexpr (size < 4)
                return (*lo >> ((p & 3) * 8)) & ((1u << (size * 8)) - 1);
        }
        if (static_cast<Scalar>(p) + size <= ram.size() * sizeof(Word)) {
            Scalar result{};
            std::memcpy(&result, std::as_bytes(std::span(ram)).data() + p, size);
            return size == 4 ? extend(Word(result)) : result;
        }
        if (state.scratchMapped && address - scratchBase <= scratchSize - size) {
            Scalar result{};
            std::memcpy(&result, scratch.data() + (address - scratchBase), size);
            return size == 4 ? extend(Word(result)) : result;
        }
        if constexpr (size == 1) {
            if (p == 0x1f803204)
                return bus.peek(p).value() & 0xff;
        }
        if constexpr (size == 4) {
            if (auto value = bus.eeRead(p))
                return extend(*value);
        }
        throw UnknownRead(address, size);
    }
    template <unsigned size> void store(Bus& bus, Word address, Scalar value) {
        static_assert(size == 1 || size == 2 || size == 4 || size == 8);
        const auto p = addressOf(address);
        if (p % size)
            throw std::runtime_error("unaligned EE store");
        if (static_cast<Scalar>(p) + size <= ram.size() * sizeof(Word)) {
            std::memcpy(std::as_writable_bytes(std::span(ram)).data() + p, &value, size);
            return;
        }
        if (state.scratchMapped && address - scratchBase <= scratchSize - size) {
            std::memcpy(scratch.data() + (address - scratchBase), &value, size);
            return;
        }
        if constexpr (size == 1) {
            if (p == 0x1000f180 && bus.eeTransmit(static_cast<unsigned char>(value)))
                return;
        }
        if constexpr (size == 8) {
            if (bus.eeWriteGs(p, value))
                return;
        }
        if constexpr (size == 2) {
            if (bus.eeWriteOutput(p, std::uint16_t(value)))
                return;
        }
        if (size != 4 || !bus.eeWrite(p, Word(value)))
            throw std::runtime_error("unknown EE write");
    }
    void quad(Word address, unsigned reg, bool storeQuad) {
        const auto p = addressOf(address);
        if ((p & 15) || static_cast<Scalar>(p) + 16 > ram.size() * sizeof(Word))
            throw std::runtime_error("unsupported EE quadword address");
        std::array<Scalar, 2> pair{};
        if (storeQuad) {
            pair = {read(reg), state.upper[reg]};
            std::memcpy(&ram[p / 4], pair.data(), 16);
        } else if (reg) {
            std::memcpy(pair.data(), &ram[p / 4], 16);
            write(reg, pair[0]);
            state.upper[reg] = pair[1];
        }
    }
};
} // namespace iop::ee
