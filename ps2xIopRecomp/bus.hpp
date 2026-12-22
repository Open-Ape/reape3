#pragma once
#include "counter.hpp"
#include "card_dma.hpp"
#include "dma.hpp"
#include "drive.hpp"
#include "ilink.hpp"
#include "sif.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace iop {
using Word = std::uint32_t;
using Cycle = std::uint64_t;
constexpr Word physical(Word addr) {
    return (addr >> 30) == 2 ? addr & 0x1fffffff : addr;
}

struct GuestAddr {
    Word value;
};
struct ImageOffset {
    Word bytes;
};
constexpr GuestAddr romBase{0x1fc00000};
constexpr Word romSize = 0x400000;
constexpr GuestAddr rom1Base{0x1e000000};
constexpr Word smallDvdSize = 0x200000, largeDvdSize = 0x400000;

struct Transaction {
    Cycle cycle;
    Word pc, address, mask, value;
    bool write;
    int dmaChannel{-1};
    bool operator==(const Transaction&) const = default;
};

// GS timing outputs and EE timer 0. Only the ungated HBLANK clock is supported.
struct EeVideo {
    std::array<std::uint64_t, 6> timing{}; // SMODE1/2, SRFSH, SYNCH1/2, SYNCV
    std::array<std::uint16_t, 2> output{}; // SSBUS 1470 and 1472, no readback
    Word mode{};
    std::uint16_t count{};
    bool ntsc() const {
        return ((timing[0] >> 13) & 3) == 2;
    }
    bool operator==(const EeVideo&) const = default;
};

// Disconnected EE debug port, polled 8N1 transmit only. No host output.
struct EeSerial {
    std::array<unsigned char, 8> fifo{};
    Word head{}, count{}, ticks{}, period{}, sent{};
    bool configured{}, reset{};
    bool operator==(const EeSerial&) const = default;
};

// Guest outputs only. Neither port supports general readback.
struct EeRdram {
    EeModel model{};
    Word command{}, data{}, commands{}, writes{};
    bool operator==(const EeRdram&) const = default;
};

class Bus {
    std::span<const unsigned char> rom, rom1;
    std::array<Word, 9> delay{}, expansion{};
    std::array<Word, 2> scratchRange{};
    Drive drive;
    ILink link;
    std::array<Counter, 6> counters{};
    bool hblank{}, vblank{};
    Word ramConfig{}, post{};
    Word eeF500{};
    EeVideo display;
    EeSerial uart;
    EeRdram rdram;
    std::array<std::optional<Word>, 4> memoryOutputs{};
    Dma dma;
    CardDma cards;
    Sif sif;
    template <class Self> static auto configuration(Self& self, Word p) -> decltype(&self.post);
    bool tracing{}, allAccesses{};
    Word mscom{}, smcom{}, msflg{}, smflg{}, control{}, bd6{};
    void record(Word address, Word mask, Word value, bool write, int dmaChannel = -1);
    Word cacheControl{}, mode{}, stat{}, maskBits{}, ctrl{};
    std::array<Word, 64> vectorWriter{};
    std::vector<Word> ram = std::vector<Word>(0x200000 / 4);

  public:
    bool inRom1(Word address) const {
        return physical(address) - rom1Base.value < (rom1.empty() ? largeDvdSize : rom1.size());
    }
    // The owner holds the read-only lease for the lifetime of this machine.
    bool mount(std::span<const unsigned char> bytes, std::span<const unsigned char> dvd = {},
               DriveProfile profile = {}, EeModel processor = EeModel::legacy) {
        if (!rom.empty() || bytes.size() != romSize ||
            (!dvd.empty() && dvd.size() != smallDvdSize && dvd.size() != largeDvdSize))
            return false;
        rom = bytes;
        rom1 = dvd;
        drive.configure(profile);
        rdram.model = processor;
        sif.configure(processor);
        return true;
    }
    explicit Bus(Word probe = 0) : bd6(probe) {}
    bool mountDisc(std::span<const unsigned char> bytes) {
        return drive.mount(bytes);
    }
    Cycle cycle{};
    Word pc{};
    static constexpr std::size_t traceLimit = 16384;
    std::vector<Transaction> events;
    void enableTrace(bool all = false) {
        allAccesses = all;
        events.reserve(traceLimit);
        tracing = true;
    }
    std::optional<DmaBeat> tick(std::span<const DmaRequest> requests = {});
    void resetHardware();
    void retireKernel() {
        vectorWriter.fill(0);
        dma.cancel();
        sif.cancel();
        drive.reset();
        cards.reset();
        stat &= ~(4u | 8u | (1u << 17));
    }
    void mountCard(unsigned slot, ps2x::iop::CardStore* store) {
        cards.mount(slot, store, dma);
    }
    bool writtenBy(GuestAddr at, GuestAddr origin, std::size_t words) const {
        return at.value / 4 < vectorWriter.size() && vectorWriter[at.value / 4] &&
               (vectorWriter[at.value / 4] - origin.value) / 4 < words;
    }
    void video(Blank edge, bool high);
    void dot() {
        stat |= counters[0].step(0, true);
    }
    void raise(Word sources) {
        stat |= sources;
    }
    bool interrupt() const {
        return ctrl && (stat & maskBits);
    }
    bool attachEE(std::span<Word> memory) {
        return sif.attach(memory);
    }
    bool eeInterrupt() const {
        return sif.interrupt();
    }
    bool enqueue(Word ticket, Word tagAddress) {
        return sif.enqueue(ticket, tagAddress);
    }
    Transfer transfer(Word ticket) const {
        return sif.transfer(ticket);
    }
    bool eeWrite(Word addr, Word value);
    bool eeWriteOutput(Word addr, std::uint16_t value);
    bool eeWriteGs(Word addr, std::uint64_t value);
    const EeVideo& eeVideo() const { return display; }
    const EeSerial& eeSerial() const { return uart; }
    const EeRdram& eeRdram() const { return rdram; }
    const auto& eeMemoryOutputs() const { return memoryOutputs; }
    bool eeTransmit(unsigned char value);
    void eeTick();
    std::optional<Word> eeRead(Word addr) const;
    std::optional<Word> peek(Word addr) const;
    // Addresses here identify a word. Masks always use its physical byte lanes.
    std::optional<Word> read(Word addr, Word mask);
    bool store(Word addr, Word value, Word mask = ~0u);
};
} // namespace iop
