#include "iop_compat_test_support.h"
#include "resident_bus.h"
#include "emulator/core/iop_cpu.h"
#include "emulator/core/iop_memory.h"
#include "emulator/imports/iop_imports.h"
#include "emulator/imports/iop_loadcore.h"
#include "emulator/services/iop_module_loader.h"
#include "emulator/services/card_resident_link.h"
#include "ps2x/iop/card_resident.h"

namespace
{
    using namespace iop_test;
    using namespace ps2x::iop::detail;

    struct Guest
    {
        Host host;
        IopMemory memory;
        IopCpuCore core{memory};
        IopImportRegistry imports{memory};
        IopLoadcore loadcore{memory, imports};
        ResidentBus bus{host, memory};
        IopImageLoadResult image;
        bool failBoot = false;
        std::array<uint32_t, 3> boot{};

        explicit Guest(uint32_t cursor = 0x10000)
        {
            if (cursor > 0x10000)
            {
                memory.setModuleEnd(0x10000);
                require(memory.allocate(cursor - 0x10000, 16, 0x10000) == 0x10000,
                        "intervening allocation failed");
                cursor = 0x10000;
            }
            image = IopModuleLoader::load(cardResident(), memory, cursor);
            require(image && image.relocationsComplete && image.gp == 0, "resident image failed to load");
        }

        bool inImage(uint32_t address) const
        {
            return address >= image.base && address - image.base < image.size && address % 4 == 0;
        }

        uint32_t resolve(uint16_t ordinal) const
        {
            return imports.resolve("secrman", ordinal, 0x0103);
        }

        void dispatch(const IopImportCall &call, IopCpuState &cpu)
        {
            require(call.version == 0x0101, "wrong import version");
            if (call.library == "loadcore")
                require(loadcore.dispatchImport(call.ordinal, cpu), "unhandled LOADCORE import");
            else if (call.library == "cdvdman" && call.ordinal == 29)
                bus.drive(cpu);
            else
            {
                require(call.library == "modload" && call.ordinal == 12, "unexpected import");
                require(resolve(6) != 0, "MODLOAD before LOADCORE");
                std::copy_n(cpu.gpr.begin() + 4, 3, boot.begin());
                cpu.gpr[2] = failBoot ? 0xFFFFFFFFu : 0u;
            }
        }

        uint32_t run(uint32_t pc, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0,
                     int trap = -1, uint32_t stack = 0x1EF000)
        {
            require(inImage(pc), "missing or unrelocated guest target");
            IopCpuState cpu{};
            cpu.pc = pc;
            cpu.gpr[2] = 0x1234;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            for (unsigned reg = 16; reg <= 23; ++reg)
                cpu.gpr[reg] = reg;
            cpu.gpr[28] = pc == resolve(6) ? 0x99000 : 0x88000;
            cpu.gpr[29] = stack;
            cpu.gpr[30] = 0x1122;
            cpu.gpr[31] = 0xFFFFFFFC;
            const auto original = cpu.gpr;
            for (unsigned count = 0; count < 100000; ++count)
            {
                if (cpu.pc == original[31])
                {
                    require(trap < 0, "unsupported service returned");
                    for (unsigned reg = 16; reg <= 31; ++reg)
                        if (reg <= 23 || reg >= 28)
                            require(cpu.gpr[reg] == original[reg], "guest clobbered saved register");
                    return cpu.gpr[2];
                }
                if (cpu.pc == bus.expectedHandler)
                {
                    bus.transfer(cpu);
                    cpu.pc = cpu.gpr[31];
                }
                else if (const auto call = imports.decode(cpu.pc))
                {
                    dispatch(*call, cpu);
                    cpu.pc = cpu.gpr[31];
                }
                else
                {
                    require(core.executeInstruction(cpu), "guest halted");
                    if (cpu.exception)
                    {
                        require(trap >= 0 && (cpu.cop0[13] & 0x7C) == 9 * 4 &&
                                (memory.read32(cpu.cop0[14]) >> 16) == static_cast<unsigned>(trap),
                                "unexpected guest exception or wrong fault ordinal");
                        return 0;
                    }
                }
            }
            throw std::runtime_error("guest did not return within instruction budget");
        }

        void start()
        {
            require(run(image.entry) == 0, "startup failed");
            const auto table = imports.findTable("secrman", 0x0103);
            require(inImage(table) && memory.read16(table + 8) == 0x0103, "wrong library version");
            require(!resolve(14), "extra export");
        }
    };

    void relocation()
    {
        for (const auto base : {0x10000u, 0x38100u})
        {
            Guest guest(base);
            require(guest.image.base == base, "wrong placement");
            guest.start();
            for (uint16_t n = 0; n < 14; ++n)
            {
                const auto target = guest.resolve(n);
                if (n == 4 || n == 5)
                    require(guest.run(target, 0) == 0x1234, "setter changed v0");
                else if (n == 6)
                    require(guest.run(target, 2) == 0, "success without handler");
                else
                    guest.run(target, 0, 0, 0, n);
            }
            for (int i = 0; i < 3; ++i)
                guest.run(guest.boot[i], 0, 0, 0, 14 + i);
#ifdef _WIN32
            guest.run(guest.resolve(4), ResidentBus::handler);
            require(guest.run(guest.resolve(6), 2) == 1, "exchange after relocation");
#endif
        }
    }

    struct Exchange : Guest
    {
        Exchange()
        {
            start();
            run(resolve(4), ResidentBus::handler);
        }

        uint32_t authenticate()
        {
            return run(resolve(6), bus.port, 0, (bus.port - 2) * 8);
        }

        void rejectAt(size_t index, bool cancel = false)
        {
            if (authenticate() != 0)
                throw std::runtime_error("fault accepted at index " + std::to_string(index));
            std::vector<unsigned> expected(sequence, sequence + index + 1);
            if (index >= 2)
                expected.push_back(resetCard);
            if (index >= 5)
                expected.push_back(0x80);
            if (cancel)
                expected.push_back(0x8C);
            require(bus.traffic == expected, "wrong cleanup after fault");
            require(!bus.cards[0].touched && !bus.cards[1].touched, "NAND changed on rejection");
        }
    };

    void faults()
    {
        Exchange guest;
        auto &bus = guest.bus;
        auto &ram = guest.memory;
        for (size_t step = 0; step < std::size(sequence); ++step)
        {
            const auto code = sequence[step];
            const bool card = code <= 20 || code >= resetCard;
            // Terminators are deliberately stricter than the measured behavior,
            // including F0 phases 01, 06 and 14.
            for (int fault = 0; fault < (card ? 5 : 2); ++fault)
            {
                bus.traffic.clear();
                bus.cardFault = [&](uint32_t d, uint32_t rx, uint32_t n) {
                    if (bus.traffic.size() != step + 1)
                        return;
                    const bool write = code == 6 || code == 7 || code == 11;
                    switch (fault)
                    {
                    case 0: ram.write8(rx + (write ? 12 : 3), 0); break;
                    case 1: ram.write8(rx + n - 1, 0x54); break;
                    case 2: ram.write32(d, 0x1D100); break;
                    case 3: ram.write8(rx, 1); break;
                    case 4: bus.dropCompletion = true; break;
                    }
                };
                bus.driveFault = [&](IopCpuState &cpu) {
                    if (bus.traffic.size() != step + 1)
                        return false;
                    if (fault == 0)
                        cpu.gpr[2] = 0;
                    else
                    {
                        require(bus.cdvd.dispatchImport(29, cpu), "drive failed");
                        ram.write8(cpu.gpr[7], 0x80);
                    }
                    return true;
                };
                guest.rejectAt(step);
                bus.dropCompletion = false;
            }
        }
        bus.cardFault = {};
        bus.driveFault = {};
        require(guest.authenticate() == 1, "fresh attempt after rejection failed");
    }

    void corruption()
    {
        Exchange guest;
        auto &bus = guest.bus;
        auto &ram = guest.memory;
        for (auto step : {5, 6, 9, 24, 26, 29})
        {
            bus.traffic.clear();
            bus.cardFault = [&](uint32_t, uint32_t rx, uint32_t) {
                if (bus.traffic.size() == static_cast<size_t>(step + 1))
                    ram.write8(rx + 12, ram.read8(rx + 12) ^ 1);
            };
            guest.rejectAt(step);
        }
        bus.cardFault = {};
        // Corrupt drive output before the guest computes the wire XOR.
        bus.traffic.clear();
        bus.driveFault = [&](IopCpuState &cpu) {
            if (cpu.gpr[4] != 0x84)
                return false;
            require(bus.cdvd.dispatchImport(29, cpu), "drive read");
            ram.write8(cpu.gpr[7] + 1, ram.read8(cpu.gpr[7] + 1) ^ 1);
            return true;
        };
        guest.rejectAt(20);
        bus.driveFault = {};
        bus.traffic.clear();
        bus.cardFault = [&](uint32_t, uint32_t rx, uint32_t) {
            if (bus.traffic.back() == 15)
                for (auto offset : {4, 12})
                    ram.write8(rx + offset, ram.read8(rx + offset) ^ 1);
        };
        guest.rejectAt(31);
    }

    void polls()
    {
        Exchange guest;
        auto &bus = guest.bus;
        for (auto index : {12u, 31u})
        {
            for (unsigned status : {1u, 2u, 0x80u, 0x81u})
            {
                for (unsigned busy : {2u, 32u})
                {
                    bus.traffic.clear();
                    unsigned attempts = 0;
                    bus.driveFault = [&](IopCpuState &cpu) {
                        if (cpu.gpr[4] != 0x8F || bus.traffic.size() <= index || attempts++ >= busy)
                            return false;
                        cpu.gpr[2] = 1;
                        guest.memory.write8(cpu.gpr[7], static_cast<uint8_t>(status));
                        return true;
                    };
                    const bool retry = status == 1, success = retry && busy < 32;
                    require(guest.authenticate() == unsigned(success), "wrong busy policy");
                    std::vector<unsigned> expected(sequence, sequence + index);
                    expected.insert(expected.end(), retry ? busy : 1, 0x8F);
                    if (success)
                        expected.insert(expected.end(), sequence + index, std::end(sequence));
                    else
                        expected.insert(expected.end(), {resetCard, 0x80});
                    require(bus.traffic == expected, "poll count or cleanup");
                }
            }
        }
    }

    void cleanupFailure()
    {
        Exchange guest;
        auto &bus = guest.bus;
        bus.cardFault = [&](uint32_t d, uint32_t, uint32_t) {
            if (bus.traffic.size() >= 6)
                guest.memory.write32(d, 0x1D100);
        };
        bus.driveFault = [&](IopCpuState &cpu) {
            if (bus.traffic.size() <= 6)
                return false;
            cpu.gpr[2] = 0;
            return true;
        };
        guest.rejectAt(5, true);
    }

    void removal()
    {
        Exchange guest;
        auto &bus = guest.bus;
        for (size_t step = 0; step < std::size(sequence); ++step)
        {
            if (sequence[step] > 20 && sequence[step] < resetCard)
                continue;
            bus.traffic.clear();
            bus.queued = [&] {
                if (bus.traffic.size() == step + 1)
                    bus.sio->mount(0, nullptr);
            };
            guest.rejectAt(step);
            bus.queued = {};
            bus.sio->mount(0, &bus.cards[0]);
            require(guest.authenticate() == 1, "reinsert did not start a fresh exchange");
        }
    }

    void interruptedReset()
    {
        Exchange guest;
        auto &bus = guest.bus;
        struct Reset {};
        bus.queued = [&] {
            if (bus.traffic.size() == 33)
                throw Reset{}; // abandon this CPU while the final frame is outstanding
        };
        try
        {
            guest.authenticate();
            throw std::runtime_error("exchange escaped reset");
        }
        catch (const Reset &)
        {
            bus.queued = {};
        }
        guest.memory.reset();
        bus.sio->reset();
        bus.kernel.reset();
        guest.imports.reset();
        bus.cdvd.reset();
        require(!guest.resolve(6) && !guest.memory.takeDmaStart(), "stale export or event");
        IopCpuState cpu{};
        cpu.gpr[4] = 0x88;
        cpu.gpr[7] = 0x4000;
        require(bus.cdvd.dispatchImport(29, cpu) && cpu.gpr[2] == 1 &&
                guest.memory.read8(0x4000) == 0x80, "verified drive survived reset");
        guest.image = IopModuleLoader::load(cardResident(), guest.memory, 0x10000);
        guest.start();
        bus.traffic.clear();
        require(guest.authenticate() == 0 && bus.traffic.empty(), "stale handler after reset");
        guest.run(guest.resolve(4), ResidentBus::handler);
        require(guest.authenticate() == 1, "fresh registration failed");
    }

    void concurrency()
    {
        Exchange guest;
        auto &bus = guest.bus;
        bus.queued = [&] {
            if (bus.traffic.size() == 6)
                require(guest.run(guest.resolve(6), 3, 0, 8, -1, 0x1EC000) == 0, "concurrent owner");
        };
        require(guest.authenticate() == 1 && std::ranges::equal(bus.traffic, sequence), "owner disrupted");
        bus.queued = {};
        bus.traffic.clear();
        bus.returned = [&] {
            if (bus.traffic.size() == 6)
                guest.run(guest.resolve(4), 0, 0, 0, -1, 0x1EC000);
        };
        require(guest.authenticate() == 0 && bus.traffic.size() == 7 && bus.traffic.back() == 0x8C,
                "used an invalidated callback");
    }

    void swapMedia()
    {
        Exchange guest;
        auto &bus = guest.bus;
        const CardResidentLink link(guest.memory, guest.imports);
        const auto replace = [&] {
            link.mediaChanged(0);
            bus.sio->mount(0, nullptr);
            link.mediaChanged(0);
            bus.sio->mount(0, &bus.cards[0]);
        };
        for (auto target : {6u, 33u})
        {
            bus.traffic.clear();
            const auto swap = [&] { if (bus.traffic.size() == target) replace(); };
            if (target == 6)
                bus.queued = swap;
            else
                bus.returned = swap;
            require(guest.authenticate() == 0 && bus.traffic.size() == target + 1 &&
                    bus.traffic.back() == 0x8C, "traffic redirected to replacement card");
            bus.queued = bus.returned = {};
            require(guest.authenticate() == 1, "fresh media did not authenticate");
        }
        bus.queued = [&] { link.mediaChanged(1); };
        require(guest.authenticate() == 1, "other slot removal interfered");
        link.unloading(ResidentBus::handler, 16);
        bus.traffic.clear();
        require(guest.authenticate() == 0 && bus.traffic.empty(), "unloaded owner was called");
    }

    void replySizes()
    {
        for (const auto op : {0x84u, 0x85u})
        {
            for (unsigned n = 0; n <= 16; ++n)
                require(IopCdvd::validReply(op, 0, n) == (n == 13), "bad drive success length");
            require(IopCdvd::validReply(op, 0x80, 1) && !IopCdvd::validReply(op, 0x80, 13),
                    "bad drive error length");
        }
    }

    void exchange()
    {
        Guest guest;
        guest.start();
        auto &bus = guest.bus;
        const auto command = guest.resolve(4), device = guest.resolve(5), auth = guest.resolve(6);
        guest.run(device, 0x5000);
        require(guest.run(auth, 2) == 0, "device callback used as command");
        for (auto bad : {3u, 0x200000u, 0xFFFFFFFFu})
        {
            guest.run(command, bad);
            require(guest.run(auth, 2) == 0, "unusable command pointer accepted");
        }
        guest.run(command, ResidentBus::handler);
        for (auto args : {std::array{1, 0, 0}, {2, 1, 0}, {3, 0, 0}, {2, 0, 8}, {4, 0, 16}})
            require(guest.run(auth, args[0], args[1], args[2]) == 0, "unsupported tuple accepted");
        require(bus.traffic.empty(), "unexpected traffic before supported call");
        for (auto port : {2u, 3u, 2u})
        {
            bus.port = port;
            require(guest.run(auth, port, 0, (port - 2) * 8) == 1, "virtual devices did not accept");
            require(std::ranges::equal(bus.traffic, sequence), "incorrect exchange order");
            bus.traffic.clear();
            guest.run(command, 0);
            require(guest.run(auth, port, 0, (port - 2) * 8) == 0 && bus.traffic.empty(), "stale command");
            bus.expectedHandler += 4;
            guest.run(command, bus.expectedHandler);
            guest.run(device, 0);
        }
        require(!bus.cards[0].touched && !bus.cards[1].touched, "unexpected NAND access");
    }

    void invalidDispatch()
    {
        Host host;
        IopSubsystem iop(host);
        require(iop.setResident(cardResident()), "startup");
        for (uint32_t n : {0, 1, 2, 3, 7, 8, 9, 10, 11, 12, 13})
        {
            iop.reset();
            host.logs.clear();
            Irx client(0x50000);
            client.words(0, {0x27BDFFE8, 0xAFBF0014, 0x0C014015, 0,
                             0x8FBF0014, 0, 0x27BD0018, 0x03E00008, 0});
            client.words(0x40, {0x41E00000, 0, 0x103, 0x72636573, 0x006E616D,
                                0x03E00008, 0x24000000 | n, 0, 0});
            client.install(host);
            require(iop.loadModuleBuffer(0x1000).moduleId < 0, "unsupported call returned");
            require(std::ranges::any_of(host.logs, [&](const std::string &line) {
                return line.ends_with("unsupported secrman ordinal " + std::to_string(n));
            }), "missing unsupported-call diagnostic");
        }
    }

    void failedRestart()
    {
        Host host;
        UntouchedCard card;
        IopSubsystem iop(host);
        // A test module returns 0 while a marker is present, then 2 after
        // reset clears RAM. A general resident status of 2 must fail here.
        const uint32_t marker = 2;
        require(iop.writeMemory(0x5000, &marker, 4), "marker");
        Irx resident(0x30000);
        resident.words(0, {0x8C025000, 0, 0x03E00008, 0x38420002});
        require(iop.setResident(resident.bytes), "initial install");
        for (unsigned slot : {0u, 1u})
            iop.mountCard(slot, &card);
        const auto probe = [&](unsigned slot) {
            // Guest PIO five-clock F3, wait past the scheduled IRQ, return RECV1.
            Irx client(0x40000);
            client.words(0, {
                0x3C08BF81, 0x340903BC, 0xAD098268,
                0x3C090014, 0x35290542 | slot, 0xAD098200, 0xAD008204,
                0x34090081, 0xA1098260, 0x340900F3, 0xA1098260,
                0xA1008260, 0xA1008260, 0xA1008260, 0x340903B1, 0xAD098268,
                0x34091000, 0x2529FFFF, 0x1520FFFE, 0, 0x8D02826C, 0, 0x03E00008, 0});
            client.install(host);
            return iop.loadModuleBuffer(0x1000).startResult;
        };
        require(probe(0) == 0x1100 && probe(1) == 0x1100, "missing mounted cards");
        iop.reset();
        require(probe(0) == 0x1D100 && probe(1) == 0x1D100, "failed restart left cards mounted");
    }

    void registration()
    {
        Guest guest;
        // Corrupt the export signature so the real LOADCORE bridge refuses
        // publication. Startup must stop before registering boot callbacks.
        const auto signature = guest.memory.read32(guest.image.base);
        guest.memory.write32(guest.image.base, 0);
        require(guest.run(guest.image.entry) != 0 && !guest.resolve(6) && !guest.boot[0],
                "startup continued after failed publication");
        guest.memory.write32(guest.image.base, signature);
        guest.failBoot = true;
        require(guest.run(guest.image.entry) != 0 && !guest.resolve(6), "failed startup published library");
        IopSubsystem iop(guest.host);
        require(iop.setResident(cardResident()), "resident bridge failed");
        require(!iop.setResident(cardResident()), "duplicate resident installed");
        iop.reset();
        require(!iop.setResident(cardResident()), "lost saved image on reset");
        require(iop.setResident({}), "clear failed");
        iop.reset();
        require(iop.setResident(cardResident()), "clear did not survive reset");
    }
}

int main()
{
    const Test cases[] = {
        {"resident relocation, exports and unsupported-call faults", relocation},
        {"resident registration, rollback and reset", registration},
        {"unimplemented guest imports fail dispatch with ordinal", invalidDispatch},
        {"failed resident restart ejects both sockets", failedRestart},
        {"short and oversized drive replies", replySizes},
#ifdef _WIN32
        {"both sockets, explicit ID and independent callback lifetimes", exchange},
        {"rejection and exact cleanup at every transaction step", faults},
        {"wire XOR and device rejection of corrupted data", corruption},
        {"bounded polls at both boundaries", polls},
        {"unanswered cleanup and failed drive reset", cleanupFailure},
        {"removal during every queued frame and fresh reinsertion", removal},
        {"reset interrupts verified exchange and drops both callbacks", interruptedReset},
        {"concurrent sockets and callback invalidation", concurrency},
        {"reinsert while queued, after final ACK, and owner unload", swapMedia},
#endif
    };
    return run(cases);
}
