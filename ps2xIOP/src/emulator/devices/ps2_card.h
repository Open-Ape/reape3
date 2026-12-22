#pragma once

#include "ps2x/iop/card_store.h"
#include "magic_gate.h"

#include <span>

namespace ps2x::iop::detail
{
    // A separate peripheral supplies validated responses. No session data goes to NAND.
    struct CardAuthenticator
    {
        virtual ~CardAuthenticator() = default;
        virtual void reset() noexcept = 0;
        virtual bool transfer(uint8_t selection, uint8_t phase, std::span<const uint8_t> input,
                              std::span<uint8_t> output) noexcept = 0;
    };

    class MagicGateCard final : public CardAuthenticator
    {
    public:
        void reset() noexcept override { *this = {}; }
        bool transfer(uint8_t selection, uint8_t phase, std::span<const uint8_t> input,
                      std::span<uint8_t> output) noexcept override;

    private:
        mg::Block m_iv{}, m_seed{}, m_nonce{};
        mg::Key m_key{};
        mg::Message m_message{};
        mg::Block m_block{};
    };

    class Ps2Card
    {
    public:
        enum class Status { Absent, Rejected, Fault, AuthUnavailable, Answered };
        struct Result
        {
            Status status;
            size_t clocks;
        };

        void mount(CardStore *store, CardAuthenticator *auth = nullptr) noexcept
        {
            if (m_auth)
                m_auth->reset();
            *this = {};
            m_store = store;
            m_auth = auth;
        }
        void cancel() noexcept { m_operation = Operation::Idle; }
        void reset() noexcept
        {
            const bool fault = m_fault;
            mount(m_store, m_auth);
            m_fault = fault;
        }
        Result exchange(std::span<const uint8_t> tx, std::span<uint8_t> rx) noexcept;

    private:
        Result handshake(std::span<const uint8_t> tx, std::span<uint8_t> rx) noexcept;
        CardAuthenticator *m_auth = nullptr;
        uint8_t m_selection = 0;
        uint8_t m_phase = 0;

        enum class Operation { Idle, Read, Write, Erase };
        Operation m_operation = Operation::Idle;
        std::optional<nand::BlockIndex> m_block;
        std::optional<nand::PageIndex> m_page;
        nand::Page m_buffer{};
        size_t m_cursor = 0;
        uint8_t m_terminator = 0x55;
        CardStore *m_store = nullptr;
        bool m_fault = false;
    };
}
