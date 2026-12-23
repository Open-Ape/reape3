#pragma once

#include "iop_compat_test_support.h"
#include "emulator/core/iop_cpu.h"
#include "emulator/core/iop_kernel.h"
#include "emulator/core/iop_memory.h"
#include "emulator/devices/iop_sio2.h"
#include "emulator/imports/iop_cdvd.h"
#include <functional>
#include <memory>

namespace iop_test
{
    // Record only command classes. Payloads stay in device and guest memory.
    constexpr unsigned resetCard = 0xF3, selectCard = 0xF7;
    constexpr unsigned sequence[] = {
        resetCard, 0x80, selectCard, 0, 0x81, 1, 2, 0x82, 3, 4, 0x83, 5, 0x8F,
        0x84, 0x85, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 0x86, 18, 19,
        0x87, 0x8F, 20, 0x88};

    struct UntouchedCard final : CardStore
    {
        bool touched = false;
        Error programPage(nand::PageIndex, std::span<const uint8_t, nand::pageSize>) noexcept override
        {
            touched = true;
            return Error::Fault;
        }
        Error eraseBlock(nand::BlockIndex) noexcept override
        {
            touched = true;
            return Error::Fault;
        }
        Error readPage(nand::PageIndex, std::span<uint8_t, nand::pageSize>) noexcept override
        {
            touched = true;
            return Error::Fault;
        }
    };

    struct ResidentBus
    {
        static constexpr uint32_t handler = 0x6000;
        detail::IopMemory &ram;
        detail::IopKernel kernel;
        detail::IopCdvd cdvd;
        std::unique_ptr<detail::IopSio2> sio;
        UntouchedCard cards[2];
        std::vector<unsigned> traffic;
        uint32_t port = 2;
        uint32_t expectedHandler = handler;
        std::function<void()> queued;
        std::function<void()> returned;
        std::function<bool(detail::IopCpuState &)> driveFault;
        std::function<void(uint32_t, uint32_t, uint32_t)> cardFault;
        bool dropCompletion = false;

        ResidentBus(Host &host, detail::IopMemory &memory)
            : ram(memory), kernel(ram), cdvd(host, ram, kernel), sio(std::make_unique<detail::IopSio2>(host, ram))
        {
            ram.attachSio2(sio.get());
            for (unsigned i = 0; i < 2; ++i)
                sio->mount(i, &cards[i]);
        }

        void drive(detail::IopCpuState &cpu)
        {
            const auto op = cpu.gpr[4], count = cpu.gpr[6];
            if (op == 0x80 || op == 0x81)
                require(count == 1 && ram.read8(cpu.gpr[5]) == (port - 2) * 8, "wrong explicit ID");
            else if (op == 0x82 || op == 0x86)
                require(count == 16, "wrong double word size");
            else if (op == 0x83 || op == 0x87)
                require(count == 8, "wrong single word size");
            else
                require(count == 0, "unexpected drive parameters");
            traffic.push_back(op);
            if (driveFault && driveFault(cpu))
                return;
            require(cdvd.dispatchImport(29, cpu), "unhandled drive command");
        }

        void transfer(detail::IopCpuState &cpu)
        {
            const auto &r = cpu.gpr;
            require(cpu.pc == expectedHandler && r[4] == port && !r[5] && r[28] == 0x99000,
                    "wrong callback, port, subslot or gp");
            const auto d = r[6], tx = ram.read32(d + 116), rx = ram.read32(d + 120);
            const auto clocks = ram.read32(d + 108);
            require((r[29] % 8) == 0 && d % 4 == 0 && d >= r[29] + 16 &&
                    tx != rx && ram.read8(tx) == 0x81, "bad descriptor or stack");
            const unsigned cmd = ram.read8(tx + 1), phase = ram.read8(tx + 2);
            const unsigned code = cmd == 0xF0 ? phase : cmd;
            const bool data = code == 1 || code == 2 || code == 4 || code == 6 || code == 7 ||
                              code == 11 || code == 15 || code == 17 || code == 19;
            require((cmd == 0xF0 && phase <= 20) || (cmd == resetCard && !phase) ||
                    (cmd == selectCard && phase == 1), "unexpected frame or selection");
            require(clocks == (data ? 14u : 5u) && ram.read32(d + 112) == clocks, "wrong clocks");
            std::array<uint32_t, 64> descriptor{};
            descriptor[1 + port] = 0xFF060505;
            descriptor[5 + port] = 0x0003FFFF;
            descriptor[10] = (data ? 0x00380E40 : 0x00140540) | port;
            descriptor[27] = descriptor[28] = clocks;
            descriptor[29] = tx;
            descriptor[30] = rx;
            for (unsigned i = 0; i < descriptor.size(); ++i)
                require(ram.read32(d + 4 * i) == descriptor[i], "bad control word or stale descriptor");
            traffic.push_back(code);
            // Exercise the actual SIO2 PIO device and complete its scheduled event.
            // As the driver does it, the port's settings go first: a card's authentication runs at 48 MHz / 6.
            ram.write32(0xBF808268, 0x3BC);
            ram.write32(0xBF808240 + 8 * port, descriptor[1 + port]);
            ram.write32(0xBF808244 + 8 * port, descriptor[5 + port]);
            ram.write32(0xBF808200, descriptor[10]);
            ram.write32(0xBF808204, 0);
            for (unsigned i = 0; i < clocks; ++i)
            {
                require(!ram.read8(rx + i), "stale reply storage");
                ram.write8(0xBF808260, ram.read8(tx + i));
            }
            ram.write32(0xBF808268, 0x3B1);
            const auto event = ram.takeDmaStart();
            require(event && event->irq == 17 && event->delayCycles == (data ? 4096 : 2105), "SIO2 event");
            if (queued)
                queued();
            ram.completeSio2(event->generation);
            ram.write32(d, ram.read32(0xBF80826C));
            ram.write32(d + 36, ram.read32(0xBF808270));
            ram.write32(d + 104, ram.read32(0xBF808274));
            for (unsigned i = 0; i < clocks; ++i)
                ram.write8(rx + i, ram.read8(0xBF808264));
            if (cardFault)
                cardFault(d, rx, clocks);
            cpu.gpr[2] = dropCompletion ? 0 : 1;
            if (returned)
                returned();
        }
    };
}
