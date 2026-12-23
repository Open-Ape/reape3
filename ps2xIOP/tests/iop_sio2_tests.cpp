// Adapted from TaylorNAlbarnaz/PS2Recomp ac9efa070638ad3b3accd284de6f898d5ab271d1.
// GPL-3.0; AE3 peripheral tests. No card files are accessed.
#include "emulator/core/iop_memory.h"
#include "emulator/devices/iop_dualshock2.h"
#include "emulator/devices/iop_sio2.h"
#include "ps2x/iop/iop_host.h"

#include "ps2x/iop/card_ecc.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <string_view>
#include <vector>

namespace
{
    using namespace ps2x::iop;
    using namespace ps2x::iop::detail;

    class PadHost final : public IopHost
    {
    public:
        bool readGuest(uint32_t, void *, size_t) const override { return false; }
        bool writeGuest(uint32_t, const void *, size_t) override { return false; }
        bool zeroGuest(uint32_t, size_t) override { return false; }
        bool normalizeGuestAddress(uint32_t, uint32_t &) const override { return false; }
        uint32_t allocateIopHandle(IopHandleKind) override { return 1u; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0u; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, GuestBuffer, GuestBuffer) override {}
        std::string hostPath(HostPathKind) const override { return {}; }
        std::string translateGuestPath(std::string_view path) const override { return std::string(path); }
        uint64_t openHostFile(std::string_view) override { return 0u; }
        bool hostFileSize(uint64_t, uint64_t &) const override { return false; }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &) override { return false; }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const MemoryCardRequest &) override { return 0; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override { return false; }
        void log(LogLevel, std::string_view) override {}

        bool readPad(uint32_t port, PadInputState &state) override
        {
            ++polls;
            state = port == 0u ? pad : PadInputState{};
            return state.connected;
        }

        void padVibration(uint32_t, uint8_t smallMotor, uint8_t largeMotor) override
        {
            lastSmall = smallMotor;
            lastLarge = largeMotor;
        }

        PadInputState pad = []
        {
            PadInputState state;
            state.connected = true;
            return state;
        }();
        unsigned polls = 0;
        uint8_t lastSmall = 0u;
        uint8_t lastLarge = 0u;
    };

    bool expect(bool condition, std::string_view message)
    {
        if (!condition)
            std::cerr << "FAIL: " << message << '\n';
        return condition;
    }

    std::vector<uint8_t> exchange(VirtualDualShock2 &pad, std::vector<uint8_t> command, const PadInputState &input)
    {
        std::vector<uint8_t> response(command.size());
        (void)pad.transfer(command, response, input);
        return response;
    }

    bool testDigitalPoll()
    {
        VirtualDualShock2 pad;
        PadInputState input;
        input.connected = true;
        input.buttons = PadButton::Cross | PadButton::Start;
        const auto response = exchange(pad, {0x01, 0x42, 0x00, 0x00, 0x00}, input);
        return expect(response == std::vector<uint8_t>{0xFF, 0x41, 0x5A, 0xF7, 0xBF}, "digital poll reply") &&
               expect(exchange(pad, {0x81, 0x42, 0x00}, input) == std::vector<uint8_t>{0xFF, 0xFF, 0xFF}, "memory card address answered by pad") &&
               expect(exchange(pad, {0x01, 0x45, 0x00, 0x00, 0x00}, input)[1] == 0xFF, "config-only command answered outside config");
    }

    bool testAnalogConfiguration()
    {
        VirtualDualShock2 pad;
        PadInputState input;
        input.connected = true;
        input.leftX = 0x00u;
        input.rightY = 0xFFu;
        input.buttons = PadButton::Triangle;
        input.pressure[static_cast<size_t>(PadPressure::Triangle)] = 0xC0u;

        (void)exchange(pad, {0x01, 0x43, 0x00, 0x01, 0x00}, input);
        if (!expect(pad.inConfig() && pad.modeId() == 0xF3u, "enter config"))
            return false;
        const auto model = exchange(pad, {0x01, 0x45, 0x00, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A}, input);
        if (!expect(model == std::vector<uint8_t>{0xFF, 0xF3, 0x5A, 0x03, 0x02, 0x00, 0x02, 0x01, 0x00}, "digital model query"))
            return false;
        (void)exchange(pad, {0x01, 0x44, 0x00, 0x01, 0x03, 0x00, 0x00, 0x00, 0x00}, input);
        (void)exchange(pad, {0x01, 0x4D, 0x00, 0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF}, input);
        const auto act = exchange(pad, {0x01, 0x46, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00}, input);
        if (!expect(act == std::vector<uint8_t>{0xFF, 0xF3, 0x5A, 0x00, 0x00, 0x01, 0x01, 0x01, 0x14}, "actuator query selector 1"))
            return false;
        (void)exchange(pad, {0x01, 0x43, 0x00, 0x00, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A}, input);
        if (!expect(!pad.inConfig() && pad.modeId() == 0x73u, "exit config into analog"))
            return false;

        const auto poll = exchange(pad, {0x01, 0x42, 0x00, 0x01, 0x80, 0x00, 0x00, 0x00, 0x00}, input);
        if (!expect(poll == std::vector<uint8_t>{0xFF, 0x73, 0x5A, 0xFF, 0xEF, 0x80, 0xFF, 0x00, 0x80}, "analog poll reply") ||
            !expect(pad.smallMotor() == 0x01u && pad.largeMotor() == 0x80u, "vibration map applied"))
            return false;

        (void)exchange(pad, {0x01, 0x43, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00}, input);
        (void)exchange(pad, {0x01, 0x4F, 0x00, 0xFF, 0xFF, 0x03, 0x00, 0x00, 0x00}, input);
        (void)exchange(pad, {0x01, 0x43, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, input);
        std::vector<uint8_t> full(21, 0x00);
        full[0] = 0x01;
        full[1] = 0x42;
        const auto pressure = exchange(pad, full, input);
        return expect(pad.modeId() == 0x79u, "pressure mask selects DualShock 2 mode") &&
               expect(pressure[1] == 0x79u && pressure[2] == 0x5Au, "DualShock 2 poll header") &&
               expect(pressure[9 + static_cast<size_t>(PadPressure::Triangle)] == 0xC0u, "triangle pressure byte");
    }

    uint32_t send3(uint32_t port, uint32_t length)
    {
        return port | (length << 8u) | (length << 18u);
    }

    bool finish(IopMemory &memory)
    {
        const auto event = memory.takeDmaStart();
        if (!event || event->irq != 17)
            return false;
        memory.completeSio2(event->generation);
        return true;
    }

    bool testSio2PioTransfer()
    {
        PadHost host;
        host.pad.buttons = PadButton::Circle;
        IopMemory memory;
        IopSio2 sio2(host, memory);
        memory.attachSio2(&sio2);

        memory.write32(0xBF808268u, 0x3BCu);
        memory.write32(0xBF808200u, send3(0u, 5u));
        memory.write32(0xBF808204u, 0u);
        for (const uint8_t byte : std::array<uint8_t, 5>{0x01, 0x42, 0x00, 0x00, 0x00})
            memory.write8(0xBF808260u, byte);
        memory.write32(0xBF808268u, 0x3B1u);

        if (!expect(finish(memory), "transfer completion raises SIO2 interrupt") ||
            !expect(memory.read32(0xBF80826Cu) == 0x1100u, "RECV1 reports a connected pad") ||
            !expect((memory.read32(0xBF808268u) & 1u) == 0u, "start bit self-clears"))
            return false;

        std::vector<uint8_t> out;
        for (int i = 0; i < 5; ++i)
            out.push_back(memory.read8(0xBF808264u));
        if (!expect(out == std::vector<uint8_t>{0xFF, 0x41, 0x5A, 0xFF, 0xDF}, "DATAOUT carries the pad reply"))
            return false;

        memory.write32(0xBF808200u, send3(1u, 5u));
        for (const uint8_t byte : std::array<uint8_t, 5>{0x01, 0x42, 0x00, 0x00, 0x00})
            memory.write8(0xBF808260u, byte);
        memory.write32(0xBF808268u, 0x3B1u);
        finish(memory);
        return expect(memory.read32(0xBF80826Cu) == 0x1D100u, "RECV1 reports no device on an empty port") &&
               expect(memory.read8(0xBF808264u) == 0xFFu, "empty port floats high");
    }

    bool testSio2DmaTransfer()
    {
        PadHost host;
        IopMemory memory;
        IopSio2 sio2(host, memory);
        memory.attachSio2(&sio2);

        constexpr uint32_t kIn = 0x00100000u;
        constexpr uint32_t kOut = 0x00100100u;
        const std::array<uint8_t, 8> command{0x01, 0x42, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        if (!expect(memory.writeRam(kIn, command.data(), command.size()), "stage DMA input"))
            return false;

        memory.write32(0xBF808200u, send3(0u, 5u));
        memory.write32(0xBF808204u, 0u);
        if (!expect(sio2.dmaRequest(IopSio2::kDmaIn, kIn, 2u, 1u, 1u), "channel 11 request") ||
            !expect(!sio2.dmaRequest(IopSio2::kDmaOut, kOut, 2u, 1u, 1u), "channel 12 rejects memory-to-device") ||
            !expect(sio2.dmaRequest(IopSio2::kDmaOut, kOut, 2u, 1u, 0u), "channel 12 request"))
            return false;
        (void)sio2.dmaTransfer(IopSio2::kDmaIn);
        (void)sio2.dmaTransfer(IopSio2::kDmaOut);
        memory.write32(0xBF808268u, 0x3B1u);

        finish(memory);
        std::array<uint8_t, 8> out{};
        return expect(memory.readRam(kOut, out.data(), out.size()), "read DMA output") &&
               expect(out == std::array<uint8_t, 8>{0xFF, 0x41, 0x5A, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, "channel 12 receives the reply");
    }

    bool testSio2DmaBlocks()
    {
        PadHost host;
        IopMemory memory;
        IopSio2 sio2(host, memory);
        memory.attachSio2(&sio2);

        constexpr uint32_t kIn = 0x00100000u;
        constexpr uint32_t kOut = 0x00100100u;
        const std::array<uint8_t, 16> commands{0x01, 0x42, 0x00, 0x00, 0x00, 0xEE, 0xEE, 0xEE,
                                               0x01, 0x42, 0x00, 0x00, 0x00, 0xEE, 0xEE, 0xEE};
        if (!expect(memory.writeRam(kIn, commands.data(), commands.size()), "stage block DMA input"))
            return false;

        memory.write32(0xBF808200u, send3(0u, 5u));
        memory.write32(0xBF808204u, send3(0u, 5u));
        memory.write32(0xBF808208u, 0u);
        if (!expect(sio2.dmaRequest(IopSio2::kDmaIn, kIn, 2u, 2u, 1u), "channel 11 block request") ||
            !expect(sio2.dmaRequest(IopSio2::kDmaOut, kOut, 2u, 2u, 0u), "channel 12 block request"))
            return false;
        (void)sio2.dmaTransfer(IopSio2::kDmaIn);
        (void)sio2.dmaTransfer(IopSio2::kDmaOut);
        memory.write32(0xBF808268u, 0x3B1u);

        finish(memory);
        std::array<uint8_t, 16> out{};
        const std::array<uint8_t, 16> expected{0xFF, 0x41, 0x5A, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                               0xFF, 0x41, 0x5A, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        return expect(memory.readRam(kOut, out.data(), out.size()), "read block DMA output") &&
               expect(out == expected, "each SEND3 command uses its own DMA block, padding is skipped");
    }


    using Bytes = std::vector<uint8_t>;

    // PS2SDK command table and PCSX2 reply profile, derived vectors, not captures.
    struct RamCardStore final : CardStore
    {
        bool failWrites = false;
        Error programPage(nand::PageIndex page, std::span<const uint8_t, nand::pageSize> after) noexcept override
        {
            if (failWrites)
                return Error::Fault;
            std::ranges::copy(after, bytes.data() + page.offset());
            return Error::None;
        }
        Error eraseBlock(nand::BlockIndex block) noexcept override
        {
            std::fill_n(bytes.data() + block.offset(), nand::blockSize, 0xFF);
            return Error::None;
        }
        Error readPage(nand::PageIndex page, std::span<uint8_t, nand::pageSize> out) noexcept override
        {
            std::copy_n(bytes.data() + page.offset(), out.size(), out.data());
            return Error::None;
        }
        Bytes bytes = Bytes(0x840000,0xFF);
    };

    struct CardBus
    {
        PadHost host;
        IopMemory memory;
        IopSio2 sio{host, memory};
        RamCardStore media;

        CardBus()
        {
            memory.attachSio2(&sio);
            sio.mount(0, &media);
        }

        Bytes pio(Bytes input, uint32_t port = 2, uint32_t clocks = 0)
        {
            if (clocks == 0)
                clocks = static_cast<uint32_t>(input.size());
            if (clocks > 511 || input.size() > 511)
                return {};
            input.resize(clocks);
            memory.write32(0xBF808268, 0x3BC);
            memory.write32(0xBF808200, send3(port, clocks) | 0x40);
            memory.write32(0xBF808204, 0);
            for (auto b : input)
                memory.write8(0xBF808260, b);
            memory.write32(0xBF808268, 0x3B1);
            finish(memory);
            Bytes output(clocks);
            for (auto &b : output)
                b = memory.read8(0xBF808264);
            return output;
        }
    };

    bool testProbe()
    {
        CardBus bus;
        const Bytes probe{0x81,0x11,0,0};
        return expect(bus.pio(probe) == Bytes{0,0,0x2B,0x55}, "inserted card probe") &&
               expect(bus.memory.read32(0x1F80826C) == 0x1100, "present status") &&
               expect(bus.pio(probe,3) == Bytes(4,0xFF), "other card slot absent") &&
               expect(bus.memory.read32(0x1F80826C) == 0x1D100, "absent status") &&
               expect(bus.pio(probe,0) == Bytes(4,0xFF) && !bus.host.polls, "card never polls a pad");
    }

    bool testCardSession()
    {
        CardBus bus;
        if (!expect(bus.pio({0x81,0x27,0x5A,0,0}) == Bytes{0,0,0,0x2B,0x5A}, "new terminator") ||
            !expect(bus.pio({0x81,0x28,0,0,0}) == Bytes{0,0,0x2B,0x5A,0x5A}, "terminator survives FIFO reset") ||
            !expect(bus.pio({0x81,0xBF,0,0,0}) == Bytes{0,0,0,0x2B,0x5A}, "detect"))
            return false;
        bus.sio.mount(0,nullptr);
        bus.sio.mount(0,&bus.media);
        return expect(bus.pio({0x81,0x28,0,0,0}) == Bytes{0,0,0x2B,0x55,0x55}, "eject ends session");
    }

    bool testSpecs()
    {
        CardBus bus;
        Bytes tx(13);
        tx[0] = 0x81;
        tx[1] = 0x26;
        return expect(bus.pio(tx) == Bytes{0,0,0x2B,0,2,0x10,0,0,0x40,0,0,0x52,0x55}, "8 MiB geometry and XOR");
    }

    bool testPageRead()
    {
        CardBus bus;
        bus.media.bytes[0] = 0x56;
        bus.media.bytes.back() = 0x15;
        if (!expect(bus.pio({0x81,0x23,0,0,0,0,0,0,0})[7] == 0x2B &&
                    bus.pio({0x81,0x43,1,0,0,0,0}) == Bytes{0,0,0,0x2B,0x56,0x56,0x55}, "first page read"))
            return false;
        bus.pio({0x81,0x23,0xFF,0x3F,0,0,0xC0,0,0});
        for (int i=0; i<4; ++i)
            if (!expect(bus.pio({0x81,0x43,128},2,134)[132] == 0, "read data chunk"))
                return false;
        const auto spare = bus.pio({0x81,0x43,16},2,22);
        return expect(spare[19] == 0x15 && spare[20] == 0xEA, "last byte and spare XOR") &&
               expect(bus.pio({0x81,0x81,0,0})[2] == 0x2B, "read end") &&
               expect(bus.pio({0x81,0x23,0,0x40,0,0,0x40,0,0}) == Bytes(9,0xFF), "past end") &&
               expect(bus.pio({0x81,0x23,0x34,0x12,0,0,0x27,0,0}) == Bytes(9,0xFF), "bad page XOR") &&
               expect(bus.pio({0x81,0x43,1},2,7) == Bytes(7,0xFF), "bad select disarms");
    }

    bool testBlockErase()
    {
        CardBus bus;
        std::fill_n(bus.media.bytes.begin(), 3*8448, 0);
        const Bytes erase{0x81,0x82,0,0};
        bus.pio({0x81,0x21,17,0,0,0,17,0,0});
        if (!expect(bus.pio(erase) == Bytes(4,0xFF) && !bus.media.bytes[8448], "unaligned erase refused"))
            return false;
        bus.pio({0x81,0x21,16,0,0,0,16,0,0});
        return expect(bus.pio(erase) == Bytes{0,0,0x2B,0x55}, "erase executes") &&
               expect(bus.pio({0x81,0x12,0,0})[2] == 0x2B, "status") &&
               expect(bus.media.bytes[8447] == 0 && bus.media.bytes[16896] == 0 &&
                      std::all_of(bus.media.bytes.begin()+8448, bus.media.bytes.begin()+16896,
                                  [](auto byte){return byte==0xFF;}), "exact raw erase extent") &&
               expect(bus.pio(erase) == Bytes(4,0xFF), "one erase per select");
    }

    bool testProgram()
    {
        CardBus bus;
        const Bytes select{0x81,0x22,0,0,0,0,0,0,0};
        const Bytes write{0x81,0x42,2,0xFA,0x5A,0xA0,0,0};
        const Bytes end{0x81,0x81,0,0};
        bus.media.bytes[0] = 0x0F;
        bus.pio(select);
        if (!expect(bus.pio(write) == Bytes{0,0,0,0x2B,0,0,0xA0,0x55} && bus.media.bytes[1] == 0xFF,
                    "staged write with EDC"))
            return false;
        auto bad = write;
        bad[5] = 0;
        bus.pio(bad);
        if (!expect(bus.pio(end) == Bytes(4,0xFF) && bus.media.bytes[1] == 0xFF, "bad EDC poisons prefix"))
            return false;
        bus.pio(select);
        bus.pio(write);
        bus.sio.mount(0,nullptr);
        bus.sio.mount(0,&bus.media);
        if (!expect(bus.pio(end) == Bytes(4,0xFF) && bus.media.bytes[1] == 0xFF, "eject loses staged bytes"))
            return false;
        bus.pio(select);
        bus.pio(write);
        bus.pio(write);
        return expect(bus.pio(end)[2] == 0x2B && bus.media.bytes[0] == 0x0A && bus.media.bytes[1] == 0x5A &&
                      bus.media.bytes[2] == 0xFA && bus.media.bytes[3] == 0x5A && bus.media.bytes[4] == 0xFF,
                      "end programs only staged bits, preserving untouched bytes");
    }

    bool testRawEcc()
    {
        CardBus bus;
        nand::Page page{};
        page[0] = 1;
        const Bytes spare{0x70,0,0x7F,0x77,0x7F,0x7F,0x77,0x7F,0x7F,0x77,0x7F,0x7F,1,2,3,4};
        std::ranges::copy(spare, page.begin()+512);
        if (!expect(validCardEcc(page), "known Ridge ECC"))
            return false;
        page[512] ^= 1;
        std::ranges::copy(page, bus.media.bytes.begin());
        bus.pio({0x81,0x23,0,0,0,0,0,0,0});
        for (int i=0; i<4; ++i)
            bus.pio({0x81,0x43,128},2,134);
        const auto rx = bus.pio({0x81,0x43,16},2,22);
        return expect(!validCardEcc(page) && rx[4] == 0x71 && rx[19] == 4, "bad ECC stays visible on wire");
    }

    bool testHandshake()
    {
        CardBus bus;
        bus.sio.mount(0, &bus.media, nullptr);
        const Bytes ack{0,0,0,0x2B,0x55};
        const Bytes start{0x81,0xF0,0,0,0};
        if (!expect(bus.pio({0x81,0xF3,0,0,0}) == ack && bus.pio({0x81,0xF7,1,0,0}) == ack &&
                    bus.pio(start) == ack, "reset, select and begin handshake"))
            return false;
        return expect(bus.pio({0x81,0xF0,1},2,14) == Bytes(14,0xFF), "no fabricated card material") &&
               expect(bus.pio({0x81,0xF0,3,0,0}) == Bytes(5,0xFF), "cannot continue failed session") &&
               expect(bus.pio({0x81,0xF3,0,0}) == Bytes(4,0xFF), "short reset refused");
    }

    bool testHandshakeFrames()
    {
        struct Fixture final : CardAuthenticator
        {
            void reset() noexcept override {}
            bool transfer(uint8_t selection, uint8_t, std::span<const uint8_t> data,
                          std::span<uint8_t> output) noexcept override
            {
                if (!output.empty())
                    output[7] = 0x73;
                return selection == 3 && (data.empty() || data.front() == 0x19);
            }
        } fixture;
        CardBus bus;
        bus.sio.mount(0,&bus.media,&fixture);
        bus.pio({0x81,0xF7,3,0,0});
        for (uint8_t i = 0; i <= 20; ++i)
        {
            const Bytes tx{0x81,0xF0,i};
            if (i==1 || i==2 || i==4 || i==15 || i==17 || i==19)
            {
                if (!expect(bus.pio(tx,2,14) == Bytes{0,0,0,0x2B,0,0,0,0,0,0,0,0x73,0x73,0x55}, "read frame"))
                    return false;
            }
            else if (i==6 || i==7 || i==11)
            {
                if (!expect(bus.pio({0x81,0xF0,i,0x19,0,0,0,0,0,0,0,0x19},2,14)[12] == 0x2B, "write frame"))
                    return false;
            }
            else if (!expect(bus.pio(tx,2,5)[3] == 0x2B, "control frame"))
                return false;
        }
        return true;
    }

    // Relay SECRMAN's sequence through the two buses using only wire data.
    struct AuthBus : CardBus
    {
        Bytes drive(uint8_t op, const Bytes &args = {})
        {
            for (auto b : args)
                memory.write8(0xBF402017, b);
            memory.write8(0xBF402016, op);
            Bytes reply;
            while (memory.read8(0xBF402017) == 0 && reply.size() < 17)
                reply.push_back(memory.read8(0xBF402018));
            return reply;
        }

        bool challenge(Bytes &out, const Bytes &material = Bytes(16, 1), const Bytes &nonce = Bytes(8, 2))
        {
            if (!expect(drive(0x80, {0}) == Bytes{0} && drive(0x81, {0}) == Bytes{0} &&
                        drive(0x82, material) == Bytes{0} && drive(0x83, nonce) == Bytes{0} &&
                        drive(0x8F) == Bytes{0}, "drive accepts IV, seed and card nonce"))
                return false;
            for (uint8_t op : {0x84, 0x85})
            {
                const auto half = drive(op);
                if (!expect(half.size() == 13 && !half.front(), "status plus twelve challenge bytes"))
                    return false;
                out.insert(out.end(), half.begin() + 1, half.end());
            }
            return true;
        }

        bool control(uint8_t phase, uint8_t op = 0xF0)
        {
            return pio({0x81, op, phase}, 2, 5) == Bytes{0,0,0,0x2B,0x55};
        }

        bool read(uint8_t phase, Bytes &bytes, uint8_t op = 0xF0)
        {
            auto rx = pio({0x81, op, phase}, 2, 14);
            uint8_t check = 0;
            for (int i = 11; i >= 4; --i)
            {
                bytes.push_back(rx[i]);
                check ^= rx[i];
            }
            return rx[3] == 0x2B && rx[12] == check && rx[13] == 0x55;
        }

        bool write(uint8_t phase, const Bytes &bytes, unsigned offset, uint8_t op = 0xF0)
        {
            Bytes tx{0x81, op, phase};
            uint8_t check = 0;
            for (int i = 7; i >= 0; --i)
            {
                tx.push_back(bytes[offset + i]);
                check ^= tx.back();
            }
            tx.push_back(check);
            const auto rx = pio(tx, 2, 14);
            return rx[12] == 0x2B && rx[13] == 0x55;
        }

        bool exchange(bool corrupt)
        {
            Bytes material, nonce, data, response, tail;
            if (!expect(control(0, 0xF3) && control(1, 0xF7) && control(0) && read(1, material) &&
                        read(2, material) && control(3) && read(4, nonce) && control(5), "card identity and nonce") ||
                !challenge(data, material, nonce))
                return false;
            if (corrupt)
                data[12] ^= 1; // Recompute the wire checksum over a wrong challenge.
            if (!expect(write(6, data, 16) && write(7, data, 8) && control(8) && control(9) && control(10),
                        "two challenge blocks and control phases"))
                return false;
            if (corrupt)
                return expect(!write(11, data, 0) && !control(12), "card rejects incorrect challenge");
            return expect(write(11, data, 0) && control(12) && control(13) && control(14) && read(15, response) &&
                          control(16) && read(17, response) && drive(0x86, response) == Bytes{0} && control(18) &&
                          read(19, tail) && drive(0x87, tail) == Bytes{0} && drive(0x8F) == Bytes{0} &&
                          control(20) && drive(0x88) == Bytes{0}, "guest relay completes both halves");
        }
    };

    bool testChallenge()
    {
        AuthBus bus;
        Bytes first, second;
        for (uint8_t op : {0x89, 0x8A, 0x8B, 0x8D, 0x8E})
            if (!expect(bus.drive(op) == Bytes{0x80}, "reserved or unarmed command must not succeed"))
                return false;
        if (!expect(bus.drive(0x81, {0}) == Bytes{0} && bus.drive(0x8C) == Bytes{0} &&
                    bus.drive(0x82, Bytes(16)) == Bytes{0x80}, "cancel discards the selection"))
            return false;
        if (!expect(bus.drive(0x81, {0}) == Bytes{0}, "select before reset"))
            return false;
        bus.memory.reset();
        if (!expect(bus.drive(0x82, Bytes(16)) == Bytes{0x80}, "IOP reset discards the selection"))
            return false;
        return bus.challenge(first) && bus.challenge(second) && expect(first != second, "fresh drive nonce") &&
               expect(bus.drive(0x86, Bytes(16)) == Bytes{0} && bus.drive(0x87, Bytes(8)) == Bytes{0} &&
                      bus.drive(0x8F) == Bytes{0x80} && bus.drive(0x88) == Bytes{0x80},
                      "bad response must not finish authentication");
    }

    bool testCardBlockFrames()
    {
        AuthBus bus;
        const Bytes word{0x28,0x17,0x31,0x64,0x45,0x7F,0xC8,0xFF};
        if (!expect(!bus.control(0x40, 0xF1), "no session before authentication") || !bus.exchange(false))
            return false;
        if (!expect(bus.pio({0x81,0xF2,0x50}, 3, 5) == Bytes(5, 0xFF), "session isolated from absent slot"))
            return false;
        for (uint8_t op : {0xF1, 0xF2})
        {
            const uint8_t start = op == 0xF1 ? 0x40 : 0x50;
            Bytes block;
            if (!expect(bus.control(start, op) && bus.write(start + 1, word, 0, op) &&
                        bus.control(start + 2, op) && bus.read(start + 3, block, op) && block == word,
                        "Reliquary block transport, ACK and XOR"))
                return false;
        }
        if (!expect(bus.control(0x40, 0xF1) &&
                    bus.pio({0x81,0xF1,0x41,0x12}, 2, 14) == Bytes(14,0xFF) && !bus.control(0x42, 0xF1),
                    "bad block XOR aborts the session") || !bus.exchange(false))
            return false;
        return expect(bus.control(0x40, 0xF1) && !bus.write(0x51, word, 0, 0xF2) &&
                      !bus.control(0x42, 0xF1), "cannot splice or resume mismatched block frames") &&
               bus.exchange(false) && expect(bus.control(0, 0xF3) && !bus.control(0x50, 0xF2),
                                             "reset discards session");
    }

    bool testCardSlices()
    {
        CardBus bus;
        auto &m = bus.memory;
        auto &sio = bus.sio;
        bus.media.bytes[0] = 0x31;
        constexpr uint32_t in=0x4000, out=0x5000;
        constexpr uint32_t list[]{0x00240972,0x02188672,0x02188672,0x02188672,0x02188672,0x00581672,0x00100472};
        m.write8(out-1,0x87);
        m.write8(out+1008,0x65);
        for (unsigned i=0; i<7; ++i)
        {
            m.write32(0x1F808200+4*i,list[i]);
            m.write8(in+144*i,0x81);
            m.write8(in+144*i+1,i==0 ? 0x23 : i==6 ? 0x81 : 0x43);
            m.write8(in+144*i+2,i==0 ? 0 : i==5 ? 16 : 128);
        }
        const auto transfer = [&](unsigned words) {
            sio.dmaRequest(11,in,36,7,1);
            sio.dmaRequest(12,out,words,7,0);
            sio.dmaTransfer(11);
            sio.dmaTransfer(12);
            m.write32(0xBF808268,1);
            finish(m);
        };
        transfer(36);
        if (!expect(sio.stats().completedPageOperations == 1 &&
                    m.read8(out+148)==0x31 && m.read8(out+276)==0xCE && m.read8(out+867)==0x55 &&
                    m.read8(out-1)==0x87 && m.read8(out+1008)==0x65, "seven 144-byte card slices and guards"))
            return false;
        m.write8(out,0x8B);
        transfer(1);
        return expect(sio.stats().completedPageOperations == 1 && m.read8(out)==0x8B &&
                      m.read32(0x1F80826C)==0x1D100, "short DMA rejected before delivery");
    }

    bool testDirectDma()
    {
        CardBus bus;
        auto &m=bus.memory;
        auto &sio=bus.sio;
        m.write32(0xBF801578,1);
        m.write32(0xBF801570,0xBB0000);
        m.write32(0xBF808200,0x00100472);
        m.write32(0x4000,0x1181);
        m.write32(0xBF801540,0x4000);
        m.write32(0xBF801550,0x5000);
        m.write32(0xBF801544,0x10024);
        m.write32(0xBF801554,0x10024);
        m.write32(0xBF801548,0x01000201);
        m.write32(0xBF801558,0x41000200);
        m.write32(0xBF808268,1);
        finish(m);
        return expect(m.read32(0x5000)==0x552B0000 && m.read32(0xBF801550)==0x5090 &&
                      m.read32(0xBF801554)==36 && !(m.read32(0xBF801548)&0x1000000), "direct slice retirement") &&
               expect(sio.dmaRequest(11,0x4000,1,1,1) && !sio.dmaRequest(11,0x4001,1,1,1) &&
                      !sio.dmaTransfer(11), "failed arm clears old request") &&
               expect(!sio.dmaRequest(12,0x20000000,1,1,0), "invalid alias");
    }

    // The driver chooses the clock of the bus. The numbers are what the game's own drivers write for a PS1 pad, a DualShock 2 and a card.
    bool testClock()
    {
        PadHost host;
        IopMemory memory;
        memory.reset();
        IopSio2 sio2(host, memory);
        memory.attachSio2(&sio2);
        const auto duration = [&](uint32_t control, uint32_t descriptor)
        {
            memory.write32(0xBF808240u, control);
            memory.write32(0xBF808200u, descriptor);
            memory.write32(0xBF808204u, 0u);
            for (int i = 0; i < 100; ++i)
                memory.write8(0xBF808260u, 0u);
            memory.write32(0xBF808268u, 1u);
            const auto start = memory.takeDmaStart();
            if (start)
                memory.completeSio2(start->generation);
            return start ? static_cast<double>(start->delayCycles) / 36.864 : 0.0; // microseconds
        };
        constexpr uint32_t bytes = 100u << 8 | 100u << 18;
        // 100 bytes: 32, 16 and a third of a microsecond for each, and 5 for the acknowledge; 27 for the whole transfer.
        const auto near = [](double value, double expected) { return value > expected - 1.0 && value < expected + 1.0; };
        return expect(near(duration(0xFFC00505u, bytes), 3727.1), "a PS1 pad's bytes take 32 us each") &&
               expect(near(duration(0xFF600A0Au, bytes), 2127.1), "a DualShock 2's bytes take 16 us each") &&
               expect(near(duration(0xFF020405u, bytes), 560.5), "a memory card's bytes take a third of a microsecond each") &&
               expect(near(duration(0xC0020405u, bytes | 1u << 30), 3727.1), "bit 30 of a descriptor chooses the second divisor") &&
               expect(near(duration(0u, bytes), 3727.1), "without a setting the bus has the PS1's speed");
    }

    bool testOrderedCompletion()
    {
        CardBus bus;
        auto &m = bus.memory;
        m.write32(0xBF8010F4,1u<<23);
        m.write32(0xBF801574,3u<<20);
        m.write32(0xBF808200,0x00100472);
        m.write32(0x4000,0x1181);
        bus.sio.dmaRequest(11,0x4000,1,1,1);
        bus.sio.dmaRequest(12,0x5000,1,1,0);
        bus.sio.dmaTransfer(11);
        bus.sio.dmaTransfer(12);
        m.write32(0xBF808268,1);
        const auto event=m.takeDmaStart();
        if (!expect(event && !m.read32(0x5000) && !m.read32(0xBF808280) &&
                    (m.read32(0xBF801548)&0x1000000), "DMA pending until scheduled completion"))
            return false;
        m.write32(0xBF808268,1);
        if (!expect(!m.takeDmaStart(), "busy start cannot replace event"))
            return false;
        m.completeSio2(event->generation);
        if (!expect(m.read32(0x5000)==0x552B0000 && (m.interruptStatus() & 0x20008)==0x20008 &&
                    (m.read32(0xBF801574)&0x30000000)==0x30000000, "latch IRQ3 and IRQ17 while masked"))
            return false;
        m.write32(0xBF801574,0x10300000);
        m.write32(0xBF808280,1);
        m.write32(0xBF808268,1);
        const auto canceled=m.takeDmaStart();
        m.write32(0xBF808268,0xC);
        if (!canceled)
            return false;
        m.completeSio2(canceled->generation);
        return expect(!m.read32(0xBF808280) && m.read32(0xBF801574)==0x20300000, "W1C and reset suppress stale event");
    }

    bool testProgramFault()
    {
        CardBus bus;
        RamCardStore other;
        bus.sio.mount(1,&other);
        bus.media.failWrites = true;
        bus.pio({0x81,0x22,0,0,0,0,0,0,0});
        bus.pio({0x81,0x42,1,0x07,0x07,0,0});
        if (!expect(bus.pio({0x81,0x81,0,0}) == Bytes(4,0xFF) && bus.media.bytes[0] == 255, "fault rejects end") ||
            !expect(bus.pio({0x81,0x12,0,0}) == Bytes(4,0xFF), "status cannot acknowledge a failed write") ||
            !expect(bus.pio({0x81,0x11,0,0},3)[2] == 0x2B, "fault isolates sibling"))
            return false;
        bus.sio.mount(0, nullptr);
        bus.sio.mount(0, &other);
        return expect(bus.pio({0x81,0x11,0,0})[2] == 0x2B, "different media is healthy");
    }

    bool testProgramFrameBounds()
    {
        RamCardStore store;
        Ps2Card device;
        device.mount(&store);
        std::array<uint8_t, 136> reply;
        const auto exchange = [&](std::span<const uint8_t> tx, bool accepted) {
            reply.fill(0xCC);
            const auto status = device.exchange(tx, std::span(reply).subspan(1, tx.size())).status;
            return reply.front() == 0xCC && reply[1 + tx.size()] == 0xCC &&
                   (status == Ps2Card::Status::Answered) == accepted;
        };
        const Bytes select{0x81,0x22,0x20,0,0,0,0x20,0,0};
        const Bytes end{0x81,0x81,0,0};
        Bytes packet(134);
        packet[0] = 0x81;
        packet[1] = 0x42;
        packet[2] = 128;
        packet[3] = packet[131] = 1;
        for (size_t n = 0; n < packet.size(); ++n)
            if (!expect(exchange(select,true) && exchange(std::span(packet).first(n),false) && exchange(end,false),
                        "truncated program disarms without crossing reply bounds"))
                return false;
        if (!expect(exchange(select,true) && exchange(packet,true), "first chunk"))
            return false;
        packet[3] = packet[131] = 0;
        for (unsigned i=0; i<3; ++i)
            if (!expect(exchange(packet,true), "data chunk"))
                return false;
        Bytes spare{0x81,0x42,16,0x70,0,0x7F,0x77,0x7F,0x7F,0x77,0x7F,0x7F,0x77,0x7F,0x7F,1,2,3,4,0,0,0};
        for (size_t i=3; i<19; ++i)
            spare[19] ^= spare[i];
        if (!expect(exchange(spare,true) && exchange(end,true), "commit complete page with spare"))
            return false;
        constexpr size_t base = 32 * 528;
        return expect(store.bytes[base-1] == 255 && store.bytes[base+528] == 255 && store.bytes[base] == 1 &&
                      store.bytes[base+511] == 0 && std::equal(spare.begin()+3, spare.begin()+19,
                      store.bytes.begin()+base+512), "page and neighbor bytes");
    }

    bool testNoCardsAndBounds()
    {
        PadHost host;
        IopMemory memory;
        IopSio2 sio2(host, memory);
        memory.attachSio2(&sio2);
        bool ok = true;
        // Both controller ports and both card selectors must refuse card traffic.
        // This test uses RAM only, even for write/erase/format-shaped commands.
        for (uint32_t port = 0; port < 4; ++port)
            for (uint8_t opcode : {0x11u,0x21u,0x22u,0x26u,0x42u,0x43u,0x82u})
            {
                sio2.reset();
                memory.write32(0xBF808200u, send3(port, 9u));
                for (uint8_t b : std::array<uint8_t,9>{0x81u,opcode,0,0,0,0,0,0,0})
                    memory.write8(0xBF808260u,b);
                memory.write32(0xBF808268u,1u);
                finish(memory);
                ok &= expect(memory.read32(0xBF80826Cu)==0x1D100u,"card address must remain absent");
                for (int i=0;i<9;++i)
                    ok &= expect(memory.read8(0xBF808264u)==0xFFu,"no card reply/data");
                ok &= expect(memory.read32(0xBF808280u)==1u,"completion status latched");
                memory.write32(0xBF808280u,1u);
                ok &= expect(memory.read32(0xBF808280u)==0u,"interrupt W1C");
                ok &= expect(!memory.takeDmaStart(),"no duplicated completion");
            }
        ok &= expect(!sio2.dmaRequest(10,0,1,1,1),"unrelated DMA not accepted");
        ok &= expect(!sio2.dmaRequest(11,0,0,1,1),"zero DMA rejected");
        ok &= expect(!sio2.dmaRequest(11,0,0xFFFFFFFFu,0xFFFFFFFFu,1),"overflow DMA rejected");
        ok &= expect(!sio2.dmaRequest(12,IopMemory::RamSize-4,2,1,0),"out of RAM DMA rejected");
        ok &= expect(sio2.dmaRequest(12,0xA0000000u+IopMemory::RamSize-4,1,1,0),"boundary alias DMA accepted");
        // Disconnect resets the configured controller instead of retaining a ghost.
        host.pad.connected=false;
        memory.write32(0xBF808200u,send3(0,5));
        memory.write32(0xBF808204u,0);
        for(uint8_t b:std::array<uint8_t,5>{1,0x42,0,0,0}) memory.write8(0xBF808260u,b);
        memory.write32(0xBF808268u,1);
        finish(memory);
        ok &= expect(memory.read32(0xBF80826Cu)==0x1D100u,"disconnected pad absent");
        // Exercise every opcode and truncation while guarding response boundaries.
        PadInputState input;input.connected=true;
        for(size_t n=0;n<=32;++n) for(unsigned opcode=0;opcode<256;++opcode)
        {
            VirtualDualShock2 pad;
            (void)exchange(pad,{1,0x43,0,1,0},input);
            std::vector<uint8_t> command(n,0),guard(n+2,0xA5);
            if(n) command[0]=1;
            if(n>1) command[1]=static_cast<uint8_t>(opcode);
            const size_t ack=pad.transfer(command,std::span<uint8_t>(guard.data()+1,n),input);
            ok &= expect(ack<=n && guard.front()==0xA5 && guard.back()==0xA5,"truncated command guard");
        }
        return ok;
    }
}

int main()
{
#ifdef _WIN32
    AuthBus auth;
    if (!testChallenge() || !auth.exchange(true) || !auth.exchange(false) || !testCardBlockFrames())
        return 1;
#endif
    if (!testDigitalPoll() || !testAnalogConfiguration() || !testSio2PioTransfer() || !testSio2DmaTransfer() || !testSio2DmaBlocks() || !testProbe() || !testCardSession() || !testSpecs() || !testPageRead() || !testBlockErase() || !testProgram() || !testRawEcc() || !testHandshake() || !testHandshakeFrames() || !testCardSlices() || !testDirectDma() || !testClock() || !testOrderedCompletion() || !testProgramFault() || !testProgramFrameBounds() || !testNoCardsAndBounds())
        return 1;
    std::cout << "ps2xIOP SIO2 tests passed\n";
    return 0;
}
