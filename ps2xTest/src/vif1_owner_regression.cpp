#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "../../ps2xRuntime/src/lib/ps2_vif1_deferred.h"

#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    namespace vif = ps2x::vif1defer;
    constexpr uint32_t kMain = 0x100100, kCallback = 0x100200;

    void require(bool ok, const char *why)
    {
        if (!ok)
            throw std::runtime_error(why);
    }

    void kick(PS2Memory &memory, R5900Context &cpu)
    {
        cpu.vu0_fbrst = 0x400;
        std::vector<uint8_t> mscal{0, 0, 0, 0x14};
        require(vif::tryDefer(memory, mscal), "deferred MSCAL");
        cpu.vu0_fbrst = 0;
    }

    // The same MSCAL with the D and T stops disabled: VU1 can report nothing.
    void kickPlain(PS2Memory &memory)
    {
        std::vector<uint8_t> mscal{0, 0, 0, 0x14};
        require(vif::tryDefer(memory, mscal), "deferred MSCAL");
    }

    struct Fixture
    {
        std::unique_ptr<PS2Runtime> runtime = std::make_unique<PS2Runtime>();
        PS2Memory &memory = runtime->memory();
        EeScheduler &ee = runtime->eeScheduler();

        Fixture()
        {
            require(memory.initialize() && runtime->syncCoreSubsystems(), "runtime initialization");
            R5900Context main{};
            main.pc = kMain;
            main.vu0_vpu_stat = 0x404;
            ee.bindMainContextForSyscall(main, memory.getRDRAM());
            // D-bit IADDIU followed by an ordinary E-bit pair. D must sample FBRST at submission.
            constexpr uint32_t program[] = {0x10010004, 0x100002ff, 0x10020006, 0x400002ff, 0, 0x2ff};
            std::memcpy(memory.getVU1Code(), program, sizeof(program));
        }

        void submit() { kick(memory, *ee.currentContext()); }

        void enter(GuestInvocation invocation = {})
        {
            try { ee.invokeCurrent(std::move(invocation)); }
            catch (const EeDispatcherTransfer &) {}
        }

        void switchToPeer(PS2Runtime::RecompiledFunction function)
        {
            runtime->registerFunction(kCallback, function);
            EeThreadCreateParams params{};
            params.entry = kCallback;
            params.priority = 8;
            params.stack = 0x120000;
            params.stackSize = 0x4000;
            int id = ee.createThread(params);
            require(id > 0 && ee.startThread(id, 0, *ee.currentContext(), false) == 0, "start peer");
            try { ee.sleepCurrent(); }
            catch (const EeDispatcherTransfer &) {}
            ee.run();
        }
    };

    void interruptRead()
    {
        Fixture f;
        f.runtime->registerFunction(kCallback, [](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            require(vif::g_pending, "independent interrupt entry serialized VIF1");
            require(rt->readVpuStat(cpu) == 0x402, "interrupt received the parent's D bit");
            require(!vif::g_pending, "CFC2 did not retire MSCAL");
            cpu->pc = 0;
        });
        f.runtime->registerFunction(kMain, [](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            kick(rt->memory(), *cpu);
            GuestInvocation irq{};
            irq.context.pc = kCallback;
            irq.context.vu0_vpu_stat = 0x402;
            irq.onComplete = [rt](const R5900Context &child, R5900Context &parent) {
                require(child.vu0_vpu_stat == 0x402 && parent.vu0_vpu_stat == 0x204, "wrong MSCAL owner");
                rt->requestStop();
            };
            rt->eeScheduler().queueInvocation(std::move(irq));
        });
        f.ee.run();
        require(f.ee.currentContext()->vu0_vpu_stat == 0x204, "interrupt did not complete");
    }

    void interruptReturn()
    {
        Fixture f;
        f.runtime->registerFunction(kMain, [](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            kick(rt->memory(), *cpu);
            cpu->pc = kCallback;
            rt->eeScheduler().queueInvocation({});
        });
        f.runtime->registerFunction(kCallback, [](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            require(vif::g_pending, "return from unrelated interrupt serialized VIF1");
            require(rt->readVpuStat(cpu) == 0x204, "lost parent D bit");
            rt->requestStop();
        });
        f.ee.run();
    }

    void sleepingInvocation()
    {
        Fixture f;
        f.enter();
        f.enter();
        f.submit();
        f.switchToPeer([](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            require(vif::g_pending, "thread switch serialized VIF1");
            require(rt->readVpuStat(cpu) == 0, "peer inherited VU1 status");
            const auto &owner = *rt->eeScheduler().thread(EeScheduler::kMainThreadId);
            require(owner.activeContext().vu0_vpu_stat == 0x200, "sleeping invocation lost its D bit");
            require(owner.invocations.front().context.vu0_vpu_stat == 0 && owner.context.vu0_vpu_stat == 0x404,
                    "D bit went to a caller");
            rt->requestStop();
        });
    }

    void inheritedContext()
    {
        Fixture f;
        auto *ram = f.memory.getRDRAM();
        f.runtime->registerFunction(kCallback, [](uint8_t *, R5900Context *, PS2Runtime *) {});
        f.runtime->setEeSyscallOverride(ram, 0x83, kCallback);
        f.submit();
        try { f.runtime->handleSyscall(ram, f.ee.currentContext(), 0x83); }
        catch (const EeDispatcherTransfer &) {}
        require(f.ee.currentContext()->pc == kCallback, "guest syscall was not dispatched");
        require(f.runtime->readVpuStat(f.ee.currentContext()) == 0x204, "copied stale VPU status into guest handler");
    }

    void terminateAndRestart()
    {
        Fixture f;
        f.enter();
        f.submit();
        f.switchToPeer([](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            auto &ee = rt->eeScheduler();
            constexpr int id = EeScheduler::kMainThreadId;
            require(vif::g_pending, "expected a sleeping issuer");
            uint32_t stack = 0;
            require(ee.terminateThread(id, stack, false) == 0, "terminate issuer");
            require(!vif::g_pending && ee.thread(id)->invocations.empty(), "job outlived issuer");
            require(ee.startThread(id, 0, *cpu, true) == 0, "restart issuer");
            require(rt->readVpuStat(&ee.thread(id)->context) == 0 && cpu->vu0_vpu_stat == 0,
                    "restarted thread or terminator inherited old D bit");
            rt->requestStop();
        });
    }

    void recycleInvocation()
    {
        Fixture f;
        f.enter();
        f.submit();
        f.ee.queueInvocation({});
        f.runtime->registerFunction(kMain, [](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            require(!vif::g_pending && cpu->vu0_vpu_stat == 0x404, "plain return lost the issuing frame");
            rt->requestStop();
        });
        f.ee.run();
        f.enter();
        f.submit();
        R5900Context fresh{};
        fresh.vu0_vpu_stat = 4;
        f.ee.reset(f.memory.getRDRAM(), fresh);
        require(!vif::g_pending, "reset reused the owner namespace with live work");
        f.ee.bindMainContextForSyscall(fresh, f.memory.getRDRAM());
        f.enter();
        require(f.runtime->readVpuStat(f.ee.currentContext()) == 0, "recycled invocation received old D bit");
        require(f.ee.currentThread()->context.vu0_vpu_stat == 4, "reset thread received old D bit");
    }

    void failedWorker()
    {
        Fixture f;
        f.memory.setVu1MscalCallback([](uint32_t, uint32_t, uint32_t) {
            throw std::runtime_error("failed MSCAL");
        });
        f.enter();
        f.submit();
        f.switchToPeer([](uint8_t *, R5900Context *cpu, PS2Runtime *rt) {
            require(vif::g_pending, "worker error surfaced before the read");
            bool caught = false;
            try { rt->readVpuStat(cpu); }
            catch (const std::runtime_error &e) { caught = std::string_view(e.what()) == "failed MSCAL"; }
            require(caught && !vif::g_pending && !vif::g_inFlight, "worker error not retired at EE read");
            require(rt->readVpuStat(cpu) == 0, "failed MSCAL wrote status or threw twice");
            rt->requestStop();
        });
    }

    void orderedWrites()
    {
        Fixture f;
        auto *cpu = f.ee.currentContext();
        f.submit();
        f.runtime->executeVU0Microprogram(f.memory.getRDRAM(), cpu, PS2_VU0_CODE_SIZE);
        require(f.runtime->readVpuStat(cpu) == 0, "late D bit overwrote a newer VPU reset");
    }

    // A job that cannot stop on D or T leaves VPU_STAT as it is, so reading or copying that register lets it run on.
    void settledStatus()
    {
        Fixture f;
        auto *cpu = f.ee.currentContext();
        cpu->vu0_vpu_stat = 0x004;
        kickPlain(f.memory);
        require(vif::g_pending && vif::g_jobVpuSettled, "plain MSCAL not settled");
        require(f.runtime->readVpuStat(cpu) == 0x004 && vif::g_pending, "CFC2 waited for a settled job");
        const R5900Context copy = f.ee.captureInvocationContext(*cpu);
        require(copy.vu0_vpu_stat == 0x004 && vif::g_pending, "context copy waited for a settled job");
        f.enter();
        require(vif::g_pending, "nested invocation waited for a settled job");
        f.memory.read32(PS2_VU1_DATA_BASE);
        require(!vif::g_pending && !vif::g_jobVpuSettled, "VU memory fence did not retire the settled job");
        require(f.ee.currentThread()->context.vu0_vpu_stat == 0x004 && f.runtime->readVpuStat(f.ee.currentContext()) == 0,
                "settled job changed VPU_STAT");
    }

    // Stale D/T status in the issuing context is cleared by any VU1 run: that job still fences.
    void staleStatus()
    {
        Fixture f;
        auto *cpu = f.ee.currentContext();
        kickPlain(f.memory);
        require(vif::g_pending && !vif::g_jobVpuSettled, "job that clears D/T status was settled");
        require(f.runtime->readVpuStat(cpu) == 0x004 && !vif::g_pending, "CFC2 did not retire the clearing job");
        f.submit();
        require(vif::g_pending && !vif::g_jobVpuSettled, "D-enabled job was settled");
        require(f.runtime->readVpuStat(cpu) == 0x204 && !vif::g_pending, "CFC2 did not retire the D stop");
    }

    void registerReads()
    {
        Fixture f;
        std::vector<uint8_t> markAndMask{0x34, 0x12, 0, 7, 0, 0x80, 0, 6};
        require(vif::tryDefer(f.memory, markAndMask), "deferred MARK");
        require(f.memory.read32(0x10003c30) == 0x1234, "MARK missing from register pass");
        require((f.memory.read32(0x10003020) & 2) != 0, "GIF_STAT missing M3P");
        const auto writes = f.memory.vifWriteCount();
        f.memory.write32(0x10003c30, 0x5678);
        require(f.memory.read32(0x10003c30) == 0x5678, "guest MARK lost");
        f.memory.read32(PS2_VU1_DATA_BASE);
        require(!vif::g_pending && f.memory.read32(0x10003c30) == 0x5678, "VU memory fence or MARK replay");
        require(f.memory.vifWriteCount() == writes + 1, "replay counted a second guest write");
        f.memory.setVu1MscalCallback([&](uint32_t, uint32_t, uint32_t) { f.memory.gs().csr.store(42); });
        f.submit();
        require(f.memory.readIORegister(0x12001000) == 42 && !vif::g_pending, "direct GS read overtook MSCAL");
    }
}

int main()
{
    int failures = 0;
    for (auto test : {interruptRead, interruptReturn, sleepingInvocation, terminateAndRestart, recycleInvocation,
                      failedWorker, inheritedContext, orderedWrites, registerReads, settledStatus, staleStatus})
    {
        try { test(); }
        catch (const std::exception &e)
        {
            std::cerr << e.what() << '\n';
            ++failures;
        }
    }
    if (!failures)
        std::cout << "VIF1 owner checks passed\n";
    return failures ? 1 : 0;
}
