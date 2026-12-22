#include "ps2_card.h"

#include <algorithm>

namespace ps2x::iop::detail
{
    static uint8_t checksum(std::span<const uint8_t> data) noexcept
    {
        uint8_t value = 0;
        for (auto byte : data)
            value ^= byte;
        return value;
    }

    bool MagicGateCard::transfer(uint8_t selection, uint8_t phase, std::span<const uint8_t> input,
                                 std::span<uint8_t> output) noexcept
    {
        // SECRMAN reverses individual 8-byte words on the SIO2 wire.
        switch (phase)
        {
        case 0:
            return selection == 1 && mg::random(m_iv) && mg::random(m_seed) && mg::random(m_nonce) &&
                   mg::derive(m_iv, m_seed, m_key);
        case 1:
        case 2:
        case 4:
            std::ranges::reverse_copy(phase == 1 ? m_iv : phase == 2 ? m_seed : m_nonce, output.begin());
            break;
        case 6:
        case 7:
            std::ranges::reverse_copy(input, m_message.begin() + (phase == 6 ? 16 : 8));
            break;
        case 0x0B:
        {
            std::ranges::reverse_copy(input, m_message.begin());
            if (!mg::decrypt(m_key, m_message) ||
                !std::ranges::equal(m_nonce, std::span(m_message).subspan<8, 8>()) ||
                !std::ranges::equal(m_iv, std::span(m_message).last<8>()))
                return false;
            mg::Block session{};
            if (!mg::random(session))
                return false;
            std::copy_n(m_message.begin(), 8, m_message.begin() + 8);
            std::ranges::copy(m_nonce, m_message.begin());
            std::ranges::copy(session, m_message.begin() + 16);
            return mg::encrypt(m_key, m_message);
        }
        case 0x0F:
        case 0x11:
        case 0x13:
            std::ranges::reverse_copy(std::span(m_message).subspan((phase - 0x0F) * 4, 8), output.begin());
            break;
        // Reliquary and sd2psXtd model F1/F2 as a block buffer. No KELF
        // wrapping or retail storage key is available in the virtual card.
        case 0x41:
        case 0x51:
            std::ranges::copy(input, m_block.begin());
            break;
        case 0x43:
        case 0x53:
            std::ranges::copy(m_block, output.begin());
            break;
        }
        return true;
    }

    // F0 runs once through phase 0x14. Then either block command may start,
    // but its remaining phases must use that same command.
    static constexpr uint8_t authenticated = 0x15;
    enum class Frame { Invalid, Control, Read, Write };

    static Frame authFrame(uint8_t op, uint8_t phase, uint8_t expected) noexcept
    {
        if (op == 0xF0)
        {
            if (phase >= authenticated || phase != expected)
                return Frame::Invalid;
            switch (phase)
            {
            case 1: case 2: case 4: case 0x0F: case 0x11: case 0x13:
                return Frame::Read;
            case 6: case 7: case 0x0B:
                return Frame::Write;
            default:
                return Frame::Control;
            }
        }
        constexpr Frame block[]{Frame::Control, Frame::Write, Frame::Control, Frame::Read};
        const uint8_t start = op == 0xF1 ? 0x40 : 0x50;
        if (phase < start || phase >= start + 4 || phase != (expected == authenticated ? start : expected))
            return Frame::Invalid;
        return block[phase - start];
    }

    Ps2Card::Result Ps2Card::handshake(std::span<const uint8_t> tx, std::span<uint8_t> rx) noexcept
    {
        const auto fail = [&](Status status) -> Result {
            if (m_auth)
                m_auth->reset();
            m_phase = 0;
            return {status, 0};
        };
        if (tx[1] == 0xF3 || tx[1] == 0xF7)
        {
            if (tx.size() != 5)
                return fail(Status::Rejected);
            if (m_auth)
                m_auth->reset();
            m_selection = tx[1] == 0xF7 ? tx[2] : 0;
            if (tx[1] == 0xF3)
                m_terminator = 0x55;
            m_phase = 0;
        }
        else
        {
            if (tx.size() < 3)
                return fail(Status::Rejected);
            const uint8_t phase = tx[2];
            const auto frame = authFrame(tx[1], phase, m_phase);
            if (frame == Frame::Invalid || tx.size() != (frame == Frame::Control ? 5u : 14u))
                return fail(Status::Rejected);
            const auto input = tx.subspan(3, frame == Frame::Write ? 8 : 0);
            if (!input.empty() && checksum(input) != tx[11])
                return fail(Status::Rejected);
            const bool read = frame == Frame::Read;
            std::array<uint8_t, 8> output{};
            if (!m_auth && m_phase != 0)
                return fail(Status::AuthUnavailable);
            if (m_auth && !m_auth->transfer(m_selection, phase, input, std::span(output).first(read ? 8 : 0)))
                return fail(Status::Rejected);
            m_phase = tx[1] != 0xF0 && read ? authenticated : static_cast<uint8_t>(phase + 1);
            if (read)
            {
                std::ranges::fill(rx.first(3), uint8_t{0});
                rx[3] = 0x2B;
                std::ranges::copy(output, rx.begin() + 4);
                rx[12] = checksum(output);
                rx[13] = m_terminator;
                return {Status::Answered, rx.size()};
            }
        }
        std::ranges::fill(rx, uint8_t{0});
        rx[rx.size() - 2] = 0x2B;
        rx.back() = m_terminator;
        return {Status::Answered, rx.size()};
    }

    Ps2Card::Result Ps2Card::exchange(std::span<const uint8_t> tx, std::span<uint8_t> rx) noexcept
    {
        std::ranges::fill(rx, uint8_t{0xFF});
        if (!m_store || m_fault)
            return {Status::Absent, 0};
        const auto reject = [&](Status status = Status::Rejected) -> Result {
            m_operation = Operation::Idle;
            m_fault = status == Status::Fault;
            return {status, 0};
        };
        if (tx.size() < 2 || tx.size() != rx.size() || tx[0] != 0x81)
            return reject();

        const auto acknowledge = [&]() -> Result {
            std::ranges::fill(rx, uint8_t{0});
            rx[rx.size() - 2] = 0x2B;
            rx.back() = m_terminator;
            return {Status::Answered, rx.size()};
        };
        switch (tx[1])
        {
        case 0xF3:
        case 0xF7:
        case 0xF0:
        case 0xF1:
        case 0xF2:
            m_operation = Operation::Idle;
            return handshake(tx, rx);
        case 0x12:
        case 0x11:
            if (tx.size() == 4)
                return acknowledge();
            break;
        case 0x82:
            if (tx.size() != 4 || m_operation != Operation::Erase)
                break;
            m_operation = Operation::Idle;
            if (m_store->eraseBlock(*m_block) != CardStore::Error::None)
                return reject(Status::Fault);
            return acknowledge();
        case 0x21:
        case 0x22:
        case 0x23:
        {
            if (tx.size() != 9 || checksum(tx.subspan(2, 4)) != tx[6])
                break;
            const uint32_t address = tx[2] | (uint32_t{tx[3]} << 8) |
                (uint32_t{tx[4]} << 16) | (uint32_t{tx[5]} << 24);
            const auto page = nand::PageIndex::from(address);
            if (!page)
                break;
            if (tx[1] == 0x21)
            {
                if (address % nand::pagesPerBlock)
                    break;
                m_block = nand::BlockIndex::from(address / nand::pagesPerBlock);
                m_operation = Operation::Erase;
                return acknowledge();
            }
            if (m_store->readPage(*page, m_buffer) != CardStore::Error::None)
                return reject(Status::Fault);
            m_page = page;
            m_operation = tx[1] == 0x22 ? Operation::Write : Operation::Read;
            m_cursor = 0;
            return acknowledge();
        }
        case 0x42:
        case 0x43:
        {
            if (tx.size() < 7 || tx.size() != size_t{tx[2]} + 6 || tx[2] > 128 ||
                tx[2] > m_buffer.size() - m_cursor ||
                m_operation != (tx[1] == 0x42 ? Operation::Write : Operation::Read))
                break;
            const auto data = std::span(m_buffer).subspan(m_cursor, tx[2]);
            if (m_operation == Operation::Write)
            {
                const auto payload = tx.subspan(3, data.size());
                if (checksum(payload) != tx[3 + data.size()])
                    break;
                for (size_t i = 0; i < data.size(); ++i)
                    data[i] &= payload[i];
                std::ranges::fill(rx, uint8_t{0});
                rx[4 + data.size()] = tx[3 + data.size()];
            }
            else
            {
                std::ranges::fill(rx.first(3), uint8_t{0});
                std::ranges::copy(data, rx.begin() + 4);
                rx[4 + data.size()] = checksum(data);
            }
            rx[3] = 0x2B;
            rx.back() = m_terminator;
            m_cursor += data.size();
            return {Status::Answered, rx.size()};
        }
        case 0x81:
            if (tx.size() != 4 || !m_cursor || (m_operation != Operation::Read && m_operation != Operation::Write))
                break;
            if (m_operation == Operation::Write && m_store->programPage(*m_page, m_buffer) != CardStore::Error::None)
                return reject(Status::Fault);
            m_operation = Operation::Idle;
            return acknowledge();
        case 0x26:
            if (tx.size() != 13)
                break;
            rx[0] = rx[1] = 0;
            rx[2] = 0x2B;
            rx[3] = nand::dataSize & 0xFF;
            rx[4] = nand::dataSize >> 8;
            rx[5] = nand::pagesPerBlock;
            rx[6] = 0;
            for (unsigned i = 0; i < 4; ++i)
                rx[7 + i] = static_cast<uint8_t>(nand::pageCount >> (8 * i));
            rx[11] = checksum(rx.subspan(3, 8));
            rx[12] = m_terminator;
            return {Status::Answered, rx.size()};
        case 0x27:
        case 0x28:
        case 0xBF:
            if (tx.size() != 5)
                break;
            if (tx[1] == 0x27)
                m_terminator = tx[2];
            if (tx[1] != 0x28)
                return acknowledge();
            rx[0] = rx[1] = 0;
            rx[2] = 0x2B;
            rx[3] = rx[4] = m_terminator;
            return {Status::Answered, rx.size()};
        }
        return reject();
    }
}
