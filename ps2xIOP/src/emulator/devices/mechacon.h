#pragma once

#include "magic_gate.h"

#include <array>
#include <cstdint>
#include <span>

namespace ps2x::iop::detail
{
    // Byte ports. SDATAIN and SREADY share an address, never read-modify-write it.
    class MechaCon
    {
    public:
        static constexpr uint32_t command = 0x1F402016;
        static constexpr uint32_t status = 0x1F402017;
        static constexpr uint32_t result = 0x1F402018;
        static constexpr uint8_t empty = 0x40;
        static constexpr size_t capacity = 16;

        static constexpr bool owns(uint32_t address) noexcept { return address >= command && address <= result; }
        // No front-panel power request is pending in the idle hardware profile.
        // PS2SDK sceCdCancelPOffRdy takes no parameters and expects one no-error byte.
        static constexpr bool cancelsPowerOff(uint32_t opcode, size_t count) noexcept
        {
            return opcode == 0x1B && count == 0;
        }

        uint8_t read(uint32_t address) noexcept;
        void write(uint32_t address, uint8_t value) noexcept;

    private:
        bool execute(std::span<const uint8_t> args) noexcept;

        enum class Stage { Idle, Selected, Material, Calculating, Ready, HalfSent, Sent, HalfReceived, Verifying, Verified };
        struct Session
        {
            Stage stage = Stage::Idle;
            mg::Block iv{}, cardNonce{}, driveNonce{};
            mg::Key key{};
            mg::Message message{};
        } m_session;

        std::array<uint8_t, capacity> m_in{}, m_out{};
        size_t m_count = 0, m_offset = 0, m_length = 0;
        uint8_t m_command = 0;
    };
}
