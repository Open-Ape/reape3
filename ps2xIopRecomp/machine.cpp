#include "machine.hpp"
#include <new>

namespace iop {
void Machine::multiply(Word a, Word b, bool sign) {
    const Cycle result = sign ? static_cast<Cycle>(std::int64_t{signed32(a)} * signed32(b)) : Cycle{a} * b;
    cpu.hi = static_cast<Word>(result >> 32);
    cpu.lo = static_cast<Word>(result);
}

void Machine::divide(Word a, Word b, bool sign) {
    const std::int64_t x = sign ? std::int64_t{signed32(a)} : a;
    const std::int64_t y = sign ? std::int64_t{signed32(b)} : b;
    cpu.lo = static_cast<Word>(y ? x / y : (x < 0 ? 1 : -1));
    cpu.hi = static_cast<Word>(y ? x % y : x);
}

void Machine::checked(Word reg, Word a, Word b, bool subtract) {
    const std::int64_t rhs = signed32(b);
    const auto result = signed32(a) + (subtract ? -rhs : rhs);
    if (result < INT32_MIN || result > INT32_MAX)
        return fault(12, 0);
    write(reg, static_cast<Word>(result));
}

void Machine::mtc0(Word reg, Word value) {
    if (reg == 13)
        cpu.cop[13] = (cpu.cop[13] & ~0x300u) | (value & 0x300);
    else if (reg == 12)
        cpu.cop[12] = value & 0xf27fff3fu;
    else if (reg != 15 && reg != 8)
        cpu.cop[reg] = value;
}

void Machine::rfe() {
    auto& sr = cpu.cop[12];
    sr = (sr & ~15u) | ((sr >> 2) & 15);
}

Stop Machine::exception(Word code) {
    if (cpu.load)
        cpu.r[cpu.load->reg] = cpu.load->value;
    cpu.load.reset();
    auto& sr = cpu.cop[12];
    if (code == 4 || code == 5)
        cpu.cop[8] = badAddress;
    cpu.cop[13] = (cpu.cop[13] & 0xff00) | (code << 2) | (cpu.slot ? 0x80000000u : 0u);
    if (code == 11)
        cpu.cop[13] |= unavailable << 28;
    cpu.cop[14] = cpu.slot ? cpu.slot->owner : cpu.pc;
    sr = (sr & ~63u) | ((sr << 2) & 63);
    cpu.pc = (sr & 0x400000) ? 0xbfc00180 : 0x80000080;
    cpu.slot.reset();
    cause = 0;
    bus.tick();
    ++cpu.cycles;
    return Stop::exception;
}

Stop Machine::run(Cycle deadline, Observer* observer) try {
    while (cpu.cycles < deadline) {
        if (bus.eeInterrupt())
            return Stop::peerInterrupt;
        bus.cycle = cpu.cycles;
        bus.pc = cpu.pc;
        clock.deliver(cpu.cycles, bus);
        auto& pending = cpu.cop[13];
        pending = (pending & ~0x400u) | (bus.interrupt() ? 0x400u : 0u);
        const Word status = cpu.cop[12];
        if ((status & 1) && (pending & status & 0xff00))
            return exception(0);
        if (cpu.pc & 3) {
            badAddress = cpu.pc;
            return exception(4);
        }
        Entry entry = nullptr;
        if (auto stop = resolve(entry, observer))
            return *stop;
        written = 0;
        entry(*this);
        if (cpu.load && cpu.load->reg != written)
            cpu.r[cpu.load->reg] = cpu.load->value;
        cpu.load = nextLoad;
        nextLoad.reset();
        if (cause == 7)
            return Stop::busFault;
        if (cause)
            return exception(cause);
        if (nextSlot && cpu.slot)
            return Stop::unpredictable;
        const auto transfer = cpu.slot;
        cpu.pc = transfer ? transfer->target : cpu.pc + 4;
        cpu.slot = nextSlot;
        nextSlot.reset();
        bus.tick();
        ++cpu.cycles;
        if (transfer && transfer->call && handoff && !updated && !completeCall(transfer->owner))
            return Stop::mutation;
    }
    return Stop::deadline;
} catch (const std::bad_alloc&) {
    return Stop::resource;
}
} // namespace iop
