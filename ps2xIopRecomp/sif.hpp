#pragma once
#include "dma.hpp"
#include "ee_chains.hpp"
#include <algorithm>

namespace iop {
// Hardware wires only. The EE owns this RAM for the lifetime of the bus.
enum class EeModel { legacy, mChassis };

class Sif {
    using Word = std::uint32_t;
    using Quad = std::array<Word, 4>;
    static constexpr Word start = 0x100;
    static constexpr Word tx = 0x1000c400;
    static constexpr Word rx = 0x1000c000;
    struct Fifo {
        std::array<Word, 128> words{};
        unsigned head{}, size{};
        bool full() const {
            return size > words.size() - 4;
        }
        void push(Word value) {
            words[(head + size++) % words.size()] = value;
        }
        Word pop() {
            const Word value = words[head];
            head = (head + 1) % words.size();
            --size;
            return value;
        }
        Quad popQuad() {
            return {pop(), pop(), pop(), pop()};
        }
        void pushQuad(const Quad& data) {
            for (auto word : data)
                push(word);
        }
    } inbound, outbound;
    struct Channel {
        Word chcr{}, madr{}, qwc{}, tadr{};
        bool end{};
    } source, destination;
    // Two IOP tag words followed by the EE tag quadword. The last two
    // lanes overlap the next descriptor and may provide padding on SIF0.
    std::array<Word, 6> header{};
    Quad packet{};
    unsigned headerWords{}, lanes{};
    std::span<Word> ram;
    EeChains chains;
    Word control{}, status{}, padding{};
    Word enable{0x1201}; // D_ENABLER reset profile, bit 16 suspends the EE DMAC

    bool extent(Word addr, Word count) const {
        return !(addr & 15) && std::uint64_t{addr} + 16ull * count <= ram.size_bytes();
    }
    void sourceFault(Dma& dma) {
        dma.stop(10);
        chains.finish(Transfer::fault);
        abortSource();
        status |= 0x8000;
    }
    void sourceTag(Dma& dma) {
        auto& ch = source;
        if (!extent(ch.tadr, 1))
            return sourceFault(dma);
        const auto tag = ram.subspan(ch.tadr / 4, 4);
        const Word id = (tag[0] >> 28) & 7;
        const Word count = tag[0] & 0xffff;
        const Word next = ch.tadr + 16;
        const bool inlineData = id == 1 || id == 7;
        const Word addr = inlineData ? next : tag[1];
        // REFE, CNT, REF, END. Other tag types and scratchpad need
        // separate address spaces or return-stack semantics.
        if ((!inlineData && id != 0 && id != 3) || !extent(addr, count))
            return sourceFault(dma);
        ch.chcr = (ch.chcr & 0xffff) | (tag[0] & 0xffff0000);
        ch.madr = addr;
        ch.tadr = inlineData ? next + 16 * count : next;
        ch.qwc = count;
        ch.end = id == 0 || id == 7 || ((ch.chcr & 0x80) && (tag[0] & 0x80000000));
    }

    void drain(Dma& dma) {
        auto& ch = destination;
        if (!(control & 1) || !(ch.chcr & start))
            return;
        if (!ch.qwc && ch.end) {
            ch.chcr &= ~start;
            status |= 0x20;
            return;
        }
        if (outbound.size < 4)
            return;
        const auto quad = outbound.popQuad();
        if (!ch.qwc) {
            const Word id = (quad[0] >> 28) & 7;
            const Word count = quad[0] & 0xffff;
            if ((id != 0 && id != 1 && id != 7) || !extent(quad[1], count)) {
                abortDestination();
                dma.stop(9);
                status |= 0x8000;
                return;
            }
            ch.chcr = (ch.chcr & 0xffff) | (quad[0] & 0xffff0000);
            ch.madr = quad[1];
            ch.qwc = count;
            ch.end = id == 7 || ((ch.chcr & 0x80) && (quad[0] & 0x80000000));
            return;
        }
        std::copy(quad.begin(), quad.end(), ram.begin() + ch.madr / 4);
        ch.madr += 16;
        --ch.qwc;
    }
    void pump(Dma& dma) {
        if (!(control & 1))
            return;
        if (!(source.chcr & start)) {
            if (status & 0x8040)
                return;
            const auto address = chains.begin();
            if (!address)
                return;
            source = Channel{0x105, 0, 0, *address};
        }
        if (!source.qwc && source.end) {
            source.chcr &= ~start;
            status |= 0x40;
            chains.finish(Transfer::complete);
            return;
        }
        if (inbound.full())
            return;
        if (!source.qwc)
            return sourceTag(dma);
        if (!extent(source.madr, source.qwc))
            return sourceFault(dma);
        for (auto word : ram.subspan(source.madr / 4, 4))
            inbound.push(word);
        source.madr += 16;
        --source.qwc;
    }

  public:
    bool enqueue(Word ticket, Word addr) {
        return extent(addr, 1) && chains.enqueue(ticket, addr);
    }
    Transfer transfer(Word ticket) const {
        return chains.status(ticket);
    }
    bool allowChannelWrite(const Dma& dma, Word addr, Word value, Word mask) {
        const unsigned n = addr < 0x1f801530 ? 9 : 10;
        if (!dma.active(n))
            return true;
        if ((addr & 15) != 8 || !(mask & 0x01000000) || (value & 0x01000000))
            return false;
        if (n == 9)
            abortDestination();
        else
            abortSource();
        return true;
    }
    void abortDestination() {
        destination.chcr &= ~start;
        outbound = {};
        headerWords = lanes = 0;
    }
    void abortSource() {
        chains.cancel();
        source.chcr &= ~start;
        inbound = {};
        padding = 0;
    }
    bool attach(std::span<Word> memory) {
        if (!ram.empty() || memory.empty() || memory.size_bytes() > 0x2000000)
            return false;
        ram = memory;
        return true;
    }
    void cancel() {
        abortSource();
        abortDestination();
        chains = {};
        source = {};
        destination = {};
        status &= ~0x8060u;
    }
    void configure(EeModel model) {
        enable = model == EeModel::mChassis ? 0x4111 : 0x1201;
    }
    void reset() {
        const auto memory = ram;
        const auto revision = enable & 0xffff;
        *this = {};
        ram = memory;
        enable = revision;
    }
    bool interrupt() const {
        return (status & 0x8000) || (status & (status >> 16) & 0x60);
    }
    std::optional<Word> read(Word addr) const {
        switch (addr) {
        case 0x1000e000:
            return control;
        case 0x1000e010:
            return status;
        case 0x1000f520:
            return enable;
        case rx:
            return destination.chcr;
        case rx + 0x10:
            return destination.madr;
        case rx + 0x20:
            return destination.qwc;
        case tx:
            return source.chcr;
        case tx + 0x10:
            return source.madr;
        case tx + 0x20:
            return source.qwc;
        case tx + 0x30:
            return source.tadr;
        default:
            return {};
        }
    }
    bool write(Word addr, Word value, Dma& dma) {
        if (addr == 0x1000f590) {
            enable = (enable & 0xffffu) | (value & 0xff0000u);
            return true;
        }
        if (addr == 0x1000e000) {
            control = value;
            return true;
        }
        if (addr == 0x1000e010) {
            status &= ~(value & 0x8060);
            status ^= value & 0x600000;
            return true;
        }
        if (addr == rx + 0x20) {
            if ((destination.chcr & start) || value)
                return false;
            destination.qwc = 0;
            return true;
        }
        if (addr == rx) {
            if (value & start) {
                if ((destination.chcr & start) || ram.empty() || (value & 0x4c) != 4)
                    return false;
            } else if (destination.chcr & start) {
                dma.stop(9);
                abortDestination();
            }
            destination = Channel{value};
            return true;
        }
        if ((source.chcr & start) || chains.pending()) {
            if (addr != tx || (value & start))
                return false;
            dma.stop(10);
            abortSource();
        }
        switch (addr) {
        case tx:
            // DIR only selects direction on VIF1 and SIF2. The retail
            // kernel starts this fixed source channel with DIR clear.
            if ((value & start) && (ram.empty() || (value & 0x48)))
                return false;
            source.chcr = value;
            source.end = !(value & 4);
            return true;
        case tx + 0x10:
            source.madr = value;
            return true;
        case tx + 0x20:
            source.qwc = value & 0xffff;
            return true;
        case tx + 0x30:
            source.tadr = value;
            return true;
        default:
            return false;
        }
    }
    void tick(Dma& dma) {
        if (enable & 0x10000)
            return;
        pump(dma);
        drain(dma);
    }
    std::optional<DmaRequest> sendRequest() const {
        if (outbound.full())
            return {};
        return DmaRequest{9, {}};
    }
    Word sendAddress(const Dma& dma) const {
        return dma.needsTag(9) ? dma.tagAddress() + 4 * headerWords : dma.address(9);
    }
    void sendWord(Dma& dma, Word value) {
        if (dma.needsTag(9)) {
            header[headerWords++] = value;
            if (headerWords < header.size())
                return;
            headerWords = 0;
            if (!dma.beginTag(9, header[0], header[1]))
                return abortDestination();
            packet = {header[2], header[3], header[4], header[5]};
            outbound.pushQuad(packet);
            return;
        }
        packet[lanes++] = value;
        dma.advance(9);
        if (lanes == 4 || dma.needsTag(9)) {
            // A partial quad retains the preceding quad's unused lanes.
            outbound.pushQuad(packet);
            lanes = 0;
        }
    }
    std::optional<DmaRequest> receiveRequest(bool tag) const {
        if (inbound.size < (tag ? 4u : 1u))
            return {};
        return DmaRequest{10, inbound.words[inbound.head]};
    }
    Quad receiveTag() {
        const auto tag = inbound.popQuad();
        padding = (4 - (tag[1] & 3)) & 3;
        return tag;
    }
    void receiveWord(bool last) {
        inbound.pop();
        if (last)
            for (Word i = 0; i < padding; ++i)
                inbound.pop();
    }
};
} // namespace iop
