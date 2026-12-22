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
    if (!testLoadcoreRebootLibraryMode() || !testMechaConRegisters() || !testCdvdSpecialControl() || !testCdvdSearchFile() ||
        !testKernelIdleDeadline() || !testTimrmanDeadlines() || !testTimrmanPeriodicCallback() ||
        !testSifSoftwareRegisters() || !testSifGetOtherData())
        return 1;
    std::cout << "ps2xIOP import tests passed\n";
    return 0;
}
