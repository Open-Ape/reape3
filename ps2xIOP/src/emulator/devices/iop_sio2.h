// Adapted from TaylorNAlbarnaz/PS2Recomp ac9efa070638ad3b3accd284de6f898d5ab271d1.
// GPL-3.0; see the repository LICENSE.
#pragma once

#include "iop_dualshock2.h"
#include "ps2_card.h"

#include <array>
#include <cstdint>
#include <span>
#include <optional>


namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    class IopMemory;

    class IopSio2
    {
    public:
        static constexpr uint32_t kBase = 0x1F808200u;
        static constexpr uint32_t kEnd = 0x1F808284u;
        static constexpr int kIrq = 17;
        static constexpr uint32_t kDmaIn = 11u;
        static constexpr uint32_t kDmaOut = 12u;
        static constexpr uint32_t kPadPorts = 2u;

        struct Completion
        {
            uint64_t generation = 0;
            uint64_t delayCycles = 0u;
        };

        struct Stats
        {
            uint64_t transfers = 0u;
            uint64_t cardCommands = 0;
            uint64_t completedPageOperations = 0;
            uint64_t padCommands = 0u;
            uint64_t unansweredCommands = 0u;
        };

        IopSio2(IopHost &host, IopMemory &memory) noexcept;

        void reset();
        uint32_t complete(uint64_t generation);
        // The session owns the store and detaches it before closing the lease.
        void mount(unsigned slot, CardStore *store) noexcept
        {
            mount(slot, store, store && slot < m_auth.size() ? &m_auth[slot] : nullptr);
        }
        void mount(unsigned slot, CardStore *store, CardAuthenticator *auth) noexcept
        {
            if (slot < m_cards.size())
            {
                if (m_busy)
                    m_cancelled = true;
                m_cards[slot].mount(store, auth);
            }
        }

        [[nodiscard]] static bool owns(uint32_t physicalAddress) noexcept
        {
            return physicalAddress >= kBase && physicalAddress < kEnd;
        }

        [[nodiscard]] uint32_t read32(uint32_t physicalAddress);
        void write32(uint32_t physicalAddress, uint32_t value);

        bool dmaRequest(uint32_t channel, uint32_t address, uint32_t blockWords, uint32_t blockCount, uint32_t direction);
        bool dmaTransfer(uint32_t channel);
        static bool ownsChannel(uint32_t address) noexcept
        {
            return address >= 0x1F801540 && address < 0x1F801560 && (address & 15) <= 8;
        }
        uint32_t readChannel(uint32_t address) const noexcept;
        void writeChannel(uint32_t address, uint32_t value);

        [[nodiscard]] std::optional<Completion> takeCompletion() noexcept;
        [[nodiscard]] const Stats &stats() const noexcept { return m_stats; }
        [[nodiscard]] const VirtualDualShock2 &pad(uint32_t port) const noexcept { return m_pads[port]; }

    private:
        struct DmaRequest
        {
            uint32_t address = 0u;
            uint32_t bytes = 0u;
            uint32_t blockBytes = 0u;
            uint32_t bcr = 0;
            uint32_t chcr = 0;
            bool armed = false;
            bool invalid = false;
            void retire(bool completed) noexcept;
        };

        void startTransfer();
        bool runCommand(uint32_t port, std::span<const uint8_t> input, std::span<uint8_t> output);

        IopHost &m_host;
        IopMemory &m_memory;
        std::array<uint32_t, 16> m_send3{};
        std::array<uint32_t, 8> m_portControl{};
        uint32_t m_control = 0u;
        uint32_t m_recv1 = 0u;
        uint32_t m_recv2 = 0u;
        uint32_t m_recv3 = 0u;
        uint32_t m_reg278 = 0u;
        uint32_t m_reg27C = 0u;
        uint32_t m_interruptStatus = 0u;
        static constexpr size_t capacity = 16 * 511;
        std::array<uint8_t, capacity> m_fifoIn{}, m_fifoOut{};
        size_t m_inSize = 0, m_outSize = 0, m_outIndex = 0;
        DmaRequest m_dmaIn;
        DmaRequest m_dmaOut;
        std::array<MagicGateCard, 2> m_auth{};
        std::array<Ps2Card, 2> m_cards{};
        std::array<VirtualDualShock2, kPadPorts> m_pads{};
        std::array<uint8_t, kPadPorts> m_smallMotor{};
        std::array<uint8_t, kPadPorts> m_largeMotor{};
        std::array<uint8_t, kPadPorts> m_reportedMode{};
        uint64_t m_generation = 0;
        bool m_busy = false;
        bool m_cancelled = false;
        std::optional<Completion> m_completion;
        Stats m_stats;
        uint32_t m_traceLines = 0u;
        uint32_t m_traceChanges = 0u;
        std::array<uint64_t, 4> m_traceSignatures{};
    };
}
