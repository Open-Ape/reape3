#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace iop {
// A device holds its request until the bus grants it. An input word goes
// to RAM, an empty input requests a word from RAM.
struct DmaRequest {
    unsigned channel;
    std::optional<std::uint32_t> input;
};
struct DmaBeat {
    unsigned channel;
    std::uint32_t data;
};

class Dma {
    using Word = std::uint32_t;
    static constexpr Word addressMask = 0xffffff;
    static constexpr Word busy = 1u << 24;
    struct Channel {
        Word madr{}, bcr{}, chcr{}, tadr{};
        Word remaining{}, tag{};
    };
    std::array<Channel, 13> channels{};
    Word dpcr{0x07777777}, dpcr2{}, dpcr3{}, dicr{}, dicr2{}, enable{};
    Word interruptControl{1};
    bool line{};
    std::optional<unsigned> owner;

    static constexpr unsigned index(Word p) {
        if (p - 0x1f801080 < 0x70)
            return (p - 0x1f801080) / 16;
        if (p - 0x1f801500 < 0x60)
            return (p - 0x1f801500) / 16 + 7;
        return 13;
    }
    template <class Self> static auto reg(Self& self, Word p) -> decltype(&self.enable) {
        switch (p) {
        case 0x1f8010f0:
            return &self.dpcr;
        case 0x1f8010f4:
            return &self.dicr;
        case 0x1f801570:
            return &self.dpcr2;
        case 0x1f801574:
            return &self.dicr2;
        case 0x1f801578:
            return &self.enable;
        case 0x1f80157c:
            return &self.interruptControl;
        case 0x1f8015f0:
            return &self.dpcr3;
        }
        if (index(p) >= self.channels.size() || (p & 3))
            return nullptr;
        auto& channel = self.channels[index(p)];
        switch (p & 15) {
        case 0:
            return &channel.madr;
        case 4:
            return &channel.bcr;
        case 8:
            return &channel.chcr;
        default:
            return &channel.tadr;
        }
    }

    void completion(unsigned n) {
        auto& bank = n < 7 ? dicr : dicr2;
        const Word bit = 1u << (n % 7);
        if ((interruptControl & 1) && (dicr & 0x800000) && (bank & (bit << 16)))
            bank |= bit << 24;
    }

  public:
    bool active(unsigned n) const {
        return (channels[n].chcr & busy) != 0;
    }
    void stop(unsigned n) {
        auto& ch = channels[n];
        ch.chcr &= ~busy;
        ch.remaining = 0;
        ch.tag = 0;
        if (owner == n)
            owner.reset();
    }
    // Acknowledge the source and the INTC latch separately. Keeping a
    // source high must not post another IRQ on each CPU step.
    Word interruptEdge() {
        const bool pending = (dicr & 0x7f000000) || (dicr2 & 0x3f000000);
        const bool master = (dicr & 0x8000) || ((interruptControl & 1) && (dicr & 0x800000) && pending);
        dicr = (dicr & 0x7fffffff) | (master ? 0x80000000u : 0);
        const bool old = line;
        line = master && !(interruptControl & 2);
        return line && !old ? 8u : 0u;
    }
    void cancel() {
        for (unsigned n = 0; n < channels.size(); ++n)
            stop(n);
        dicr &= 0x00ff007f;
        dicr2 &= 0x003f0610;
        line = false;
    }
    std::optional<Word> peek(Word p) const {
        if (const auto* value = reg(*this, p))
            return *value;
        return {};
    }
    bool store(Word p, Word value, Word mask) {
        // Retail DMACMAN clears one extra slot. Accept just the observed
        // initialization writes, without exposing a channel numbered 13.
        if (p == 0x1f801560 || p == 0x1f801564 || p == 0x1f801568)
            return !value && mask == ~0u;
        auto* dest = reg(*this, p);
        if (!dest)
            return false;
        if (dest == &dicr || dest == &dicr2) {
            const auto controls = mask & (dest == &dicr ? 0x00ff807fu : 0x003f0610u);
            const auto ack = value & mask & 0x7f000000;
            *dest = (*dest & ~(controls | ack)) | (value & controls);
            return true;
        }
        *dest = (*dest & ~mask) | (value & mask);
        const auto n = index(p);
        if (n < channels.size()) {
            if ((p & 15) == 0 || (p & 15) == 12)
                *dest &= addressMask;
            if ((p & 15) == 8 && !(*dest & busy))
                stop(n);
        }
        return true;
    }

    const DmaRequest* grant(std::span<const DmaRequest> requests,
                            std::span<const std::optional<DmaRequest>> devices) const {
        if (!(enable & 1))
            return nullptr;
        const DmaRequest* best = nullptr;
        Word rank = 8;
        const auto consider = [&](const DmaRequest& request) {
            const auto n = request.channel;
            if (n >= channels.size())
                return;
            const auto& ch = channels[n];
            const auto field = ((n < 7 ? dpcr : dpcr2) >> (4 * (n % 7))) & 15;
            if (field < 8 || !(ch.chcr & busy) || bool(ch.chcr & 1) == request.input.has_value())
                return;
            if (n == 9) {
                if ((ch.chcr & 0x703) != 0x701)
                    return;
            } else if (n == 10) {
                if ((ch.chcr & 0x703) != 0x300)
                    return;
            } else if ((ch.chcr & 0x700) != 0x200 || !(ch.bcr >> 16))
                return;
            const Word priority = owner == n ? 0 : 1 + (field & 7);
            if (!best || priority < rank || (priority == rank && n > best->channel)) {
                rank = priority;
                best = &request;
            }
        };
        for (const auto& device : devices)
            if (device)
                consider(*device);
        for (const auto& request : requests)
            if (request.channel != 9 && request.channel != 10)
                consider(request);
        return best;
    }

    Word address(unsigned n) const {
        return channels[n].madr;
    }
    void error(unsigned n) {
        stop(n);
        dicr |= 0x8000;
    }
    bool needsTag(unsigned n) const {
        return !channels[n].remaining;
    }
    void finishTag(unsigned n) {
        const auto tag = channels[n].tag;
        if ((tag & 0x40000000) && (dicr2 & (1u << n)) && (interruptControl & 1))
            dicr2 |= 1u << (24 + n - 7);
        if (tag & 0x80000000) {
            stop(n);
            completion(n);
        }
    }
    Word tagAddress() const {
        return channels[9].tadr;
    }
    bool beginTag(unsigned n, Word tag, Word count) {
        auto& ch = channels[n];
        ch.tag = tag;
        ch.madr = tag & addressMask;
        ch.remaining = count & addressMask;
        if (ch.madr & 3) {
            error(n);
            return false;
        }
        if (n == 9)
            ch.tadr += 16;
        if (!ch.remaining)
            finishTag(n);
        return true;
    }
    void advance(unsigned n) {
        auto& ch = channels[n];
        if (n == 9 || n == 10) {
            ch.madr += 4;
            if (!--ch.remaining)
                finishTag(n);
            return;
        }
        owner = n;
        if (!ch.remaining) {
            ch.remaining = ch.bcr & 0xffff;
            if (!ch.remaining)
                ch.remaining = 65536;
        }
        ch.madr = ((ch.chcr & 2) ? ch.madr - 4 : ch.madr + 4) & addressMask;
        if (--ch.remaining)
            return;
        ch.bcr -= 0x10000;
        owner.reset();
        if (!(ch.bcr >> 16) || (n < 7 && (dicr & (1u << n))))
            completion(n);
        if (!(ch.bcr >> 16))
            stop(n);
    }
};
} // namespace iop
