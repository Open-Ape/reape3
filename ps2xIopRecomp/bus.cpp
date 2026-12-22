#include "bus.hpp"
#include <cstring>
#include <stdexcept>

namespace iop {
template <class Self> auto Bus::configuration(Self& self, Word p) -> decltype(&self.post) {
    if (p & 3)
        return nullptr;
    if (p - 0x1f801000 < 4 * self.delay.size())
        return &self.delay[(p - 0x1f801000) / 4];
    if (p - 0x1f801400 < 4 * self.expansion.size())
        return &self.expansion[(p - 0x1f801400) / 4];
    if (p == 0xfffe0140 || p == 0xfffe0144)
        return &self.scratchRange[(p - 0xfffe0140) / 4];
    if (p == 0x1f801060)
        return &self.ramConfig;
    if (p == 0x1f802070)
        return &self.post;
    return nullptr;
}

void Bus::resetHardware() {
    Bus clean(bd6);
    clean.rom = rom;
    clean.rom1 = rom1;
    clean.drive = drive;
    clean.drive.reset();
    clean.cards = cards;
    clean.cards.reset();
    clean.sif = sif;
    clean.sif.reset();
    clean.rdram.model = rdram.model;
    clean.cycle = cycle;
    if (tracing)
        clean.enableTrace(allAccesses);
    *this = std::move(clean);
}

std::optional<DmaBeat> Bus::tick(std::span<const DmaRequest> requests) {
    for (unsigned i = 0; i < counters.size(); ++i)
        stat |= counters[i].step(i);
    stat |= cards.tick();
    stat |= drive.tick();
    sif.tick(dma);
    const std::array devices{cards.request(), sif.receiveRequest(dma.needsTag(10)), sif.sendRequest(),
                             drive.request()};
    const auto* grant = dma.grant(requests, devices);
    if (!grant)
        return {};
    const auto n = grant->channel;
    if (n == 10 && dma.needsTag(10)) {
        const auto tag = sif.receiveTag();
        if (!dma.beginTag(10, tag[0], tag[1]))
            sif.abortSource();
        stat |= dma.interruptEdge();
        return {};
    }
    const auto addr = n == 9 ? sif.sendAddress(dma) : dma.address(n);
    if ((addr & 3) || addr / 4 >= ram.size()) {
        if (n == 3)
            drive.abort();
        if (n == 9)
            sif.abortDestination();
        if (n == 10)
            sif.abortSource();
        dma.error(n);
        stat |= dma.interruptEdge();
        return {};
    }
    auto& word = ram[addr / 4];
    if (grant->input) {
        word = *grant->input;
        if (addr / 4 < vectorWriter.size())
            vectorWriter[addr / 4] = 0;
    }
    record(addr, ~0u, word, grant->input.has_value(), static_cast<int>(n));
    if (devices[0] && grant == &*devices[0])
        cards.accept(word);
    if (devices[3] && grant == &*devices[3])
        drive.accept();
    if (n == 9)
        sif.sendWord(dma, word);
    else
        dma.advance(n);
    if (n == 10)
        sif.receiveWord(dma.needsTag(n));
    stat |= dma.interruptEdge();
    return DmaBeat{n, word};
}

void Bus::video(Blank edge, bool high) {
    auto& state = edge == Blank::horizontal ? hblank : vblank;
    if (state == high)
        return;
    state = high;
    if (edge == Blank::vertical) {
        stat |= high ? 1u : 0x800u;
        counters[1].gate(high);
        counters[3].gate(high);
    } else {
        counters[0].gate(high);
        if (high && (display.mode & 0x80))
            ++display.count;
        if (high)
            stat |= counters[1].step(1, true) | counters[3].step(3, true);
    }
}

std::optional<Word> Bus::peek(Word addr) const {
    if (addr == 0xfffe0130)
        return cacheControl;
    const Word p = physical(addr);
    const bool dvd = inRom1(p);
    if (dvd || p - romBase.value < rom.size()) {
        const auto bytes = dvd ? rom1 : rom;
        if (bytes.empty())
            throw std::runtime_error("ROM1 required. Supply the matching DVD ROM after ROM0 and disc.");
        if (p & 3)
            return {};
        const auto base = dvd ? rom1Base : romBase;
        Word value;
        std::memcpy(&value, bytes.data() + (p - base.value), sizeof value);
        return value;
    }
    if (p < 0x200000 && !(p & 3))
        return ram[p / 4];
    if (const auto i = Counter::index(p); i < counters.size())
        return counters[i].peek(p);
    if (auto value = dma.peek(p))
        return value;
    if (auto value = cards.peek(p))
        return value;
    if (auto* reg = configuration(*this, p))
        return *reg;
    switch (p) {
    case 0x1f803204:
        return 0; // optional expansion probe, no peripheral on this profile
    case 0x1f80146c:
        return 0x00300000; // DEV9 expansion bay type in byte 0x146e
    case 0x1d000000:
        return mscom;
    case 0x1d000010:
        return smcom;
    case 0x1d000020:
        return msflg;
    case 0x1d000030:
        return smflg;
    case 0x1d000040:
        return control | 0xf0000002u;
    case 0x1d000060:
        return bd6;
    case 0x1f801450:
        return mode;
    case 0x1f801070:
        return stat;
    case 0x1f801074:
        return maskBits;
    case 0x1f801078:
        return ctrl;
    }
    return link.peek(p - ILink::base);
}

std::optional<Word> Bus::read(Word addr, Word mask) {
    if (physical(addr) - ILink::base < 0x80 && mask != ~0u)
        return {};
    if (Drive::owns(physical(addr))) {
        const auto data = drive.read(physical(addr), mask);
        if (data)
            record(addr, mask, *data, false);
        return data;
    }
    if (auto value = peek(addr)) {
        record(addr, mask, *value & mask, false);
        if (physical(addr) == 0x1f801078 && (mask & 1))
            ctrl = 0;
        if (const auto i = Counter::index(physical(addr));
            i < counters.size() && (addr & 15) == 4 && (mask & 0x1800))
            counters[i].acknowledge();
        return *value & mask;
    }
    return {};
}

bool Bus::store(Word addr, Word value, Word mask) {
    if (physical(addr) - ILink::base < 0x80) {
        if (mask != ~0u || !link.store(physical(addr) - ILink::base, value))
            return false;
        record(addr, mask, value, true);
        return true;
    }
    if (physical(addr) - 0x1f808200 <= 0x80) {
        if (mask != ~0u || !cards.store(physical(addr), value, dma))
            return false;
        record(addr, mask, value, true);
        return true;
    }
    if (Drive::owns(physical(addr))) {
        if (!drive.store(physical(addr), value, mask, cycle))
            return false;
        record(addr, mask, value & mask, true);
        return true;
    }
    if (physical(addr) == 0x16000008 && mask == 0xffff0000) {
        record(addr, mask, value & mask, true);
        return true; // unconnected expansion output
    }
    if (cards.active() && physical(addr) - 0x1f801540 < 0x20) {
        if ((addr & 15) != 8 || !(mask & 0x01000000) || (value & 0x01000000))
            return false;
        cards.cancel(dma);
    }
    if (physical(addr) - 0x1f801520 < 0x20 && !sif.allowChannelWrite(dma, physical(addr), value, mask))
        return false;
    if (physical(addr) >= 0x1f801080 && dma.store(physical(addr), value, mask)) {
        record(addr, mask, value & mask, true);
        stat |= dma.interruptEdge();
        return true;
    }
    const auto prior = peek(addr);
    if (!prior)
        return false;
    record(addr, mask, value & mask, true);
    const auto next = (*prior & ~mask) | (value & mask);
    if (const auto i = Counter::index(physical(addr)); i < counters.size()) {
        counters[i].store(physical(addr), next);
        return true;
    }
    switch (physical(addr)) {
    case 0x1d000000:
        return false;
    case 0x1d000010:
        smcom = next;
        return true;
    case 0x1d000020:
        msflg &= ~(value & mask);
        return true;
    case 0x1d000030:
        smflg |= value & mask;
        return true;
    case 0x1d000040:
        control ^= value & mask & 0xf0;
        return true;
    case 0x1d000060:
        return false;
    case 0x1f801450:
        mode = next;
        return true;
    case 0x1f801070:
        stat &= next;
        return true;
    case 0x1f801074:
        maskBits = next;
        return true;
    case 0x1f801078:
        ctrl = next & 1;
        return true;
    }
    if (addr == 0xfffe0130) {
        cacheControl = value & mask;
        return true;
    }
    if (auto* reg = configuration(*this, physical(addr))) {
        *reg = next;
        return true;
    }
    // The BEV handler attempts diagnostic stores into the ROM window.
    // A mounted mask ROM observes the transaction but cannot be programmed.
    if (physical(addr) >= 0x200000)
        return inRom1(addr) || physical(addr) - romBase.value < rom.size();
    const auto index = physical(addr) / 4;
    if (index < vectorWriter.size())
        vectorWriter[index] = mask == ~0u ? physical(pc) : 0;
    ram[index] = next;
    return true;
}

void Bus::record(Word address, Word mask, Word value, bool write, int dmaChannel) {
    if (tracing &&
        (allAccesses || (physical(address) >= 0x200000 && physical(address) - romBase.value >= romSize)) &&
        events.size() < traceLimit)
        // Keep only ROM1 transaction metadata. The CPU still receives the original word.
        events.push_back({cycle, pc, address, mask, inRom1(address) ? 0u : value, write, dmaChannel});
}

bool Bus::eeWriteOutput(Word address, std::uint16_t value) {
    if (address != 0x1f801470 && address != 0x1f801472)
        return false;
    display.output[(address >> 1) & 1] = value;
    return true;
}

bool Bus::eeWriteGs(Word address, std::uint64_t value) {
    if (address < 0x12000010 || address > 0x12000060 || (address & 15))
        return false;
    display.timing[(address - 0x12000010) / 16] = value;
    return true;
}

bool Bus::eeTransmit(unsigned char value) {
    if (!uart.configured || uart.reset || !uart.period || uart.count >= uart.fifo.size())
        return false;
    uart.fifo[(uart.head + uart.count) % uart.fifo.size()] = value;
    ++uart.count;
    return true;
}

void Bus::eeTick() {
    if (!uart.count || ++uart.ticks < uart.period)
        return;
    uart.head = (uart.head + 1) % Word(uart.fifo.size());
    uart.ticks = 0;
    --uart.count;
    ++uart.sent;
}

bool Bus::eeWrite(Word address, Word value) {
    switch (address) {
    // Record controller output only. No register readback or completion.
    case 0x1000f410: memoryOutputs[0] = value; break;
    case 0x1000f480: memoryOutputs[1] = value; break;
    case 0x1000f490: memoryOutputs[2] = value; break;
    case 0x1000f4c0: memoryOutputs[3] = value; break;
    case 0x1000f430:
        if (rdram.model != EeModel::mChassis || !(value >> 31))
            return false;
        rdram.command = value;
        ++rdram.commands;
        break;
    case 0x1000f440:
        if (rdram.model != EeModel::mChassis)
            return false;
        rdram.data = value;
        ++rdram.writes;
        break;
    case 0x1000f100: // line control, internal clock and 8N1
        if (value != 0x20)
            return false;
        uart.configured = true;
        break;
    case 0x1000f120: // no interrupt delivery
        return !value;
    case 0x1000f140:
        if (value && value != 7)
            return false;
        uart.reset = value != 0;
        if (uart.reset)
            uart.count = uart.head = uart.ticks = 0;
        break;
    case 0x1000f150: // ten serial bits per frame
        if (!(value & 255) || value >> 10 || uart.count)
            return false;
        uart.period = (2560u * (value & 255)) << (2 * (value >> 8));
        break;
    case 0x10000010:
        if (value && value != 3 && value != 0x83)
            return false;
        display.mode = value;
        break;
    case 0x1000f500:
        eeF500 = value & 3;
        break;
    case 0x1000f200:
        mscom = value;
        break;
    case 0x1000f220:
        msflg |= value;
        break;
    case 0x1000f230:
        smflg &= ~value;
        break;
    default:
        return sif.write(address, value, dma);
    }
    return true;
}

std::optional<Word> Bus::eeRead(Word address) const {
    switch (address) {
    case 0x1000f130:
        return uart.count ? uart.count << 12 : 2u;
    case 0x10000000:
        return display.count;
    case 0x1000f500:
        return eeF500;
    case 0x1000f200:
        return mscom;
    case 0x1000f210:
        return smcom;
    case 0x1000f220:
        return msflg;
    case 0x1000f230:
        return smflg;
    default:
        return sif.read(address);
    }
}
} // namespace iop
