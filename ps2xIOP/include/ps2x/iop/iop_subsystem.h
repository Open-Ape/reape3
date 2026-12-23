#pragma once

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/card_store.h"
#include "ps2x/iop/iop_types.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop
{
    class IopSubsystem
    {
    public:
        explicit IopSubsystem(IopHost &host);
        ~IopSubsystem();

        IopSubsystem(const IopSubsystem &) = delete;
        IopSubsystem &operator=(const IopSubsystem &) = delete;
        IopSubsystem(IopSubsystem &&) noexcept;
        IopSubsystem &operator=(IopSubsystem &&) noexcept;

        void reset();
        // Development bridge. Keep a guest resident installed across IOP resets.
        bool setResident(std::vector<uint8_t> image);
        void mountCard(unsigned slot, CardStore *store) noexcept;

        [[nodiscard]] ModuleLoadResult loadModule(std::string_view path, const void *arguments = nullptr, uint32_t argumentSize = 0);
        [[nodiscard]] ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments = nullptr, uint32_t argumentSize = 0);
        [[nodiscard]] bool stopModule(int32_t moduleId, int32_t *result = nullptr);
        void runEeCycles(uint64_t eeCycles) noexcept;
        // How many EE cycles runEeCycles() can take, in any number of calls, while nothing but the clock moves.
        [[nodiscard]] uint64_t quietEeCycles() const noexcept;
        // The EE's vertical blank started `eeCyclesAgo` ago. The IOP gets the same signal.
        void vblankStarted(uint64_t eePeriodCycles, uint64_t eeCyclesAgo = 0u) noexcept;

        [[nodiscard]] RpcAbi selectRpcAbi(const RpcAbiRequest &request) const;
        [[nodiscard]] bool canBindRpc(uint32_t sid) const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        // Raw SIF DMA already staged these bytes in private IOP RAM.
        [[nodiscard]] RpcResult handleRpcFromIopBuffer(const RpcRequest &request, uint32_t source);
        [[nodiscard]] bool hasEmulatedRpcServer(uint32_t sid) const noexcept;
        // The same two calls as on the console: they only start here, and run while runEeCycles() lets time go on. When one has
        // ended, its result is written to `receive` in the EE's memory and `end` is sent to the EE. A call for a server that is
        // still busy waits for its turn. False: nothing was started and nothing will come.
        [[nodiscard]] bool startRpcFromIopBuffer(const RpcRequest &request, uint32_t source, const CallEndPacket &end);
        [[nodiscard]] bool startModuleIopBuffer(uint32_t address, const void *arguments, uint32_t argumentSize,
                                                GuestBuffer receive, const CallEndPacket &end);
        // A call started that way for this server has not ended yet.
        [[nodiscard]] bool rpcRunning(uint32_t sid) const noexcept;
        void onSifTransfer(const SifTransfer &transfer);
        [[nodiscard]] bool receiveSifCommand(const void *packet, size_t size);

        // Physical IOP RAM access shared by the emulator, SIF DMA, and HLE services. Addresses are IOP addresses.
        [[nodiscard]] uint32_t allocateMemory(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] uint32_t allocateMemoryHigh(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] ModuleLoadResult loadModuleIopBuffer(uint32_t address, const void *arguments=nullptr, uint32_t argumentSize=0u);
        [[nodiscard]] bool freeMemory(uint32_t address);
        [[nodiscard]] bool readMemory(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeMemory(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroMemory(uint32_t address, size_t size);
        [[nodiscard]] bool isMemoryRange(uint32_t address, size_t size) const;

        [[nodiscard]] DebugSnapshot debugSnapshot() const;
        // One line per IOP thread. Walks live kernel state: call only while the emulation thread is
        // stopped (e.g. the probe summary after the game thread joined), never from the UI thread.
        [[nodiscard]] std::vector<std::string> debugThreadReport() const;

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
