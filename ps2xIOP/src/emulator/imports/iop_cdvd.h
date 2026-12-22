#pragma once

#include <cstdint>
#include <cstddef>
#include <memory>
#include <optional>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopMemory;

    class IopCdvd
    {
    public:
        struct CompletionCallback
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
            uint32_t reason = 0u;
        };

        IopCdvd(IopHost &host, IopMemory &memory, IopKernel &kernel);
        ~IopCdvd();

        IopCdvd(const IopCdvd &) = delete;
        IopCdvd &operator=(const IopCdvd &) = delete;

        void reset() noexcept;

        static constexpr unsigned replyCapacity(uint32_t op) noexcept
        {
            return op == 8 ? 8 : op == 0x84 || op == 0x85 ? 13 : 1;
        }

        // The guest receives no length. Check it here before copying anything.
        static constexpr bool validReply(uint32_t op, uint8_t status, std::size_t size) noexcept
        {
            return size == (status == 0 ? replyCapacity(op) : 1u);
        }

        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] std::optional<CompletionCallback> takeCompletionCallback() noexcept;

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
