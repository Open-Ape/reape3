#include "emulator/core/iop_cpu.h"
#include "emulator/core/iop_kernel.h"
#include "emulator/core/iop_memory.h"
#include "emulator/imports/iop_cdvd.h"
#include "emulator/imports/iop_imports.h"
#include "emulator/imports/iop_loadcore.h"
#include "emulator/imports/iop_timrman.h"
#include "emulator/services/iop_rpc.h"
#include "ps2x/iop/iop_host.h"

#include <cstdint>
#include <chrono>
#include <cstring>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>

namespace
{
    using namespace ps2x::iop;
    using namespace ps2x::iop::detail;

    constexpr uint32_t kExportMagic = 0x41C00000u;
    constexpr int32_t kLibraryNotFound = -213;
    constexpr int32_t kIllegalLibrary = -214;

    class NullHost : public IopHost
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
    };

    class CdRootHost final : public NullHost
    {
    public:
        explicit CdRootHost(std::filesystem::path rootPath)
            : root(std::move(rootPath))
        {
        }

        std::string hostPath(HostPathKind kind) const override
        {
            return kind == HostPathKind::CdRoot ? root.string() : std::string{};
        }

    private:
        std::filesystem::path root;
    };

    class RecordingExecutor final : public IopGuestExecutor
    {
    public:
        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t,
                                      uint32_t,
                                      uint32_t gp) override
        {
            if (observedTimers)
                deadlineDuringCall = observedTimers->nextEventCycle(UINT64_MAX);
            ++calls;
            lastAddress = address;
            lastArgument = a0;
            lastCommon = a1;
            lastGp = gp;
            return callbackResult;
        }

        const IopTimrman *observedTimers = nullptr;
        uint64_t deadlineDuringCall = 0u;
        uint32_t callbackResult = 0u;
        uint32_t calls = 0u;
        uint32_t lastAddress = 0u;
        uint32_t lastArgument = 0u;
        uint32_t lastCommon = 0u;
        uint32_t lastGp = 0u;
    };

    bool expect(bool condition, std::string_view message)
    {
        if (condition)
            return true;
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }

    // Runs a few hand-assembled instructions one at a time on the bare processor.
    struct CpuProbe
    {
        static constexpr uint32_t code = 0x00002000u;
        static constexpr uint32_t data = 0x00003000u;
        static constexpr uint32_t oldT0 = 0xA1B2C3D4u;
        static constexpr uint32_t oldT1 = 0x51627384u;
        static constexpr uint32_t t0 = 8u, t1 = 9u, t2 = 10u, a0 = 4u;
        static constexpr uint32_t nop = 0u;
        static constexpr uint32_t copyT0ToT2 = 0x01005021u; // addu t2, t0, zero

        // The top bits differ from byte to byte so that sign extension and a
        // byte taken from the wrong lane both show.
        static constexpr uint8_t bytes[8] = {0x91u, 0x12u, 0xE3u, 0x74u, 0xC5u, 0x36u, 0xA7u, 0x08u};

        IopMemory memory;
        IopCpuCore core{memory};
        IopCpuState cpu;

        explicit CpuProbe(std::initializer_list<uint32_t> words)
        {
            for (uint32_t i = 0u; i < 8u; ++i)
                memory.write8(data + i, bytes[i]);
            uint32_t address = code;
            for (const uint32_t word : words)
            {
                memory.write32(address, word);
                address += 4u;
            }
            cpu.pc = code;
            cpu.gpr[a0] = data;
            cpu.gpr[t0] = oldT0;
            cpu.gpr[t1] = oldT1;
        }

        void step(uint32_t count)
        {
            while (count-- != 0u)
                (void)core.executeInstruction(cpu);
        }

        static uint32_t memoryOp(uint32_t opcode, uint32_t target, uint32_t offset, uint32_t base = a0)
        {
            return (opcode << 26u) | (base << 21u) | (target << 16u) | offset;
        }
    };

    constexpr uint32_t kLwl = 0x22u;
    constexpr uint32_t kLwr = 0x26u;

    // Expected values are built byte by byte from the documented little-endian
    // rule, not with the masks and shifts of the processor under test.
    uint32_t mergeUnaligned(uint32_t opcode, uint32_t offset, uint32_t reg)
    {
        uint8_t lane[4];
        for (uint32_t i = 0u; i < 4u; ++i)
            lane[i] = static_cast<uint8_t>(reg >> (8u * i));
        const uint32_t wordStart = offset - offset % 4u;
        if (opcode == kLwl)
        {
            uint32_t to = 3u;
            for (uint32_t from = offset + 1u; from-- > wordStart; --to)
                lane[to] = CpuProbe::bytes[from];
        }
        else
        {
            uint32_t to = 0u;
            for (uint32_t from = offset; from < wordStart + 4u; ++from, ++to)
                lane[to] = CpuProbe::bytes[from];
        }
        uint32_t value = 0u;
        for (uint32_t i = 4u; i-- > 0u;)
            value = value * 256u + lane[i];
        return value;
    }

    struct CheckCount
    {
        uint32_t total = 0u;
        uint32_t failed = 0u;

        void equal(uint32_t actual, uint32_t expected)
        {
            ++total;
            failed += actual == expected ? 0u : 1u;
        }

        bool passed(std::string_view message) const
        {
            if (failed == 0u)
                return total != 0u;
            std::cerr << "FAIL: " << message << " (" << failed << " of " << total << " checks)\n";
            return false;
        }
    };

    bool testUnalignedLoadPairs()
    {
        using P = CpuProbe;
        CheckCount adjacent, separated, delaySlot, wholeWord, otherRegister;
        for (const uint32_t first : {kLwl, kLwr})
        {
            const uint32_t second = first == kLwl ? kLwr : kLwl;
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                for (uint32_t j = 0u; j < 8u; ++j)
                {
                    const uint32_t half = mergeUnaligned(first, i, P::oldT0);
                    const uint32_t both = mergeUnaligned(second, j, half);
                    const uint32_t op1 = P::memoryOp(first, P::t0, i);
                    const uint32_t op2 = P::memoryOp(second, P::t0, j);

                    P pair{op1, op2, P::nop};
                    pair.step(3u);
                    adjacent.equal(pair.cpu.gpr[P::t0], both);

                    P spaced{op1, P::nop, op2, P::nop};
                    spaced.step(4u);
                    separated.equal(spaced.cpu.gpr[P::t0], both);

                    // Only the merge input of LWL/LWR bypasses the load delay.
                    // An ordinary reader in the same slot still gets the old value.
                    P reader{op1, P::copyT0ToT2, op2, P::nop};
                    reader.step(4u);
                    delaySlot.equal(reader.cpu.gpr[P::t2], P::oldT0);
                    separated.equal(reader.cpu.gpr[P::t0], both);

                    P two{op1, P::memoryOp(second, P::t1, j), P::nop};
                    two.step(3u);
                    otherRegister.equal(two.cpu.gpr[P::t0], half);
                    otherRegister.equal(two.cpu.gpr[P::t1], mergeUnaligned(second, j, P::oldT1));
                }
            }

            // The use the pair exists for: one word from any byte address.
            for (uint32_t start = 0u; start < 4u; ++start)
            {
                uint32_t expected = 0u;
                for (uint32_t i = 4u; i-- > 0u;)
                    expected = expected * 256u + P::bytes[start + i];
                P word{P::memoryOp(first, P::t0, first == kLwl ? start + 3u : start),
                       P::memoryOp(second, P::t0, second == kLwl ? start + 3u : start), P::nop};
                word.step(3u);
                wholeWord.equal(word.cpu.gpr[P::t0], expected);
            }
        }
        bool ok = adjacent.passed("LWL/LWR did not merge with the load still in the delay slot");
        ok &= wholeWord.passed("back-to-back LWL/LWR did not load the unaligned word");
        ok &= separated.passed("LWL/LWR with an instruction between them merged wrongly");
        ok &= delaySlot.passed("an ordinary reader in the LWL/LWR delay slot did not see the old register");
        ok &= otherRegister.passed("LWL/LWR of different registers affected each other");
        return ok;
    }

    bool testUnalignedLoadNeighbours()
    {
        using P = CpuProbe;
        CheckCount plainLoad, aluWrite, sameBase, branch, exception;
        for (const uint32_t opcode : {kLwl, kLwr})
        {
            const uint32_t other = opcode == kLwl ? kLwr : kLwl;
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                const uint32_t op = P::memoryOp(opcode, P::t0, i);
                const uint32_t half = mergeUnaligned(opcode, i, P::oldT0);
                const uint32_t last = P::memoryOp(other, P::t0, i);
                const uint32_t both = mergeUnaligned(other, i, half);

                // LB, LH, LW, LBU, LHU of bytes 4.. with their extended values.
                const struct { uint32_t opcode, value; } plain[] = {
                    {0x20u, 0xFFFFFFC5u}, {0x21u, 0x000036C5u}, {0x23u, 0x08A736C5u},
                    {0x24u, 0x000000C5u}, {0x25u, 0x000036C5u}};
                for (const auto &load : plain)
                {
                    P same{P::memoryOp(load.opcode, P::t0, 4u), op, P::nop};
                    same.step(3u);
                    plainLoad.equal(same.cpu.gpr[P::t0], mergeUnaligned(opcode, i, load.value));

                    P different{P::memoryOp(load.opcode, P::t1, 4u), op, P::nop};
                    different.step(3u);
                    plainLoad.equal(different.cpu.gpr[P::t0], half);
                    plainLoad.equal(different.cpu.gpr[P::t1], load.value);
                }

                // A later write in the delay slot replaces the load, so the
                // second half must merge with that write.
                P alu{op, 0x24081234u, last, P::nop}; // addiu t0, zero, 0x1234
                alu.step(4u);
                aluWrite.equal(alu.cpu.gpr[P::t0], mergeUnaligned(other, i, 0x1234u));

                // The address is an ordinary register read: no bypass there.
                P base{P::memoryOp(opcode, P::t0, i, P::t0), P::memoryOp(other, P::t0, i, P::t0), P::nop};
                base.cpu.gpr[P::t0] = P::data;
                base.step(3u);
                sameBase.equal(base.cpu.gpr[P::t0],
                               mergeUnaligned(other, i, mergeUnaligned(opcode, i, P::data)));

                // First half in a branch delay slot, second half at the target.
                P taken{0x10000002u, op, 0x24080000u, last, P::nop}; // beq zero, zero, +2
                taken.step(4u);
                branch.equal(taken.cpu.gpr[P::t0], both);
                branch.equal(taken.cpu.pc, P::code + 20u);

                // A branch between the halves compares the old value.
                P compare{op, 0x11090002u, P::nop, 0x24080000u, last, P::nop}; // beq t0, t1, +2
                compare.cpu.gpr[P::t1] = P::oldT0;
                compare.step(5u);
                branch.equal(compare.cpu.gpr[P::t0], both);
                branch.equal(compare.cpu.pc, P::code + 24u);

                // An exception is precise: the load before it has completed
                // when the handler saves the registers.
                P trap{op, 0x0000000Cu, last, P::nop}; // syscall
                trap.step(2u);
                exception.equal(trap.cpu.gpr[P::t0], half);
                trap.cpu.pc = trap.cpu.cop0[14] + 4u;
                trap.step(2u);
                exception.equal(trap.cpu.gpr[P::t0], both);

                P interrupt{op, last, P::nop};
                interrupt.step(1u);
                interrupt.core.raiseException(interrupt.cpu, 0u, interrupt.cpu.pc, false);
                exception.equal(interrupt.cpu.gpr[P::t0], half);
                interrupt.cpu.pc = interrupt.cpu.cop0[14];
                interrupt.step(2u);
                exception.equal(interrupt.cpu.gpr[P::t0], both);
            }
        }
        bool ok = plainLoad.passed("LWL/LWR did not merge with a plain load right before it");
        ok &= aluWrite.passed("LWL/LWR ignored a register write in the delay slot");
        ok &= sameBase.passed("LWL/LWR with the target as base used the wrong address or merge value");
        ok &= branch.passed("a branch between LWL and LWR changed the result");
        ok &= exception.passed("an exception between LWL and LWR lost the pending load");
        return ok;
    }

    bool testSifGetOtherData()
    {
        struct Host final : NullHost
        {
            bool readGuest(uint32_t address, void *dst, size_t size) const override
            {
                if (address != 0x20000 || size != 24)
                    return false;
                std::memset(dst, 0x5E, size);
                return true;
            }
        } host;
        IopMemory memory;
        IopKernel kernel(memory);
        IopRpcBridge bridge(host, memory, kernel);
        IopCpuState cpu{};
        cpu.gpr[4] = 0x2000;
        cpu.gpr[5] = 0x20000;
        cpu.gpr[6] = 0xA0003011;
        cpu.gpr[7] = 24;
        cpu.gpr[29] = 0x4000;
        const auto send = [&]() { return bridge.dispatchSifCmdImport(23, cpu) && cpu.gpr[2] == 0; };
        if (!expect(send() && memory.read8(0x3010) == 0 && memory.read8(0x3011) == 0x5E &&
                    memory.read8(0x3028) == 0x5E && memory.read8(0x3029) == 0, "bounded blocking EE to IOP transfer"))
            return false;
        cpu.gpr[6] = IopMemory::RamSize - 23;
        if (!expect(!send(), "invalid IOP receive span"))
            return false;
        cpu.gpr[6] = 0x3000;
        memory.write32(0x4010, 1);
        if (!expect(!send() && memory.read32(0x3000) == 0, "unsupported NOWAIT must not transfer"))
            return false;
        memory.write32(0x4010, 0);
        cpu.gpr[5]++;
        return expect(!send() && memory.read32(0x3000) == 0, "failed EE read must not change IOP bytes");
    }

    bool testSifSoftwareRegisters()
    {
        NullHost host;
        IopMemory memory;
        IopKernel kernel(memory);
        IopRpcBridge bridge(host,memory,kernel);
        IopCpuState cpu{};
        cpu.gpr[4]=31u;
        if (!expect(bridge.dispatchSifCmdImport(6u,cpu) && cpu.gpr[2]==0u,"IOP sreg not initially zero")) return false;
        uint32_t packet[]={24u,0u,0x80000001u,0u,31u,0x12345678u};
        if (!expect(bridge.receiveCommand(packet,sizeof(packet)),"Valid SET_SREG rejected")) return false;
        if (!expect(bridge.dispatchSifCmdImport(6u,cpu) && cpu.gpr[2]==0x12345678u,"EE command did not reach IOP GetSreg")) return false;
        cpu.gpr[5]=0x87654321u;
        if (!expect(bridge.dispatchSifCmdImport(7u,cpu) && bridge.dispatchSifCmdImport(6u,cpu) &&
                    cpu.gpr[2]==0x87654321u,"IOP SetSreg/GetSreg roundtrip failed")) return false;
        packet[4]=32u;
        if (!expect(!bridge.receiveCommand(packet,sizeof(packet)),"Out-of-range sreg accepted")) return false;
        packet[4]=31u; packet[0]=20u;
        if (!expect(!bridge.receiveCommand(packet,sizeof(packet)),"Mismatched packet size accepted")) return false;
        packet[0]=24u;
        if (!expect(!bridge.receiveCommand(packet,20u),"Truncated SET_SREG accepted")) return false;
        bridge.reset();
        if (!expect(bridge.dispatchSifCmdImport(6u,cpu) && cpu.gpr[2]==0u,"Reset retained IOP sregs")) return false;
        cpu.gpr[4]=1u;cpu.gpr[5]=0x12340u;cpu.gpr[6]=0x45670u;cpu.gpr[28]=0x89AB0u;
        memory.write32(0x12340u,0x03E00008u);memory.write32(0x12344u,0u);
        if (!expect(bridge.dispatchSifCmdImport(10u,cpu) && cpu.gpr[2]==0u,"Command handler registration failed")) return false;
        packet[0]=24u;packet[2]=1u;packet[4]=0xFACE1234u;
        RecordingExecutor executor;
        if (!expect(bridge.receiveCommand(packet,sizeof(packet)) && executor.calls==0u,"Command was rejected or ran before scheduling")) return false;
        if (!expect(bridge.hasPendingCommands(), "Queued command would be skipped while idle")) return false;
        bridge.dispatchPendingCommands(executor);
        if (!expect(!bridge.hasPendingCommands(), "Dispatched command still pending")) return false;
        if (!expect(executor.calls==1u && executor.lastAddress==0x12340u && executor.lastGp==0x89AB0u &&
                    executor.lastCommon==0x45670u && memory.read32(executor.lastArgument+16u)==0xFACE1234u,
                    "Command lost packet contents, callback or gp")) return false;
        if (!expect(bridge.receiveCommand(packet, sizeof(packet)), "Could not enqueue before module stop")) return false;
        bridge.removeServersInRange(0x12000u, 0x1000u);
        if (!expect(!bridge.receiveCommand(packet, sizeof(packet)), "Stopped module kept a command handler")) return false;
        cpu.gpr[5] = 0x13340u;
        memory.write32(cpu.gpr[5], 0x03E00008u);
        memory.write32(cpu.gpr[5] + 4u, 0u);
        if (!expect(bridge.dispatchSifCmdImport(10u, cpu) && !cpu.gpr[2], "Re-register command")) return false;
        bridge.dispatchPendingCommands(executor);
        if (!expect(executor.calls == 1u, "Old packet reached a replacement module")) return false;
        if (!expect(bridge.receiveCommand(packet, sizeof(packet)), "Cannot queue on replacement")) return false;
        cpu.gpr[6] += 4u;
        if (!expect(bridge.dispatchSifCmdImport(10u, cpu), "Re-register same entry")) return false;
        bridge.dispatchPendingCommands(executor);
        if (!expect(executor.calls == 1u, "Old packet crossed re-registration")) return false;
        if (!expect(bridge.receiveCommand(packet, sizeof(packet)), "Queue new packet")) return false;
        bridge.dispatchPendingCommands(executor);
        if (!expect(executor.calls == 2u && executor.lastAddress == cpu.gpr[5], "New packet lost")) return false;
        cpu.gpr[4]=1u;
        if (!expect(bridge.dispatchSifCmdImport(11u,cpu) && !bridge.receiveCommand(packet,sizeof(packet)),"Removed handler still accepted commands")) return false;
        cpu={};cpu.gpr[4]=1u;cpu.gpr[5]=0x4000u;cpu.gpr[6]=16u;cpu.gpr[28]=0x89AB0u;cpu.gpr[29]=0x5000u;
        memory.write32(0x4000u,16u);memory.write32(0x4004u,0u);memory.write32(0x4008u,1u);memory.write32(0x400Cu,0u);
        memory.write32(0x5010u,0u);memory.write32(0x5014u,0u);
        memory.write32(0x5018u,0x12340u);memory.write32(0x501Cu,0x45670u);
        RecordingExecutor completion;
        if (!expect(bridge.dispatchSifCmdImport(28u,cpu,&completion) && cpu.gpr[2]!=0u &&
                    completion.calls==1u && completion.lastAddress==0x12340u && completion.lastArgument==0x45670u &&
                    completion.lastGp==0x89AB0u,"SifSendCmdIntr did not execute the completion callback")) return false;
        return true;
    }

    bool testLoadcoreRebootLibraryMode()
    {
        IopMemory memory;
        IopImportRegistry imports(memory);
        IopLoadcore loadcore(memory, imports);

        IopCpuState cpu{};
        cpu.gpr[4] = 0u;
        cpu.gpr[5] = 2u;
        if (!expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 was not handled") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) == kIllegalLibrary,
                    "loadcore:27 did not reject a null export table"))
            return false;

        constexpr uint32_t table = 0x1000u;
        memory.write32(table, kExportMagic);
        memory.write16(table + 8u, 0x0101u);
        memory.write16(table + 10u, 0x1234u);
        const char name[8] = {'t', 'e', 's', 't', 'l', 'i', 'b', '\0'};
        (void)memory.writeRam(table + 12u, name, sizeof(name));
        memory.write32(table + 20u, 0u);

        cpu = {};
        cpu.gpr[4] = table;
        cpu.gpr[5] = 2u;
        if (!expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 rejected a valid export table") ||
            !expect(cpu.gpr[2] == 0u, "loadcore:27 returned an error for a valid export table") ||
            !expect(memory.read16(table + 10u) == 0x1232u,
                    "loadcore:27 did not replace only export mode bits 1 and 2"))
            return false;

        constexpr uint32_t invalidTable = 0x1100u;
        memory.write32(invalidTable, 0xDEADBEEFu);
        cpu = {};
        cpu.gpr[4] = invalidTable;
        cpu.gpr[5] = 6u;
        if (!expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 did not consume an invalid-table call") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) == kLibraryNotFound,
                    "loadcore:27 returned the wrong invalid-table error"))
            return false;

        if (!expect(imports.registerExportTable(table), "test export table did not register"))
            return false;
        memory.write32(table, 0u);
        cpu = {};
        cpu.gpr[4] = table;
        cpu.gpr[5] = 6u;
        return expect(loadcore.dispatchImport(27u, cpu), "loadcore:27 rejected a registered table") &&
               expect(cpu.gpr[2] == 0u, "loadcore:27 returned an error for a registered table") &&
               expect(memory.read16(table + 10u) == 0x1236u,
                      "loadcore:27 did not update a registered table's mode");
    }

    bool pollEvent(IopKernel &kernel, int eventId, uint32_t bits, uint32_t resultAddress, int32_t expected)
    {
        IopCpuState cpu{};
        cpu.gpr[4] = static_cast<uint32_t>(eventId);
        cpu.gpr[5] = bits;
        cpu.gpr[6] = 0u; // WEF_AND
        cpu.gpr[7] = resultAddress;
        return expect(kernel.dispatchEventImport(11u, cpu), "PollEventFlag was not handled") &&
               expect(static_cast<int32_t>(cpu.gpr[2]) == expected, "PollEventFlag returned an unexpected result");
    }

    bool testMechaConRegisters()
    {
        IopMemory memory;
        constexpr uint32_t command = 0xBF402016, status = 0x1F402017, result = 0xBF402018;
        if (!expect(memory.isHardwareAddress(command) && memory.read8(status) == 0x40, "empty CDVD result FIFO"))
            return false;
        memory.write8(command, 0x1B);
        if (!expect(memory.read8(status) == 0 && memory.read8(result) == 0 && memory.read8(status) == 0x40,
                    "cancel power-off readiness returns one no-error byte on an idle MechaCon"))
            return false;
        memory.write8(status, 0);
        memory.write8(command, 0x80);
        if (!expect(memory.read8(command) == 0x80 && memory.read8(status) == 0 && memory.read8(result) == 0 &&
                    memory.read8(status) == 0x40, "one-byte reset result across MMIO aliases"))
            return false;
        memory.write8(command, 0x80);
        if (!expect(memory.read8(result) == 0x80, "missing reset parameter rejected"))
            return false;
        for (unsigned i = 0; i < 17; ++i)
            memory.write8(status, 0);
        memory.write8(command, 0x80);
        return expect(memory.read8(result) == 0x80, "overflow must not wrap to one parameter");
    }

    bool testCdvdSpecialControl()
    {
        NullHost host;
        IopMemory memory;
        IopKernel kernel(memory);
        kernel.reset();
        IopCdvd cdvd(host, memory, kernel);
        cdvd.reset();

        constexpr uint32_t param = 0x2000u;
        constexpr uint32_t eventResult = 0x2010u;
        IopCpuState cpu{};
        memory.write32(param, 0xCAFE1234);
        cpu.gpr[4] = 0x80;
        cpu.gpr[6] = 1;
        cpu.gpr[7] = param;
        cpu.gpr[2] = 1;
        if (!expect(cdvd.dispatchImport(29, cpu) && !cpu.gpr[2] && memory.read32(param)==0xCAFE1234,
                    "invalid transport must leave guest output intact"))
            return false;
        cpu.gpr[6] = 0;
        if (!expect(cdvd.dispatchImport(29, cpu) && cpu.gpr[2] == 1 && memory.read32(param) == 0xCAFE1280,
                    "missing argument reaches the same device error as direct MMIO"))
            return false;
        cpu.gpr[5] = 0x80002100;
        cpu.gpr[6] = 1;
        if (!expect(cdvd.dispatchImport(29, cpu) && cpu.gpr[2] == 1 && memory.read32(param) == 0xCAFE1200 &&
                    memory.read8(0x1F402016) == 0x80 && memory.read8(0x1F402017) == 0x40,
                    "sceCdApplySCmd drains one reset byte from the shared device"))
            return false;
        memory.write8(0x2100, 16);
        if (!expect(cdvd.dispatchImport(29, cpu) && cpu.gpr[2] == 1 && memory.read32(param) == 0xCAFE1280,
                    "device error differs from transport failure"))
            return false;
        cpu.gpr[4] = 0x84;
        cpu.gpr[6] = 0;
        cpu.gpr[7] = IopMemory::RamSize - 12;
        if (!expect(cdvd.dispatchImport(29, cpu) && !cpu.gpr[2] && memory.read8(0x1F402016) == 0x80,
                    "short challenge destination cannot advance the device"))
            return false;
        cpu = {};
        cpu.gpr[4] = param;
        memory.write8(param + 8, 0xA5);
        if (!expect(cdvd.dispatchImport(24, cpu) && cpu.gpr[2] == 1 && memory.read8(0xBF402016) == 8 &&
                    memory.read8(param) == 0 && memory.read8(param + 4) == 0 && memory.read8(param + 8) == 0xA5,
                    "guest clock reads eight bytes through the CDVD device"))
            return false;
        constexpr uint8_t maxima[]{0,0x59,0x59,0x23,0,0x31,0x12,0x99};
        for (unsigned i = 1; i < 8; ++i)
        {
            const auto field = memory.read8(param + i);
            if (!expect(field <= maxima[i] && (field & 15) < 10 && (field || (i != 5 && i != 6)),
                        "clock field out of BCD range"))
                return false;
        }
        cpu.gpr[4] = static_cast<uint32_t>(-11); // sceCdSC: return cdvdman interrupt event flag
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "cdvdman:50 was not handled") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) > 0, "sceCdSC(-11) did not return a valid event flag"))
            return false;
        const int eventId = static_cast<int>(cpu.gpr[2]);

        if (!pollEvent(kernel, eventId, 0x29u, eventResult, 0) ||
            !expect(memory.read32(eventResult) == 0x29u, "cdvdman event flag did not start with bits 0x29"))
            return false;

        IopCpuState clear{};
        clear.gpr[4] = static_cast<uint32_t>(eventId);
        clear.gpr[5] = ~0x29u;
        if (!expect(kernel.dispatchEventImport(8u, clear), "ClearEventFlag was not handled") ||
            !pollEvent(kernel, eventId, 0x29u, eventResult, -418))
            return false;

        cpu = {};
        cpu.gpr[4] = 0x12345u;
        if (!expect(cdvd.dispatchImport(7u, cpu), "sceCdSeek was not handled") ||
            !pollEvent(kernel, eventId, 0x29u, eventResult, 0))
            return false;

        memory.write8(param, 0x30u);
        cpu = {};
        cpu.gpr[4] = static_cast<uint32_t>(-2);
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "sceCdSC(-2) was not handled") ||
            !expect(cpu.gpr[2] == 0x30u, "sceCdSC(-2) did not store the low-byte error"))
            return false;

        memory.write32(param, 0u);
        cpu = {};
        cpu.gpr[4] = static_cast<uint32_t>(-1);
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "sceCdSC(-1) was not handled") ||
            !expect(cpu.gpr[2] == 0u, "sceCdSC(-1) returned the wrong initial stream state") ||
            !expect(memory.read32(param) == 0x30u, "sceCdSC(-1) did not publish the last error"))
            return false;

        cpu = {};
        cpu.gpr[4] = 2u;
        cpu.gpr[5] = param;
        if (!expect(cdvd.dispatchImport(50u, cpu), "sceCdSC(2) was not handled") ||
            !expect(cpu.gpr[2] == 2u, "sceCdSC(2) did not update the stream state"))
            return false;

        cpu = {};
        cpu.gpr[4] = static_cast<uint32_t>(-1);
        cpu.gpr[5] = param;
        return expect(cdvd.dispatchImport(50u, cpu), "second sceCdSC(-1) was not handled") &&
               expect(cpu.gpr[2] == 2u, "sceCdSC(-1) did not preserve the stream state");
    }

    bool testCdvdSearchFile()
    {
        const auto suffix = std::to_string(
            static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
        const std::filesystem::path root =
            std::filesystem::temp_directory_path() / ("ps2x-iop-cdvd-search-" + suffix);
        const std::filesystem::path movieDirectory = root / "MOVIE";
        const std::filesystem::path moviePath = movieDirectory / "OPENING.PSS";
        std::error_code error;
        std::filesystem::create_directories(movieDirectory, error);
        if (!expect(!error, "could not create the temporary CD root"))
            return false;
        {
            std::ofstream movie(moviePath, std::ios::binary);
            movie.write("PSS!", 4);
        }

        CdRootHost host(root);
        IopMemory memory;
        IopKernel kernel(memory);
        kernel.reset();
        IopCdvd cdvd(host, memory, kernel);
        cdvd.reset();

        constexpr uint32_t resultAddress = 0x2400u;
        constexpr uint32_t pathAddress = 0x2480u;
        const char path[] = "cdrom0:\\movie\\opening.pss;1";
        (void)memory.writeRam(pathAddress, path, sizeof(path));

        IopCpuState cpu{};
        cpu.gpr[4] = resultAddress;
        cpu.gpr[5] = pathAddress;
        const bool handled = cdvd.dispatchImport(10u, cpu);
        const bool passed =
            expect(handled, "cdvdman:10 was not handled") &&
            expect(cpu.gpr[2] == 1u, "sceCdSearchFile did not find a case-insensitive ISO path") &&
            expect(memory.read32(resultAddress) >= 20u, "sceCdSearchFile returned an invalid LSN") &&
            expect(memory.read32(resultAddress + 4u) == 4u, "sceCdSearchFile returned the wrong size") &&
            expect(memory.readString(resultAddress + 8u, 16u) == "OPENING.PSS",
                   "sceCdSearchFile returned the wrong file name");

        std::filesystem::remove_all(root, error);
        return passed;
    }

    bool testKernelIdleDeadline()
    {
        IopMemory memory;
        IopKernel kernel(memory);
        constexpr uint32_t entry = 0x10000u;
        if (!memory.zeroRam(entry, 8u) ||
            !expect(!kernel.beginNextReady(0u) && kernel.idleUntil() == UINT64_MAX, "Empty kernel was not idle"))
            return false;

        const int id = kernel.createModuleStartThread(entry, 0u, 0u, 0u);
        IopThread *thread = kernel.beginNextReady(1u);
        if (!expect(id && thread && thread->id == id, "Creation did not wake an idle kernel"))
            return false;
        kernel.delayCurrentUntil(100u, thread->cpu);
        kernel.endTimeslice(*thread, 0u);
        if (!expect(!kernel.beginNextReady(2u) && kernel.idleUntil() == 100u &&
                    !kernel.beginNextReady(99u), "Delayed thread did not stay idle until its deadline"))
            return false;

        IopCpuState cpu{};
        cpu.gpr[4] = static_cast<uint32_t>(id);
        if (!expect(kernel.dispatchThreadImport(18u, cpu, 99u) && kernel.beginNextReady(99u) == thread,
                    "ReleaseWaitThread did not invalidate the delay"))
            return false;
        kernel.delayCurrentUntil(110u, thread->cpu);
        kernel.endTimeslice(*thread, 0u);
        return expect(!kernel.beginNextReady(100u) && kernel.idleUntil() == 110u &&
                      kernel.beginNextReady(110u) == thread, "Rearmed thread woke on the wrong cycle");
    }

    bool testTimrmanDeadlines()
    {
        IopTimrman timers;
        timers.reset();
        uint64_t now = 100u;
        const auto call = [&](uint16_t ordinal, uint32_t id, uint32_t a1 = 0u, uint32_t a2 = 0u) {
            IopCpuState cpu{};
            cpu.gpr[4] = id;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            return timers.dispatchImport(ordinal, cpu, now) ? cpu.gpr[2] : UINT32_MAX;
        };
        const uint32_t first = call(4u, 1u, 16u, 1u);
        const uint32_t second = call(4u, 1u, 16u, 1u);
        if (!expect(call(20u, first, 50u, 0x12340u) == 0u && call(7u, first, 1u) == 0u &&
                    timers.nextEventCycle(1000u) == 150u, "Missing compare after SetTimerMode") ||
            !expect(call(21u, second, 0x23450u) == 0u && call(7u, second, 1u) == 0u &&
                    call(9u, second, 0xFFF0u) == 0u && timers.nextEventCycle(1000u) == 116u,
                    "Counter write did not advance the overflow deadline") ||
            !expect(call(11u, first, 8u) == 0u && timers.nextEventCycle(1000u) == 108u &&
                    timers.nextEventCycle(105u) == 105u, "Earlier compare or slice bound lost") ||
            !expect(call(6u, first) == 0u && timers.nextEventCycle(1000u) == 116u,
                    "FreeHardTimer did not expose the other deadline"))
            return false;

        RecordingExecutor executor;
        timers.serviceDue(115u, executor);
        if (!expect(!executor.calls, "Overflow ran too early"))
            return false;
        now = 116u;
        timers.serviceDue(now, executor);
        if (!expect(executor.calls == 1u && executor.lastAddress == 0x23450u &&
                    timers.nextEventCycle(UINT64_MAX) == UINT64_MAX, "Zero return did not stop overflow") ||
            !expect(call(7u, second, 1u) == 0u && timers.nextEventCycle(UINT64_MAX) != UINT64_MAX,
                    "Restart did not schedule overflow"))
            return false;
        timers.reset();
        return expect(timers.nextEventCycle(UINT64_MAX) == UINT64_MAX, "Reset left a timer deadline");
    }

    bool testTimrmanPeriodicCallback()
    {
        IopTimrman timrman;
        timrman.reset();
        IopCpuState cpu{};

        cpu.gpr[4] = 1u; // SYSCLK
        cpu.gpr[5] = 32u;
        cpu.gpr[6] = 1u;
        if (!expect(timrman.dispatchImport(4u, cpu, 100u), "AllocHardTimer was not handled") ||
            !expect(static_cast<int32_t>(cpu.gpr[2]) > 0, "AllocHardTimer did not allocate a 32-bit timer"))
            return false;
        const uint32_t timerId = cpu.gpr[2];

        cpu = {};
        cpu.gpr[4] = timerId;
        cpu.gpr[5] = 100u;
        cpu.gpr[6] = 0x12340u;
        cpu.gpr[7] = 0x45670u;
        cpu.gpr[28] = 0x89AB0u;
        if (!expect(timrman.dispatchImport(20u, cpu, 100u), "SetTimerHandler was not handled") ||
            !expect(cpu.gpr[2] == 0u, "SetTimerHandler failed"))
            return false;

        cpu = {};
        cpu.gpr[4] = timerId;
        cpu.gpr[5] = 1u;
        cpu.gpr[6] = 0u;
        cpu.gpr[7] = 1u;
        if (!expect(timrman.dispatchImport(22u, cpu, 100u), "SetupHardTimer was not handled") ||
            !expect(cpu.gpr[2] == 0u, "SetupHardTimer failed"))
            return false;

        cpu = {};
        cpu.gpr[4] = timerId;
        if (!expect(timrman.dispatchImport(23u, cpu, 100u), "StartHardTimer was not handled") ||
            !expect(cpu.gpr[2] == 0u, "StartHardTimer failed") ||
            !expect(timrman.nextEventCycle(1000u) == 200u, "timer compare was scheduled at the wrong cycle"))
            return false;

        RecordingExecutor executor;
        executor.observedTimers = &timrman;
        executor.callbackResult = 100u;
        timrman.serviceDue(199u, executor);
        if (!expect(executor.calls == 0u, "timer callback ran too early"))
            return false;
        timrman.serviceDue(200u, executor);
        return expect(executor.calls == 1u, "timer callback did not run") &&
               expect(executor.deadlineDuringCall == UINT64_MAX, "In-flight callback still had a deadline") &&
               expect(executor.lastAddress == 0x12340u, "timer called the wrong handler") &&
               expect(executor.lastArgument == 0x45670u, "timer passed the wrong common argument") &&
               expect(executor.lastGp == 0x89AB0u, "timer callback lost the registering module GP") &&
               expect(timrman.nextEventCycle(1000u) == 300u, "timer callback return did not rearm compare");
    }
}

int main()
{
    // Run both so that one failure does not hide the other group.
    const bool unalignedPairs = testUnalignedLoadPairs();
    const bool unalignedNeighbours = testUnalignedLoadNeighbours();
    if (!unalignedPairs || !unalignedNeighbours)
        return 1;
    if (!testLoadcoreRebootLibraryMode() || !testMechaConRegisters() || !testCdvdSpecialControl() || !testCdvdSearchFile() ||
        !testKernelIdleDeadline() || !testTimrmanDeadlines() || !testTimrmanPeriodicCallback() ||
        !testSifSoftwareRegisters() || !testSifGetOtherData())
        return 1;
    std::cout << "ps2xIOP import tests passed\n";
    return 0;
}
