// Adapted from TaylorNAlbarnaz/PS2Recomp ac9efa070638ad3b3accd284de6f898d5ab271d1.
// GPL-3.0; see the repository LICENSE.
#include "iop_sio2.h"

#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <cstdlib>
#include <sstream>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kSend3 = 0x1F808200u;
        constexpr uint32_t kPortControl = 0x1F808240u;
        constexpr uint32_t kDataIn = 0x1F808260u;
        constexpr uint32_t kDataOut = 0x1F808264u;
        constexpr uint32_t kControl = 0x1F808268u;
        constexpr uint32_t kRecv1 = 0x1F80826Cu;
        constexpr uint32_t kRecv2 = 0x1F808270u;
        constexpr uint32_t kRecv3 = 0x1F808274u;
        constexpr uint32_t kReg278 = 0x1F808278u;
        constexpr uint32_t kReg27C = 0x1F80827Cu;
        constexpr uint32_t kInterruptStatus = 0x1F808280u;

        constexpr uint32_t kControlStart = 0x1u;
        constexpr uint32_t kControlReset = 0xCu;
        constexpr uint32_t kRecv1Connected = 0x1100u;
        constexpr uint32_t kRecv1NoResponse = 0x1D100u;
        constexpr uint32_t kRecv2Default = 0xFu;
        constexpr uint32_t kInterruptTransferDone = 0x1u;

        constexpr uint32_t kSend3Port = 0x3u;
        constexpr uint32_t kSend3SecondDivisor = 1u << 30u;
        constexpr uint32_t kSend3LengthMask = 0x1FFu;
        constexpr uint32_t kSend3TxShift = 8u;
        constexpr uint32_t kSend3RxShift = 18u;

        constexpr uint32_t kDmaToDevice = 1u;
        constexpr uint64_t kCompletionBaseCycles = 1'000u;
        // The bus runs at 48 MHz divided by what the driver writes into the port's control register: 192 for the 250 kHz of the PS1,
        // 96 for a DualShock 2 and 2 for a PS2 memory card. The eight bits of a byte take 6.144 IOP cycles times that number. (That one
        // register holds two divisors and that a descriptor chooses is from the PS2SDK's drivers, the 250 kHz from psx-spx.)
        constexpr uint64_t kByteMilliCycles = 6'144u;
        constexpr uint32_t kPs1Divisor = 192u;
        // The device acknowledges every byte before the next one is sent. A PS1 listens for that 2 to 3 us after the byte at the earliest,
        // and the line has to stay low for 2 us (psx-spx). How long a PS2 card or a DualShock 2 takes is not known: 5 us is assumed. It
        // gives a card 170 KB in a second. The time in which the card's memory is programmed or erased is not modelled.
        constexpr uint64_t kAcknowledgeMilliCycles = 184'320u;
    }

    IopSio2::IopSio2(IopHost &host, IopMemory &memory) noexcept
        : m_host(host), m_memory(memory)
    {
    }

    void IopSio2::reset()
    {
        m_busy = false;
        m_send3.fill(0u);
        m_portControl.fill(0u);
        m_control = 0u;
        m_recv1 = 0u;
        m_recv2 = 0u;
        m_recv3 = 0u;
        m_reg278 = 0u;
        m_reg27C = 0u;
        m_interruptStatus = 0u;
        m_inSize = m_outSize = m_outIndex = 0;
        m_dmaIn = {};
        m_dmaOut = {};
        for (auto &card : m_cards)
            card.reset();
        for (VirtualDualShock2 &pad : m_pads)
            pad.reset();
        m_smallMotor.fill(0u);
        m_largeMotor.fill(0u);
        m_reportedMode.fill(0u);
        m_completion.reset();
        m_stats = {};
        m_traceLines = 0u;
        m_traceChanges = 0u;
        m_traceSignatures.fill(~uint64_t{0u});
    }

    uint32_t IopSio2::read32(uint32_t address)
    {
        if (address >= kSend3 && address < kPortControl)
            return m_send3[(address - kSend3) / 4u];
        if (address >= kPortControl && address < kDataIn)
            return m_portControl[(address - kPortControl) / 4u];
        switch (address)
        {
        case kDataOut:
        {
            return m_outIndex < m_outSize ? m_fifoOut[m_outIndex++] : 0;
        }
        case kControl:
            return m_control;
        case kRecv1:
            return m_recv1;
        case kRecv2:
            return m_recv2;
        case kRecv3:
            return m_recv3;
        case kReg278:
            return m_reg278;
        case kReg27C:
            return m_reg27C;
        case kInterruptStatus:
            return m_interruptStatus;
        default:
            return 0u;
        }
    }

    void IopSio2::write32(uint32_t address, uint32_t value)
    {
        if (m_busy && address != kControl && address != kInterruptStatus)
            return;
        if (address >= kSend3 && address < kPortControl)
        {
            m_send3[(address - kSend3) / 4u] = value;
            return;
        }
        if (address >= kPortControl && address < kDataIn)
        {
            m_portControl[(address - kPortControl) / 4u] = value;
            return;
        }
        switch (address)
        {
        case kDataIn:
            if (m_inSize < capacity)
                m_fifoIn[m_inSize++] = static_cast<uint8_t>(value);
            else
                m_inSize = capacity + 1;
            return;
        case kControl:
            if ((value & kControlReset) != 0u)
            {
                m_inSize = m_outSize = m_outIndex = 0;
                if (m_busy)
                {
                    m_busy = false;
                    m_completion.reset();
                    m_dmaIn = m_dmaOut = {};
                }
            }
            m_control = value & ~(kControlReset | kControlStart);
            if (!m_busy && (value & kControlStart) != 0u)
                startTransfer();
            return;
        case kReg278:
            m_reg278 = value;
            return;
        case kReg27C:
            m_reg27C = value;
            return;
        case kInterruptStatus:
            m_interruptStatus &= ~value;
            return;
        default:
            return;
        }
    }

    bool IopSio2::dmaRequest(uint32_t channel, uint32_t address, uint32_t blockWords, uint32_t blockCount, uint32_t direction)
    {
        if (m_busy || (channel != kDmaIn && channel != kDmaOut))
            return false;
        DmaRequest &request = channel == kDmaIn ? m_dmaIn : m_dmaOut;
        request = {};
        request.invalid = true;
        const auto segment = address >> 29;
        if ((address & 3) || (segment != 0 && segment != 4 && segment != 5) ||
            direction > 1 || blockWords > 65536 || blockCount > 65535)
            return false;
        if ((direction == kDmaToDevice) != (channel == kDmaIn))
            return false;
        if (blockWords == 0u || blockWords > IopMemory::RamSize / 4u || blockCount == 0u ||
            blockCount > IopMemory::RamSize / (blockWords * 4u))
            return false;
        const uint64_t bytes = static_cast<uint64_t>(blockWords) * blockCount * 4u;
        const uint32_t physical = IopMemory::physicalAddress(address);
        if (bytes == 0u || physical >= IopMemory::RamSize || bytes > IopMemory::RamSize - physical)
            return false;
        request.address = IopMemory::physicalAddress(address);
        request.bytes = static_cast<uint32_t>(bytes);
        request.blockBytes = blockWords * 4u;
        request.invalid = false;
        request.bcr = (blockCount << 16) | (blockWords & 0xFFFF);
        request.chcr = channel == kDmaIn ? 0x201 : 0x40000200;
        return true;
    }

    bool IopSio2::dmaTransfer(uint32_t channel)
    {
        if (m_busy || (channel != kDmaIn && channel != kDmaOut))
            return false;
        DmaRequest &request = channel == kDmaIn ? m_dmaIn : m_dmaOut;
        request.armed = request.bytes != 0u && !request.invalid;
        if (request.armed)
            request.chcr |= 1u << 24;
        return request.armed;
    }

    uint32_t IopSio2::readChannel(uint32_t address) const noexcept
    {
        const auto &request = (address & 16) ? m_dmaOut : m_dmaIn;
        switch (address & 15)
        {
        case 0: return request.address;
        case 4: return request.bcr;
        default: return request.chcr;
        }
    }

    void IopSio2::writeChannel(uint32_t address, uint32_t value)
    {
        if (m_busy)
            return;
        const auto channel = (address & 16) ? kDmaOut : kDmaIn;
        auto &request = channel == kDmaIn ? m_dmaIn : m_dmaOut;
        if ((address & 15) != 8)
        {
            if (!request.armed)
                ((address & 15) ? request.bcr : request.address) = (address & 15) ? value : value & 0xFFFFFF;
            return;
        }
        request.chcr = value;
        request.armed = false;
        request.bytes = 0;
        if (!(value & (1u << 24)))
            return;
        const auto words = request.bcr & 0xFFFF;
        const auto enable = channel == kDmaIn ? 19 : 23;
        if ((value & 0x602) != 0x200 || !(m_memory.read32(0x1F801570) & (1u << enable)) ||
            !(m_memory.read32(0x1F801578) & 1) ||
            !dmaRequest(channel, request.address, words ? words : 65536, request.bcr >> 16, value & 1))
        {
            request.invalid = true;
            request.chcr = value & ~(1u << 24);
            return;
        }
        request.chcr = value;
        dmaTransfer(channel);
    }

    void IopSio2::DmaRequest::retire(bool completed) noexcept
    {
        if (armed && completed)
        {
            address += bytes;
            bcr &= 0xFFFF;
        }
        bytes = 0;
        armed = invalid = false;
        chcr &= ~(1u << 24);
    }

    std::optional<IopSio2::Completion> IopSio2::takeCompletion() noexcept
    {
        std::optional<Completion> result = m_completion;
        m_completion.reset();
        return result;
    }

    void IopSio2::startTransfer()
    {
        m_busy = true;
        m_cancelled = false;
        uint64_t milliCycles = 0u;
        for (const auto d : m_send3)
        {
            if (!d)
                break;
            const uint64_t bytes = std::max((d >> kSend3TxShift) & kSend3LengthMask, (d >> kSend3RxShift) & kSend3LengthMask);
            const uint32_t control = m_portControl[(d & kSend3Port) * 2u];
            uint32_t divisor = (d & kSend3SecondDivisor) ? control >> 24u : (control >> 16u) & 0xFFu;
            if (divisor == 0u)
                divisor = kPs1Divisor; // not set
            milliCycles += bytes * (divisor * kByteMilliCycles + kAcknowledgeMilliCycles);
        }
        m_completion = Completion{++m_generation, kCompletionBaseCycles + milliCycles / 1'000u};
    }

    uint32_t IopSio2::complete(uint64_t generation)
    {
        if (!m_busy || generation != m_generation)
            return 0;
        m_busy = false;
        const auto count = static_cast<size_t>(std::find(m_send3.begin(), m_send3.end(), 0u) - m_send3.begin());
        const auto fits = [count](const DmaRequest &request) {
            return !request.invalid && (!request.armed || (request.blockBytes && request.bytes / request.blockBytes == count));
        };
        // Reject mixed FIFO + DMA input until its descriptor routing is known.
        bool valid = !m_cancelled && count && fits(m_dmaIn) && fits(m_dmaOut) && (!m_dmaIn.armed || !m_inSize);
        size_t required = 0;
        struct Frame { uint32_t port, tx, rx; };
        std::array<Frame, 16> frames{};
        for (size_t i = 0; i < count; ++i)
        {
            const auto d = m_send3[i];
            const auto &f = frames[i] = {d & kSend3Port, (d >> kSend3TxShift) & kSend3LengthMask,
                                        (d >> kSend3RxShift) & kSend3LengthMask};
            valid &= (!m_dmaIn.armed || f.tx <= m_dmaIn.blockBytes) &&
                     (!m_dmaOut.armed || f.rx <= m_dmaOut.blockBytes);
            required += f.tx;
        }
        valid &= m_dmaIn.armed || required == m_inSize;
        m_outSize = m_outIndex = 0;
        m_recv1 = kRecv1Connected;
        if (!valid)
        {
            m_recv1 = kRecv1NoResponse;
            for (size_t i = 0; i < count; ++i)
                if (frames[i].port >= kPadPorts)
                    m_cards[frames[i].port - kPadPorts].cancel();
        }
        size_t offset = 0;
        if (valid && m_dmaIn.armed)
        {
            for (size_t i = 0; i < count; ++i)
            {
                (void)m_memory.readRam(m_dmaIn.address + static_cast<uint32_t>(i) * m_dmaIn.blockBytes,
                                       m_fifoIn.data() + offset, frames[i].tx);
                offset += frames[i].tx;
            }
        }
        offset = 0;
        for (size_t i = 0; valid && i < count; ++i)
        {
            const auto &f = frames[i];
            auto reply = std::span(m_fifoOut).subspan(m_outSize, f.rx);
            if (!runCommand(f.port, std::span(m_fifoIn).subspan(offset, f.tx), reply))
            {
                m_recv1 = kRecv1NoResponse;
                ++m_stats.unansweredCommands;
            }
            offset += f.tx;
            if (m_dmaOut.armed)
            {
                const auto dest = m_dmaOut.address + static_cast<uint32_t>(i) * m_dmaOut.blockBytes;
                (void)m_memory.writeRam(dest, reply.data(), reply.size());
                std::array<uint8_t, 512> padding;
                padding.fill(0xFF);
                for (uint32_t n = f.rx; n < m_dmaOut.blockBytes; n += padding.size())
                    (void)m_memory.writeRam(dest + n, padding.data(), std::min<size_t>(padding.size(), m_dmaOut.blockBytes - n));
            }
            else
                m_outSize += f.rx;
        }
        m_inSize = 0;
        const uint32_t flags = valid ? ((m_dmaIn.armed ? 1u << 28 : 0) | (m_dmaOut.armed ? 1u << 29 : 0)) : 0;
        m_dmaIn.retire(valid);
        m_dmaOut.retire(valid);
        m_recv2 = kRecv2Default;
        m_recv3 = 0u;
        m_interruptStatus |= kInterruptTransferDone;
        ++m_stats.transfers;
        return flags | kInterruptTransferDone;
    }

    bool IopSio2::runCommand(uint32_t port, std::span<const uint8_t> input, std::span<uint8_t> output)
    {
        std::ranges::fill(output, 0xFF);
        if (port >= kPadPorts)
        {
            const auto result = m_cards[port - kPadPorts].exchange(input, output);
            if (result.status == Ps2Card::Status::Fault || result.status == Ps2Card::Status::AuthUnavailable)
                m_host.log(LogLevel::Error, result.status == Ps2Card::Status::Fault ?
                           "[SIO2] memory card storage fault" : "[SIO2] card authentication unavailable");
            if (std::getenv("PS2X_CARD_TRACE") && m_stats.cardCommands < 128)
            {
                std::ostringstream message;
                message << "[SIO2] card slot " << port - kPadPorts << " op=" << std::hex
                        << (input.size() > 1 ? unsigned(input[1]) : 0) << " clocks=" << std::dec
                        << input.size() << " status=" << static_cast<unsigned>(result.status);
                m_host.log(LogLevel::Debug, message.str());
            }
            ++m_stats.cardCommands;
            if (result.status == Ps2Card::Status::Answered && (input[1] == 0x81 || input[1] == 0x82))
                ++m_stats.completedPageOperations;
            return result.status == Ps2Card::Status::Answered;
        }
        if (input.empty() || input[0] != 0x01)
            return false;
        const auto tx = input.size();
        const auto rx = output.size();
        std::array<uint8_t, 511> buffer{}, reply;
        reply.fill(0xFF);
        auto command = std::span(buffer).first(std::max(tx, rx));
        auto response = std::span(reply).first(command.size());
        std::ranges::copy(input, command.begin());
        size_t acknowledged = 0u;
        {
            PadInputState state;
            const bool connected = m_host.readPad(port, state) && state.connected;
            if (connected)
            {
                acknowledged = m_pads[port].transfer(command, response, state);
                ++m_stats.padCommands;
                const uint8_t mode = m_pads[port].modeId();
                if (mode != m_reportedMode[port])
                {
                    std::ostringstream message;
                    message << "[SIO2] pad " << port << " mode 0x" << std::hex << static_cast<uint32_t>(mode);
                    m_host.log(LogLevel::Info, message.str());
                    m_reportedMode[port] = mode;
                }
                const uint8_t small = m_pads[port].smallMotor();
                const uint8_t large = m_pads[port].largeMotor();
                if (small != m_smallMotor[port] || large != m_largeMotor[port])
                {
                    m_smallMotor[port] = small;
                    m_largeMotor[port] = large;
                    m_host.padVibration(port, small, large);
                }
            }
            else
            {
                m_pads[port].reset();
                m_reportedMode[port] = 0u;
            }
        }
        static const bool trace = [] {
            const char *value = std::getenv("PS2X_INPUT_TRACE");
            return value && *value == '1';
        }();
        // Preserve bounded state transitions after the initial handshake log.
        const auto byteAt = [](const auto &bytes, size_t i) -> uint64_t {
            return i < bytes.size() ? bytes[i] : uint8_t{0u};
        };
        const uint64_t signature = uint64_t{tx} | (uint64_t{rx} << 9u) |
            (uint64_t{acknowledged} << 18u) | (byteAt(command, 1u) << 27u) |
            (byteAt(response, 1u) << 35u) | (byteAt(response, 3u) << 43u) |
            (byteAt(response, 4u) << 51u);
        const bool padTrace = trace;
        const bool changed = padTrace && m_traceSignatures[port] != signature;
        if (padTrace) m_traceSignatures[port] = signature;
        const bool initialTrace = padTrace && m_traceLines < 128u;
        if (initialTrace) ++m_traceLines;
        const bool changeTrace = trace && !initialTrace && changed && m_traceChanges < 128u;
        if (changeTrace) ++m_traceChanges;
        if (initialTrace || changeTrace)
        {
            std::ostringstream message;
            message << "[SIO2:trace] transfer=" << m_stats.transfers
                    << " port=" << port << " tx=" << tx << " rx=" << rx
                    << " ack=" << acknowledged << " input=" << std::hex;
            for (size_t i=0;i<std::min<size_t>(command.size(),12u);++i)
                message << ' ' << static_cast<uint32_t>(command[i]);
            message << " reply=";
            for (size_t i=0;i<std::min<size_t>(response.size(),12u);++i)
                message << ' ' << static_cast<uint32_t>(response[i]);
            m_host.log(LogLevel::Debug,message.str());
        }
        std::copy_n(response.begin(), rx, output.begin());
        return acknowledged != 0;
    }
}
