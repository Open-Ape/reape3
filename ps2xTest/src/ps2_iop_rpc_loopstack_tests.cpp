#include "MiniTest.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"
#include "../../ps2xIOP/src/emulator/core/iop_cpu.h"
#include "../../ps2xIOP/src/emulator/core/iop_kernel.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"
#include "../../ps2xIOP/src/emulator/services/iop_rpc.h"

#include <cstdint>
#include <optional>
#include <vector>

using ps2x::iop::RpcRequest;
using ps2x::iop::detail::IopCpuState;
using ps2x::iop::detail::IopGuestExecutor;
using ps2x::iop::detail::IopKernel;
using ps2x::iop::detail::IopMemory;
using ps2x::iop::detail::IopRpcBridge;

namespace
{
    // Records which stack each RPC handler was asked to run on.
    struct RecordingExecutor final : IopGuestExecutor
    {
        std::vector<uint32_t> stacks;
        bool fail = false;

        uint32_t executeGuestFunction(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override { return 0u; }
        std::optional<uint32_t> executeRpcFunction(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                                   uint32_t borrowedStackTop) override
        {
            stacks.push_back(borrowedStackTop);
            if (fail)
                return std::nullopt;
            return 0u;
        }
    };

    // Creates the call thread the way the emulator does and records the priority it was given.
    struct PriorityExecutor final : IopGuestExecutor
    {
        IopKernel &kernel;
        std::vector<uint32_t> priorities;
        explicit PriorityExecutor(IopKernel &k) : kernel(k) {}

        uint32_t executeGuestFunction(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override { return 0u; }
        std::optional<uint32_t> executeRpcFunction(uint32_t function, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3,
                                                   uint32_t gp, uint32_t borrowedStackTop) override
        {
            const int id = kernel.createRpcCallThread(function, gp, a0, a1, a2, a3, borrowedStackTop);
            const auto *thread = kernel.findThread(id);
            priorities.push_back(thread ? thread->priority : 0u);
            if (id != 0)
                kernel.releaseModuleStartThread(id);
            return 0u;
        }
    };

    constexpr uint32_t kServerData = 0x10200u;
    constexpr uint32_t kFunction = 0x10300u;
    constexpr uint32_t kBuffer = 0x10400u;
    constexpr uint32_t kQueueData = 0x10600u;

    void registerServer(IopRpcBridge &rpc, IopMemory &memory, uint32_t sid, uint32_t queue, uint32_t serverData)
    {
        IopCpuState cpu{};
        const uint32_t sp = 0x18000u;
        cpu.gpr[4] = serverData;
        cpu.gpr[5] = sid;
        cpu.gpr[6] = kFunction;
        cpu.gpr[7] = kBuffer;
        cpu.gpr[29] = sp;
        memory.write32(sp + 16u, 0u);    // callback
        memory.write32(sp + 20u, 0u);    // callback buffer
        memory.write32(sp + 24u, queue); // queue data
        (void)rpc.dispatchSifCmdImport(17, cpu);
    }

    struct ParkedServer
    {
        int thread = 0;
        uint32_t expectedTop = 0;
    };

    // Create a real server thread (heap stack), run it, and park it in sceSifRpcLoop like an IRX would.
    ParkedServer parkServerThread(IopKernel &kernel, IopMemory &memory, IopRpcBridge &rpc, uint32_t queue)
    {
        constexpr uint32_t kDescriptor = 0x17000u;
        memory.write32(kDescriptor + 0u, 0x02000000u); // attr
        memory.write32(kDescriptor + 4u, 0u);          // option
        memory.write32(kDescriptor + 8u, kFunction);   // entry
        memory.write32(kDescriptor + 12u, 0x1000u);    // stack size
        memory.write32(kDescriptor + 16u, 0x20u);      // priority
        IopCpuState cpu{};
        cpu.gpr[4] = kDescriptor;
        (void)kernel.dispatchThreadImport(4, cpu, 0u); // CreateThread
        const int id = static_cast<int>(cpu.gpr[2]);
        cpu.gpr[4] = static_cast<uint32_t>(id);
        cpu.gpr[5] = 0u;
        (void)kernel.dispatchThreadImport(6, cpu, 0u); // StartThread
        ps2x::iop::detail::IopThread *thread = kernel.beginNextReady(0u);
        if (!thread || thread->id != id)
            return {};
        IopCpuState loop{};
        loop.gpr[4] = queue;
        loop.gpr[29] = thread->cpu.gpr[29] - 0x100u;
        (void)rpc.dispatchSifCmdImport(22, loop); // sceSifRpcLoop: records the stack, thread sleeps
        const uint32_t top = ((thread->cpu.gpr[29] - 0x100u) & ~15u) - 0x40u;
        kernel.endTimeslice(*thread, 0x1FFFFF00u);
        return {id, top};
    }

    RpcRequest request(uint32_t sid)
    {
        RpcRequest r{};
        r.sid = sid;
        r.function = 1u;
        return r;
    }
}

void register_ps2_iop_rpc_loopstack_tests()
{
    MiniTest::Case("IOPRpcLoopStack", [](TestCase &tc)
    {
        tc.Run("RPC handlers run on the stack of the server thread parked in sceSifRpcLoop", [](TestCase &t)
        {
            iop_test::Host host;
            IopMemory memory;
            IopKernel kernel(memory);
            IopRpcBridge rpc(host, memory, kernel);
            rpc.reset();
            RecordingExecutor executor;

            constexpr uint32_t kSid = 0x12345678u;
            registerServer(rpc, memory, kSid, kQueueData, kServerData);

            // Before the server enters its loop there is no stack to borrow: the old heap path is used.
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), 0u, "no borrowed stack before sceSifRpcLoop");

            const ParkedServer parked = parkServerThread(kernel, memory, rpc, kQueueData);
            t.IsTrue(parked.thread != 0, "server thread created and parked");
            const uint32_t expectedTop = parked.expectedTop;

            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), expectedTop, "handler borrows the free stack below the parked server's sp");
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), expectedTop, "the stack is free again after a call completes");

            // A call that does not finish keeps the region: its thread still owns it.
            executor.fail = true;
            const auto failed = rpc.handleRpc(request(kSid), executor);
            t.IsTrue(failed.handled, "an unfinished native call is still reported as handled (no HLE fallback)");
            t.Equals(executor.stacks.back(), expectedTop, "the unfinished call ran on the borrowed stack");
            executor.fail = false;
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), 0u, "after an unfinished call the next call falls back instead of sharing");

            // A different server with its own queue that never looped is unaffected.
            constexpr uint32_t kOtherSid = 0x0BADF00Du;
            registerServer(rpc, memory, kOtherSid, kQueueData + 0x40u, kServerData + 0x40u);
            (void)rpc.handleRpc(request(kOtherSid), executor);
            t.Equals(executor.stacks.back(), 0u, "a server that never entered sceSifRpcLoop gets no borrowed stack");

            rpc.reset();
            registerServer(rpc, memory, kSid, kQueueData, kServerData);
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), 0u, "reset forgets parked server stacks");
        });

        tc.Run("a parked stack is not borrowed once its owner thread is gone or awake", [](TestCase &t)
        {
            iop_test::Host host;
            IopMemory memory;
            IopKernel kernel(memory);
            IopRpcBridge rpc(host, memory, kernel);
            rpc.reset();
            RecordingExecutor executor;
            constexpr uint32_t kSid = 0x2468ACE0u;
            registerServer(rpc, memory, kSid, kQueueData, kServerData);
            const ParkedServer parked = parkServerThread(kernel, memory, rpc, kQueueData);
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), parked.expectedTop, "borrowed while the owner sleeps in its loop");

            IopCpuState cpu{};
            cpu.gpr[4] = static_cast<uint32_t>(parked.thread);
            (void)kernel.dispatchThreadImport(5, cpu, 0u); // DeleteThread on a sleeping thread
            t.Equals(static_cast<int32_t>(cpu.gpr[2]), -414, "DeleteThread refuses a thread that is not dormant");

            cpu.gpr[4] = static_cast<uint32_t>(parked.thread);
            (void)kernel.dispatchThreadImport(11, cpu, 0u); // TerminateThread -> dormant
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), 0u, "not borrowed once the owner no longer sleeps in its loop");

            cpu.gpr[4] = static_cast<uint32_t>(parked.thread);
            (void)kernel.dispatchThreadImport(5, cpu, 0u); // DeleteThread frees the stack
            t.Equals(cpu.gpr[2], 0u, "a dormant thread can be deleted");
            const uint32_t reused = memory.allocate(0x1000u, 16u);
            t.IsTrue(reused != 0u, "the freed stack block is reused by the heap");
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.stacks.back(), 0u, "a freed (and reused) stack is never borrowed");
        });

        tc.Run("an RPC handler runs at the priority of the server thread parked in sceSifRpcLoop", [](TestCase &t)
        {
            // sifman runs a handler on the server thread itself, so the handler has that thread's priority.
            // A driver's lower-priority worker threads must not pre-empt it.
            iop_test::Host host;
            IopMemory memory;
            IopKernel kernel(memory);
            IopRpcBridge rpc(host, memory, kernel);
            rpc.reset();
            const uint32_t code[2] = {0x03E00008u, 0u}; // jr ra; nop
            t.IsTrue(memory.writeRam(kFunction, code, sizeof(code)), "stage handler code");
            PriorityExecutor executor(kernel);
            constexpr uint32_t kSid = 0x13579BDFu;
            registerServer(rpc, memory, kSid, kQueueData, kServerData);

            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.priorities.back(), 0x28u, "no parked server thread: the default call priority");

            const ParkedServer parked = parkServerThread(kernel, memory, rpc, kQueueData); // created with priority 0x20
            t.IsTrue(parked.thread != 0, "server thread created and parked");
            (void)rpc.handleRpc(request(kSid), executor);
            t.Equals(executor.priorities.back(), 0x20u, "the call thread takes the parked server thread's priority");

            const int unrelated = kernel.createRpcCallThread(kFunction, 0u, 0u, 0u, 0u, 0u, 0u);
            const auto *thread = kernel.findThread(unrelated);
            t.Equals(thread ? thread->priority : 0u, 0x28u, "the priority does not leak into a later, unrelated call thread");
        });

        tc.Run("An RPC call thread on a borrowed stack never frees it", [](TestCase &t)
        {
            IopMemory memory;
            IopKernel kernel(memory);
            const uint32_t code[2] = {0x03E00008u, 0u}; // jr ra; nop
            t.IsTrue(memory.writeRam(kFunction, code, sizeof(code)), "stage handler code");
            const uint32_t freeBefore = memory.maxFreeMemory();
            const int id = kernel.createRpcCallThread(kFunction, 0x1234u, 1u, 2u, 3u, 4u, 0x1BEF0u);
            t.IsTrue(id != 0, "call thread created without any heap allocation");
            const auto *thread = kernel.findThread(id);
            t.IsTrue(thread != nullptr, "thread is registered");
            if (thread)
            {
                t.Equals(thread->cpu.gpr[29], 0x1BEF0u - 32u, "sp starts just below the borrowed top");
                t.Equals(thread->stackBase, 0u, "the borrowed stack is not recorded as owned");
                t.Equals(thread->cpu.gpr[6], 3u, "a2 passed through");
                t.Equals(thread->cpu.gpr[7], 4u, "a3 passed through");
            }
            t.Equals(memory.maxFreeMemory(), freeBefore, "no heap was used");
            kernel.releaseModuleStartThread(id);
            t.Equals(memory.maxFreeMemory(), freeBefore, "release did not free anything");
            t.IsTrue(kernel.findThread(id) == nullptr, "thread removed");
        });
    });
}
