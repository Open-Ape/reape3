#include "machine.hpp"

namespace iop {
namespace {
constexpr Word lanes(Word size) {
    return ~0u >> (32 - size * 8);
}
} // namespace

void Machine::queue(Word reg, Word value, bool merge) {
    if (reg)
        nextLoad = Load{reg, value, merge};
}

void Machine::load(Word reg, Word address, Word size, bool sign) {
    if (address & (size - 1))
        return fault(4, address);
    const auto shift = (address & 3) * 8;
    auto data = bus.read(address & ~3u, lanes(size) << shift);
    if (!data)
        return fault(7, address);
    const auto top = sign ? 1u << (size * 8 - 1) : 0;
    queue(reg, ((*data >> shift) ^ top) - top);
}

void Machine::store(Word address, Word data, Word size) {
    if (address & (size - 1))
        return fault(5, address);
    if ((cpu.cop[12] & 0x10000) && address < 0xa0000000)
        return; // isolated cache store
    const auto shift = (address & 3) * 8;
    if (!bus.store(address & ~3u, data << shift, lanes(size) << shift))
        fault(7, address);
}

void Machine::mergeLoad(Word reg, Word address, bool left) {
    const auto shift = (left ? 3 - (address & 3) : address & 3) * 8;
    auto data = bus.read(address & ~3u, ~0u);
    if (!data)
        return fault(7, address);
    const auto prev = cpu.load && cpu.load->merge && cpu.load->reg == reg ? cpu.load->value : cpu.r[reg];
    const auto mask = left ? ~0u << shift : ~0u >> shift;
    queue(reg, (prev & ~mask) | (left ? *data << shift : *data >> shift), true);
}

void Machine::mergeStore(Word address, Word data, bool left) {
    const auto shift = (left ? 3 - (address & 3) : address & 3) * 8;
    if (!bus.store(address & ~3u, left ? data >> shift : data << shift, left ? ~0u >> shift : ~0u << shift))
        fault(7, address);
}
} // namespace iop
