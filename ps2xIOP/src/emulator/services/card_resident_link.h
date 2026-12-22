#pragma once

#include "../core/iop_memory.h"
#include "../imports/iop_imports.h"

namespace ps2x::iop::detail
{
    // Lifetime notifications for the development resident only. The guest
    // owns the exchange. Nothing here issues commands or sets its result.
    class CardResidentLink
    {
    public:
        CardResidentLink(IopMemory &memory, const IopImportRegistry &imports) noexcept
            : ram(memory)
        {
            const auto table = imports.findTable("secrman", 0x0103);
            if (table && table <= IopMemory::RamSize - 100 && ram.read16(table + 8) == 0x0103 &&
                ram.read32(table + 80) == 0x31435241) // "ARC1", after export terminator
                handlers = table + 84;
        }

        void mediaChanged(unsigned slot) const noexcept
        {
            if (handlers && slot < 2 && ram.read32(handlers + 8) == slot + 2)
                ram.write32(handlers + 12, 1);
        }

        void unloading(uint32_t base, uint32_t size) const noexcept
        {
            if (!handlers)
                return;
            for (uint32_t offset : {0u, 4u})
            {
                const auto pc = IopMemory::physicalAddress(ram.read32(handlers + offset));
                if (pc >= base && pc - base < size)
                {
                    ram.write32(handlers + offset, 0);
                    if (offset == 0)
                        ram.write32(handlers + 12, 1);
                }
            }
        }

    private:
        IopMemory &ram;
        uint32_t handlers = 0;
    };
}
