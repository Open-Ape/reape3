#pragma once

#include "ps2x/iop/iop_types.h"

#include <cstddef>
#include <cstdint>
#include <array>
#include <deque>
#include <functional>
#include <optional>
#include <vector>
#include <unordered_map>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopMemory;

    class IopGuestExecutor
    {
    public:
        virtual ~IopGuestExecutor() = default;

        [[nodiscard]] virtual uint32_t executeGuestFunction(uint32_t address,
                                                            uint32_t a0,
                                                            uint32_t a1,
                                                            uint32_t a2,
                                                            uint32_t a3,
                                                            uint32_t gp) = 0;
        [[nodiscard]] virtual uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                                      uint32_t a0,
                                                                      uint32_t a1,
                                                                      uint32_t a2,
                                                                      uint32_t a3,
                                                                      uint32_t gp,
                                                                      uint32_t instructionBudget)
        {
            return executeGuestFunction(address, a0, a1, a2, a3, gp);
        }
        // RPC handlers are thread work, unlike interrupt/completion callbacks.
        // borrowedStackTop != 0 runs the handler on that stack (the sleeping server thread's,
        // as sifman does on hardware) instead of allocating one from the IOP heap.
        [[nodiscard]] virtual std::optional<uint32_t> executeRpcFunction(uint32_t address,
            uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t gp, uint32_t borrowedStackTop = 0u)
        {
            (void)borrowedStackTop;
            return executeGuestFunction(address, a0, a1, a2, a3, gp);
        }
        // Starts such a handler and returns at once; it runs while the IOP's clock goes on. `ended` gets what it returned, or
        // nothing if it ended without returning. False: it could not be started, and `ended` is not called.
        [[nodiscard]] virtual bool startRpcFunction(uint32_t address, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t gp,
                                                    uint32_t borrowedStackTop, std::function<void(std::optional<uint32_t>)> ended)
        {
            (void)address, (void)a0, (void)a1, (void)a2, (void)a3, (void)gp, (void)borrowedStackTop, (void)ended;
            return false;
        }
    };

    class IopRpcBridge
    {
    public:
        IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept;

        void reset();
        [[nodiscard]] bool dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor *executor=nullptr);
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request, IopGuestExecutor &executor);
        [[nodiscard]] RpcResult handleRpcFromIopBuffer(const RpcRequest &request, uint32_t source, IopGuestExecutor &executor);
        // A call as on the console: the arguments are in the server's buffer from now on, the server's thread takes the call when
        // it is free, and the EE gets the result and `end` when the handler has returned.
        [[nodiscard]] bool startRpc(const RpcRequest &request, uint32_t source, const CallEndPacket &end, IopGuestExecutor &executor);
        void sendEnd(const CallEndPacket &end);
        void onSifTransfer(const SifTransfer &transfer);
        [[nodiscard]] bool receiveCommand(const void *packet, size_t size);
        [[nodiscard]] bool hasPendingCommands() const noexcept { return !m_pendingCommands.empty(); }
        void dispatchPendingCommands(IopGuestExecutor &executor);
        void removeServersInRange(uint32_t base, uint32_t size);

        [[nodiscard]] bool hasServer(uint32_t sid) const noexcept;
        [[nodiscard]] bool callRunning(uint32_t sid) const noexcept;
        [[nodiscard]] size_t serverCount() const noexcept { return m_servers.size(); }

    private:
        [[nodiscard]] RpcResult handleRpcImpl(const RpcRequest &request, IopGuestExecutor &executor, const uint32_t *iopSource);
        struct RpcServer
        {
            uint32_t sid = 0;
            uint32_t serverData = 0;
            uint32_t function = 0;
            uint32_t gp = 0;
            uint32_t buffer = 0;
            uint32_t callback = 0;
            uint32_t callbackBuffer = 0;
            uint32_t queue = 0;
        };
        // Stack of a server thread parked in sceSifRpcLoop, keyed by its queue-data address.
        // While the thread sleeps, everything below its sp is free, so RPC handlers run there
        // (sifman runs them on the server thread itself). `busy` covers a call that did not
        // finish: its thread still owns the region until reset.
        struct LoopStack
        {
            uint32_t top = 0;
            bool busy = false;
            int owner = 0; // thread parked in sceSifRpcLoop; the region is valid only while it still sleeps there
        };
        // One thread serves a queue, one call after the other.
        struct StartedCall
        {
            uint64_t id = 0;
            RpcServer server;
            RpcRequest request;
            CallEndPacket end{};
            bool running = false;
        };
        [[nodiscard]] bool takeArguments(const RpcServer &server, uint32_t source, uint32_t size);
        [[nodiscard]] uint32_t borrowLoopStack(const RpcServer &server, uint32_t &priority);
        void returnLoopStack(const RpcServer &server);
        void sendResult(uint32_t source, GuestBuffer receive);
        void startNextCalls(IopGuestExecutor &executor);
        void callEnded(uint64_t id, std::optional<uint32_t> returned, IopGuestExecutor &executor);

        IopHost &m_host;
        IopMemory &m_memory;
        IopKernel &m_kernel;
        std::unordered_map<uint32_t, RpcServer> m_servers;
        std::unordered_map<uint32_t, LoopStack> m_loopStacks;
        std::deque<StartedCall> m_calls;
        uint64_t m_nextCall = 0u;
        std::array<uint32_t, 32> m_sregs{};
        struct CmdHandler
        {
            uint32_t function, argument, gp, installer;
            uint64_t registration;
        };
        struct PendingCommand
        {
            uint32_t command;
            uint64_t registration;
            std::vector<uint8_t> packet;
        };
        uint64_t m_registration = 0;
        std::unordered_map<uint32_t, CmdHandler> m_cmdHandlers;
        std::deque<PendingCommand> m_pendingCommands;
        uint32_t m_commandPacket=0u;
        uint32_t m_userTable=0u, m_systemTable=0u;
        uint32_t m_userCount=32u, m_systemCount=32u;
        uint32_t m_nextDmaId = 1u;
        std::array<uint32_t, 2> m_dmaTraceLines{};
        bool m_sifInitialized = false;
    };
}
