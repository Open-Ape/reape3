#pragma once

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/card_store.h"
#include "ps2x/iop/iop_types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop::detail
{
    class IopEmulator
    {
    public:
        explicit IopEmulator(IopHost &host);
        ~IopEmulator();

        IopEmulator(const IopEmulator &) = delete;
        IopEmulator &operator=(const IopEmulator &) = delete;

        void reset();
        void mountCard(unsigned slot, CardStore *store) noexcept;
        [[nodiscard]] ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize);
        [[nodiscard]] ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize);
        [[nodiscard]] bool stopModule(int32_t moduleId, int32_t *result);
        // True when the call only moved the clock: nothing ran, nothing was due and no sound was handed out.
        bool runEeCycles(uint64_t eeCycles) noexcept;
        // How many EE cycles runEeCycles() can take, in any number of calls, while nothing but the clock moves.
        [[nodiscard]] uint64_t quietEeCycles() const noexcept;
        void vblankStarted(uint64_t eePeriodCycles, uint64_t eeCyclesAgo) noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        [[nodiscard]] RpcResult handleRpcFromIopBuffer(const RpcRequest &request, uint32_t source);
        [[nodiscard]] bool startRpcFromIopBuffer(const RpcRequest &request, uint32_t source, const CallEndPacket &end);
        [[nodiscard]] bool startModuleIopBuffer(uint32_t address, const void *arguments, uint32_t argumentSize, GuestBuffer receive,
                                                const CallEndPacket &end);
        [[nodiscard]] bool hasRpcServer(uint32_t sid) const noexcept;
        [[nodiscard]] bool rpcRunning(uint32_t sid) const noexcept;
        void onSifTransfer(const SifTransfer &transfer);
        [[nodiscard]] bool receiveSifCommand(const void *packet, size_t size);

        [[nodiscard]] uint32_t allocateMemory(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] uint32_t allocateMemoryHigh(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] ModuleLoadResult loadModuleIopBuffer(uint32_t address, const void *arguments, uint32_t argumentSize);
        [[nodiscard]] bool freeMemory(uint32_t address);
        [[nodiscard]] bool readMemory(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeMemory(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroMemory(uint32_t address, size_t size);
        [[nodiscard]] bool isMemoryRange(uint32_t address, size_t size) const;

        [[nodiscard]] uint64_t cycles() const noexcept;
        [[nodiscard]] uint64_t instructions() const noexcept;
        [[nodiscard]] uint32_t loadedModuleCount() const noexcept;
        [[nodiscard]] uint32_t threadCount() const noexcept;
        // Diagnostics: one line per IOP thread (id, entry, pc, ra, sp, state, priority, wait, instructions run).
        [[nodiscard]] std::vector<std::string> threadReport() const;
        [[nodiscard]] uint32_t rpcServerCount() const noexcept;

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
