#pragma once

#include "ps2x/iop/iop_types.h"

#include <cstddef>
#include <cstdint>
#include <array>
#include <deque>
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
        void onSifTransfer(const SifTransfer &transfer);
        [[nodiscard]] bool receiveCommand(const void *packet, size_t size);
        [[nodiscard]] bool hasPendingCommands() const noexcept { return !m_pendingCommands.empty(); }
        void dispatchPendingCommands(IopGuestExecutor &executor);
        void removeServersInRange(uint32_t base, uint32_t size);

        [[nodiscard]] bool hasServer(uint32_t sid) const noexcept;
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

        IopHost &m_host;
        IopMemory &m_memory;
        IopKernel &m_kernel;
        std::unordered_map<uint32_t, RpcServer> m_servers;
        std::unordered_map<uint32_t, LoopStack> m_loopStacks;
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
