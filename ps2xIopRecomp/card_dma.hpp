#pragma once
#include "dma.hpp"
#include "../ps2xIOP/src/emulator/devices/ps2_card.h"
#include <cstring>

namespace iop {
// Single equal-length SEND3 card frame in a 144-byte DMA block.
class CardDma {
    using Word = std::uint32_t;
    using Card = ps2x::iop::detail::Ps2Card;
    static constexpr Word base = 0x1f808200;
    static constexpr Word words = 36;
    enum class Phase { idle, send, serial, receive };
    Phase phase{};
    std::array<Card, 2> slots;
    std::array<std::uint8_t, words * 4> frame{}, reply{};
    Word descriptor{}, index{}, delay{}, status{}, irq{};

    static bool valid(const Dma& dma, Word addr, Word direction) {
        const auto start = dma.peek(addr).value();
        return !(start & 3) && start <= 0x200000 - words * 4 && dma.peek(addr + 4) == (0x10000 | words) &&
               (dma.peek(addr + 8).value() & 0x01000703) == (0x01000200 | direction);
    }

  public:
    void mount(unsigned slot, ps2x::iop::CardStore* store, Dma& dma) {
        cancel(dma);
        slots.at(slot).mount(store);
    }
    bool active() const {
        return phase != Phase::idle;
    }
    void reset() {
        for (auto& slot : slots)
            slot.reset();
        phase = Phase::idle;
        descriptor = index = delay = status = irq = 0;
    }
    void cancel(Dma& dma) {
        if (active()) {
            for (auto& slot : slots)
                slot.cancel();
            dma.stop(11);
            dma.stop(12);
            phase = Phase::idle;
        }
    }
    std::optional<Word> peek(Word p) const {
        switch (p - base) {
        case 0:
            return descriptor;
        case 0x68:
            return 0;
        case 0x6c:
            return status;
        case 0x80:
            return irq;
        default:
            return {};
        }
    }
    bool store(Word p, Word value, Dma& dma) {
        if (p == base + 0x80) {
            irq &= ~value;
            return true;
        }
        if (p == base && phase == Phase::idle) {
            descriptor = value;
            return true;
        }
        if (p != base + 0x68)
            return false;
        if (value & 12)
            cancel(dma);
        if (!(value & 1))
            return true;
        const Word tx = (descriptor >> 8) & 511, rx = (descriptor >> 18) & 511;
        if (phase != Phase::idle || (descriptor & 3) < 2 || tx < 2 || tx != rx || tx > frame.size() ||
            !valid(dma, 0x1f801540, 1) || !valid(dma, 0x1f801550, 0))
            return false;
        phase = Phase::send;
        delay = 1000 + 1200 * tx;
        index = 0;
        return true;
    }
    Word tick() {
        if (phase != Phase::serial || --delay)
            return 0;
        const auto length = (descriptor >> 8) & 511;
        reply.fill(0xff);
        const auto result = slots[descriptor & 1].exchange(std::span(frame).first(length),
                                                           std::span(reply).first(length));
        status = result.status == Card::Status::Answered ? 0x1100 : 0x1d100;
        phase = Phase::receive;
        irq = 1;
        return 1u << 17;
    }
    std::optional<DmaRequest> request() const {
        if (phase == Phase::send)
            return DmaRequest{11, {}};
        if (phase == Phase::receive) {
            Word value;
            std::memcpy(&value, reply.data() + 4 * index, 4);
            return DmaRequest{12, value};
        }
        return {};
    }
    void accept(Word value) {
        if (phase == Phase::send)
            std::memcpy(frame.data() + 4 * index, &value, 4);
        if (++index == words) {
            index = 0;
            phase = phase == Phase::send ? Phase::serial : Phase::idle;
        }
    }
};
} // namespace iop
