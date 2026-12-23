#include "mechacon.h"
#include "../../iop_external.h"
#include "ps2x/iop/guest_clock.h"

#include <algorithm>
#include <ctime>

namespace ps2x::iop::detail
{
    uint8_t MechaCon::read(uint32_t address) noexcept
    {
        if (address == command)
            return m_command;
        if (address == status)
            return m_offset == m_length ? empty : 0;
        return m_offset < m_length ? m_out[m_offset++] : 0;
    }

    void MechaCon::write(uint32_t address, uint8_t value) noexcept
    {
        if (address == status)
        {
            if (m_count < capacity)
                m_in[m_count++] = value;
            else
                m_count = capacity + 1;
        }
        if (address != command)
            return;

        m_command = value;
        m_offset = 0;
        m_length = 1;
        const bool ok = m_count <= capacity && execute(std::span(m_in).first(m_count));
        if (!ok)
            m_session = {};
        m_out[0] = ok ? 0 : 0x80;
        m_count = 0;
    }

    bool MechaCon::execute(std::span<const uint8_t> args) noexcept
    {
        if (cancelsPowerOff(m_command, args.size()))
            return true;
        auto &s = m_session;
        switch (m_command)
        {
        case 0x08: // ReadClock, in Japan Standard Time like the EE clock.
        {
            if (!args.empty())
                return false;
            const std::time_t now = std::time(nullptr) + 9 * 60 * 60;
            std::tm t{};
#ifdef _WIN32
            const bool ok = gmtime_s(&t, &now) == 0;
#else
            const bool ok = gmtime_r(&now, &t) != nullptr;
#endif
            const auto bcd = [](int n) { return static_cast<uint8_t>(n / 10 * 16 + n % 10); };
            m_out = {0, bcd(t.tm_sec), bcd(t.tm_min), bcd(t.tm_hour), 0,
                     bcd(t.tm_mday), bcd(t.tm_mon + 1), bcd((t.tm_year + 1900) % 100)};
            if (!ok)
                m_out = {0x80};
            GuestClock::sample("iop", m_out.data(), 8);
            (void)ExternalValues::pass("clock", true, m_out.data(), 8);
            if (m_out[0] != 0)
                return false;
            m_length = 8;
            return true;
        }
        case 0x80:
            s = {};
            return args.size() == 1 && args.front() < 16;
        case 0x81:
            if (args.size() != 1 || args.front() >= 16)
                return false;
            s = {};
            s.stage = Stage::Selected;
            return true;
        case 0x82:
        {
            if (s.stage != Stage::Selected || args.size() != 16)
                return false;
            mg::Block seed{};
            std::ranges::copy(args.first<8>(), s.iv.begin());
            std::ranges::copy(args.last<8>(), seed.begin());
            s.stage = Stage::Material;
            return mg::derive(s.iv, seed, s.key);
        }
        case 0x83:
            if (s.stage != Stage::Material || args.size() != 8)
                return false;
            std::ranges::copy(args, s.cardNonce.begin());
            s.stage = Stage::Calculating;
            return true;
        case 0x8F: // Poll at each calculation boundary. Complete on the first poll.
            if (!args.empty())
                return false;
            if (s.stage == Stage::Calculating)
            {
                if (!mg::random(s.driveNonce))
                    return false;
                std::ranges::copy(s.driveNonce, s.message.begin());
                std::ranges::copy(s.cardNonce, s.message.begin() + 8);
                std::ranges::copy(s.iv, s.message.begin() + 16);
                s.stage = Stage::Ready;
                return mg::encrypt(s.key, s.message);
            }
            if (s.stage == Stage::Verifying)
            {
                if (!mg::decrypt(s.key, s.message) ||
                    !std::ranges::equal(s.cardNonce, std::span(s.message).first<8>()) ||
                    !std::ranges::equal(s.driveNonce, std::span(s.message).subspan<8, 8>()))
                    return false;
                s.stage = Stage::Verified;
            }
            return s.stage == Stage::Ready || s.stage == Stage::Verified;
        case 0x84:
        case 0x85:
        {
            const bool first = m_command == 0x84;
            if (!args.empty() || s.stage != (first ? Stage::Ready : Stage::HalfSent))
                return false;
            std::copy_n(s.message.begin() + (first ? 0 : 12), 12, m_out.begin() + 1);
            m_length = 13;
            s.stage = first ? Stage::HalfSent : Stage::Sent;
            return true;
        }
        case 0x86:
        case 0x87:
        {
            const bool first = m_command == 0x86;
            if (args.size() != (first ? 16u : 8u) || s.stage != (first ? Stage::Sent : Stage::HalfReceived))
                return false;
            std::ranges::copy(args, s.message.begin() + (first ? 0 : 16));
            s.stage = first ? Stage::HalfReceived : Stage::Verifying;
            return true;
        }
        case 0x88:
            return args.empty() && s.stage == Stage::Verified;
        case 0x8C:
            s = {};
            return args.empty();
        default:
            // Reserved opcodes and data transfers without a KELF operation.
            return false;
        }
    }
}
