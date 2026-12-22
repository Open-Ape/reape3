#pragma once

#include "../devices/mechacon.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2x::iop::detail
{
    class IopSio2;
    class IopSpu2;
    class IopMemory
    {
    public:
        static constexpr uint32_t RamSize = 2u * 1024u * 1024u;
        static constexpr uint32_t ScratchBase = 0x1F800000u;
        static constexpr uint32_t ScratchSize = 0x400u;
        static constexpr uint32_t HardwareBase = 0x1F801000u;
        static constexpr uint32_t HardwareEnd = 0x1F900000u;
        static constexpr uint32_t Spu2Base = 0x1F900000u;
        static constexpr uint32_t Spu2End = 0x1FA00000u;
        static constexpr uint32_t SifBase = 0x1D000000u;
        static constexpr uint32_t SifEnd = 0x1D001000u;
        static constexpr uint32_t HeapBase = 0x00120000u;
        static constexpr uint32_t HeapLimit = 0x001F0000u;

        struct Allocation
        {
            uint32_t address = 0;
            uint32_t size = 0;
        };

        struct DmaStart
        {
            int irq = 0;
            uint64_t delayCycles = 0;
            uint64_t generation = 0;
        };

        IopMemory();

        void reset();
        void completeSio2(uint64_t generation);
        void attachSio2(IopSio2 *sio2) noexcept { m_sio2 = sio2; }
        void attachSpu2(IopSpu2 *spu2) noexcept { m_spu2 = spu2; }

        [[nodiscard]] uint8_t read8(uint32_t address) const;
        [[nodiscard]] uint16_t read16(uint32_t address) const;
        [[nodiscard]] uint32_t read32(uint32_t address) const;
        void write8(uint32_t address, uint8_t value);
        void write16(uint32_t address, uint16_t value);
        void write32(uint32_t address, uint32_t value);
        void writeMasked(uint32_t aligned, uint32_t value, uint32_t mask);

        [[nodiscard]] bool readRam(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeRam(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroRam(uint32_t address, size_t size);
        [[nodiscard]] bool ownsRamRange(uint32_t address, size_t size) const;
        [[nodiscard]] bool isHardwareAddress(uint32_t address) const;
        [[nodiscard]] std::string readString(uint32_t address, size_t limit = 1024u) const;

        [[nodiscard]] uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt);
        [[nodiscard]] bool freeAllocation(uint32_t address);
        [[nodiscard]] uint32_t allocateHigh(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] const std::vector<Allocation> &allocations() const noexcept { return m_allocations; }
        // End of the loaded modules. On the console modules and heap blocks share one pool; here modules
        // are loaded upwards from the bottom and the heap starts at HeapBase, so the space between the
        // last module and HeapBase would be lost. Once the heap proper is full, allocate() places blocks
        // in that gap, highest address first, which leaves the room next to the modules for later loads
        // (the module loader skips such blocks). Default: no gap (HeapBase).
        void setModuleEnd(uint32_t address) noexcept;
        [[nodiscard]] uint32_t moduleEnd() const noexcept { return m_moduleEnd; }
        [[nodiscard]] uint32_t maxFreeMemory() const;   // largest free heap block (QueryMaxFreeMemSize)
        [[nodiscard]] uint32_t totalFreeMemory() const; // sum of free heap blocks (QueryTotalFreeMemSize)
        // True when [address, address+size) lies in physical IOP RAM. SIF DMA can move any RAM, owned or not.
        [[nodiscard]] static bool isRamRange(uint32_t address, size_t size) noexcept;
        [[nodiscard]] std::optional<Allocation> allocationContaining(uint32_t address) const;

        [[nodiscard]] uint32_t interruptStatus() const noexcept { return m_interruptStatus; }
        [[nodiscard]] uint32_t interruptMask() const noexcept { return m_interruptMask; }
        [[nodiscard]] uint32_t interruptControl() const noexcept { return m_interruptControl; }
        void setInterruptStatus(uint32_t value) noexcept { m_interruptStatus = value; }
        void setInterruptMask(uint32_t value) noexcept { m_interruptMask = value; }
        void setInterruptControl(uint32_t value) noexcept { m_interruptControl = value & 1u; }

        [[nodiscard]] std::optional<DmaStart> takeDmaStart() noexcept;
        [[nodiscard]] std::span<const uint8_t> ram() const noexcept { return m_ram; }

        [[nodiscard]] static uint32_t physicalAddress(uint32_t address) noexcept;

    private:
        [[nodiscard]] uint32_t readHardware32(uint32_t address) const;
        void writeHardware32(uint32_t address, uint32_t value);
        void markOwned(uint32_t address, size_t size);

        std::vector<uint8_t> m_ram;
        std::vector<uint8_t> m_owned;
        std::vector<uint8_t> m_scratch;
        std::unordered_map<uint32_t, uint32_t> m_hardware;
        std::vector<Allocation> m_allocations;
        uint32_t m_heapCursor = HeapBase;
        uint32_t m_moduleEnd = HeapBase;
        uint32_t m_interruptStatus = 0;
        uint32_t m_interruptMask = 0;
        uint32_t m_interruptControl = 1;
        std::optional<DmaStart> m_dmaStart;
        mutable MechaCon m_mecha;
        IopSio2 *m_sio2 = nullptr;
        IopSpu2 *m_spu2 = nullptr;
    };
}
