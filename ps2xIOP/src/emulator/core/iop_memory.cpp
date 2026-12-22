#include "iop_memory.h"
#include "../devices/iop_sio2.h"
#include "../devices/iop_spu2.h"

#include <algorithm>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kDmaSpu0Chcr = 0x1F8010C8u;
        constexpr uint32_t kDmaSpu1Chcr = 0x1F801508u;
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr int kDmaSpu0Irq = 0x24;
        constexpr int kDmaSpu1Irq = 0x28;

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize)
    {
        reset();
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        m_allocations.clear();
        m_heapCursor = HeapBase;
        m_moduleEnd = HeapBase;
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStart.reset();
        m_mecha = {};
    }

    uint32_t IopMemory::physicalAddress(uint32_t address) noexcept
    {
        return address & 0x1FFFFFFFu;
    }

    uint8_t IopMemory::read8(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
            return m_ram[phys];
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        if (MechaCon::owns(phys))
            return m_mecha.read(phys);
        if (m_spu2 && IopSpu2::owns(phys))
            return static_cast<uint8_t>(m_spu2->read16(phys & ~1u) >> ((phys & 1u) * 8u));
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if (phys == 0x1F808264)
            return read8(address);
        // SPU2 registers are 16 bits wide; reading NAX/ENDX advances the voices once, not per byte.
        if (m_spu2 && (phys & 1u) == 0u && IopSpu2::owns(phys))
            return m_spu2->read16(phys);
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if (m_spu2 && (phys & 3u) == 0u && IopSpu2::owns(phys))
            return static_cast<uint32_t>(m_spu2->read16(phys)) | (static_cast<uint32_t>(m_spu2->read16(phys + 2u)) << 16u);
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
            return readHardware32(phys);

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
        {
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        if (m_spu2 && IopSpu2::owns(phys))
        {
            const uint32_t aligned16 = phys & ~1u;
            const uint32_t shift16 = (phys & 1u) * 8u;
            const uint16_t current16 = m_spu2->read16(aligned16);
            m_spu2->write16(aligned16, static_cast<uint16_t>((current16 & ~(0xFFu << shift16)) | (static_cast<uint32_t>(value) << shift16)));
            return;
        }
        if (MechaCon::owns(phys))
            return m_mecha.write(phys, value);
        if (phys == 0x1F808260 || phys == 0x1F808280)
            return writeHardware32(phys, value);
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys == 0x1F808260 || phys == 0x1F808280)
            return writeHardware32(phys, value);
        // One 16-bit SPU2 register write (KON, KOFF, NAX, ...) must stay one write, not two byte writes.
        if (m_spu2 && (phys & 1u) == 0u && IopSpu2::owns(phys))
        {
            m_spu2->write16(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
    }

    void IopMemory::writeMasked(uint32_t aligned, uint32_t value, uint32_t mask)
    {
        if (mask == ~0u)
            return write32(aligned, value);
        // The compatibility device API lacks write strobes. Keep its existing
        // register semantics. RAM can commit just the enabled byte lanes.
        if (physicalAddress(aligned) >= RamSize)
            return write32(aligned, (read32(aligned) & ~mask) | (value & mask));
        for (uint32_t lane = 0; lane < 4; ++lane)
            if (mask & (0xffu << (lane * 8)))
                write8(aligned + lane, static_cast<uint8_t>(value >> (lane * 8)));
    }

    void IopMemory::write32(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if (m_spu2 && (phys & 3u) == 0u && IopSpu2::owns(phys))
        {
            m_spu2->write16(phys, static_cast<uint16_t>(value));
            m_spu2->write16(phys + 2u, static_cast<uint16_t>(value >> 16u));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return MechaCon::owns(phys) || (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        if (m_sio2 && IopSio2::ownsChannel(address))
            return m_sio2->readChannel(address);
        if (m_sio2 && IopSio2::owns(address))
            return m_sio2->read32(address);
        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
            return value->second;
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        default:
            return 0u;
        }
    }

    void IopMemory::completeSio2(uint64_t generation)
    {
        const auto flags = m_sio2 ? m_sio2->complete(generation) : 0;
        if (!flags)
            return;
        m_interruptStatus |= 1u << IopSio2::kIrq;
        auto &dicr2 = m_hardware[0x1F801574];
        dicr2 |= flags & 0x30000000;
        if ((m_hardware[0x1F8010F4] & (1u << 23)) && (dicr2 & (dicr2 >> 8) & 0x300000))
            m_interruptStatus |= 1u << 3;
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        if (m_sio2 && IopSio2::ownsChannel(address))
            return m_sio2->writeChannel(address, value);
        if (m_sio2 && IopSio2::owns(address))
        {
            m_sio2->write32(address, value);
            if (const auto completion = m_sio2->takeCompletion())
                m_dmaStart = DmaStart{IopSio2::kIrq, completion->delayCycles, completion->generation};
            return;
        }
        switch (address)
        {
        case 0x1F801574u:
        case 0x1F8010F4u:
            m_hardware[address] = (value & 0xFFFFFF) | (m_hardware[address] & 0x7F000000 & ~value);
            return;
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        m_hardware[address] = value;
        if ((address != kDmaSpu0Chcr && address != kDmaSpu1Chcr) || (value & kDmaStart) == 0u)
            return;

        const bool secondCore = address == kDmaSpu1Chcr;
        m_hardware[address] = value & ~kDmaStart;

        const uint32_t blockControlAddress = address - sizeof(uint32_t);
        uint32_t blockControl = 0u;
        if (const auto current = m_hardware.find(blockControlAddress); current != m_hardware.end())
            blockControl = current->second;
        const uint32_t wordsPerBlock = std::max<uint32_t>(blockControl & 0xFFFFu, 1u);
        const uint32_t blockCount = std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t transferWords = static_cast<uint64_t>(wordsPerBlock) * blockCount;

        if (m_spu2)
        {
            // CHCR bit 0 set = from IOP RAM to the SPU2: copy the data into sound RAM at the core's TSA.
            if ((value & 1u) != 0u)
            {
                uint32_t madr = 0u;
                if (const auto current = m_hardware.find(address - 2u * sizeof(uint32_t)); current != m_hardware.end())
                    madr = physicalAddress(current->second) & (RamSize - 1u);
                const uint64_t wanted = transferWords * sizeof(uint32_t);
                const uint32_t bytes = static_cast<uint32_t>(std::min<uint64_t>(wanted, RamSize - madr));
                m_spu2->dmaWrite(secondCore ? 1u : 0u, m_ram.data() + madr, bytes, madr);
            }
            m_spu2->setStatusBits(secondCore ? 1u : 0u, 0x80u);
        }
        else
        {
            const uint32_t statusAddress = 0x1F900344u + (secondCore ? 0x400u : 0u);
            const uint32_t alignedStatus = statusAddress & ~3u;
            const uint32_t shift = (statusAddress & 2u) * 8u;
            uint32_t status = 0u;
            if (const auto current = m_hardware.find(alignedStatus); current != m_hardware.end())
                status = current->second;
            status |= 0x80u << shift;
            m_hardware[alignedStatus] = status;
        }
        m_dmaStart = DmaStart{
            secondCore ? kDmaSpu1Irq : kDmaSpu0Irq,
            std::max<uint64_t>(transferWords * 2u, 64u),
        };
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        std::optional<DmaStart> result = m_dmaStart;
        m_dmaStart.reset();
        return result;
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        // Reject before rounding: sizes near 2^32 would wrap to 0 and alias a live block.
        if (size > HeapLimit - HeapBase)
            return 0u;
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        if (fixed)
        {
            const uint32_t address = *fixed;
            if (address < m_moduleEnd || address > HeapLimit || size > HeapLimit - address)
                return 0u;
            for (const auto &block : m_allocations)
                if (address < block.address + block.size && block.address < address + size)
                    return 0u;
            m_allocations.push_back({address, size});
            markOwned(address, size);
            return address;
        }

        // First fit from the heap base, so freed holes are reused (sysmem AllocSysMemory LOW semantics).
        // Starting at a monotonic cursor exhausted the heap in long sessions (e.g. AE3's ExSt ring got 0).
        uint32_t candidate = alignUp(HeapBase, alignment);
        for (;;)
        {
            bool overlap = false;
            for (const auto &block : m_allocations)
            {
                if (candidate < block.address + block.size && block.address < candidate + size)
                {
                    candidate = alignUp(block.address + block.size, alignment);
                    overlap = true;
                    break;
                }
            }
            if (!overlap)
                break;
        }
        if (candidate > HeapLimit || size > HeapLimit - candidate)
        {
            // The heap proper is full: use the gap between the loaded modules and HeapBase, top down.
            const uint32_t low = alignUp(m_moduleEnd, alignment);
            if ((alignment & (alignment - 1u)) != 0u || size > HeapBase || HeapBase - size < low)
                return 0u;
            candidate = (HeapBase - size) & ~(alignment - 1u);
            for (;;)
            {
                if (candidate < low)
                    return 0u;
                bool overlap = false;
                for (const auto &block : m_allocations)
                {
                    if (candidate < block.address + block.size && block.address < candidate + size)
                    {
                        if (block.address < low + size)
                            return 0u;
                        candidate = (block.address - size) & ~(alignment - 1u);
                        overlap = true;
                        break;
                    }
                }
                if (!overlap)
                    break;
            }
            m_allocations.push_back({candidate, size});
            markOwned(candidate, size);
            return candidate;
        }
        m_allocations.push_back({candidate, size});
        markOwned(candidate, size);
        m_heapCursor = std::max(m_heapCursor, candidate + size);
        return candidate;
    }

    uint32_t IopMemory::allocateHigh(uint32_t size, uint32_t alignment)
    {
        if (size==0u || size>HeapLimit-HeapBase || alignment<4u ||
            alignment>HeapLimit-HeapBase || (alignment&(alignment-1u))!=0u) return 0u;
        size=alignUp(size,16u);
        uint32_t candidate=(HeapLimit-size)&~(alignment-1u);
        for (;;)
        {
            if (candidate<HeapBase) return 0u;
            bool overlap=false;
            for (const auto &block:m_allocations)
            {
                if (candidate<block.address+block.size && block.address<candidate+size)
                {
                    if (block.address<HeapBase+size) return 0u;
                    candidate=(block.address-size)&~(alignment-1u);
                    overlap=true;
                    break;
                }
            }
            if (!overlap) return allocate(size,alignment,candidate);
        }
    }

    void IopMemory::setModuleEnd(uint32_t address) noexcept
    {
        m_moduleEnd = std::min(alignUp(address, 16u), HeapBase);
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    namespace
    {
        template <typename Visit>
        void forEachFreeHeapBlock(const std::vector<IopMemory::Allocation> &allocations, uint32_t low, Visit visit)
        {
            std::vector<std::pair<uint32_t, uint32_t>> used;
            used.reserve(allocations.size());
            for (const auto &block : allocations)
            {
                const uint32_t begin = std::max(block.address, low);
                const uint32_t end = std::min(block.address + block.size, IopMemory::HeapLimit);
                if (begin < end)
                    used.emplace_back(begin, end);
            }
            std::sort(used.begin(), used.end());
            uint32_t cursor = low;
            // Measure in allocate()'s 16-byte granularity, so QueryMaxFreeMemSize is always allocatable.
            const auto usable = [](uint32_t begin, uint32_t end)
            {
                const uint32_t first = (begin + 15u) & ~15u;
                const uint32_t last = end & ~15u;
                return last > first ? last - first : 0u;
            };
            for (const auto &[begin, end] : used)
            {
                // allocate() never places one block across HeapBase, so a free run is split there.
                if (begin > cursor)
                {
                    if (cursor < IopMemory::HeapBase && begin > IopMemory::HeapBase)
                    {
                        visit(usable(cursor, IopMemory::HeapBase));
                        visit(usable(IopMemory::HeapBase, begin));
                    }
                    else
                        visit(usable(cursor, begin));
                }
                cursor = std::max(cursor, end);
            }
            if (cursor < IopMemory::HeapBase)
            {
                visit(usable(cursor, IopMemory::HeapBase));
                cursor = IopMemory::HeapBase;
            }
            if (cursor < IopMemory::HeapLimit)
                visit(usable(cursor, IopMemory::HeapLimit));
        }
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        uint32_t largest = 0u;
        forEachFreeHeapBlock(m_allocations, m_moduleEnd, [&](uint32_t size) { largest = std::max(largest, size); });
        return largest;
    }

    uint32_t IopMemory::totalFreeMemory() const
    {
        uint32_t total = 0u;
        forEachFreeHeapBlock(m_allocations, m_moduleEnd, [&](uint32_t size) { total += size; });
        return total;
    }

    bool IopMemory::isRamRange(uint32_t address, size_t size) noexcept
    {
        const uint32_t phys = physicalAddress(address);
        return phys <= RamSize && size <= RamSize - phys;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }
}
