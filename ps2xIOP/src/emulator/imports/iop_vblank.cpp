#include "iop_vblank.h"

#include "../core/iop_cpu.h"
#include "../iop_emulator_const.h"
#include "../core/iop_kernel.h"

namespace ps2x::iop::detail
{
    IopVblank::IopVblank(IopKernel &kernel) noexcept
        : m_kernel(kernel)
    {
        reset();
    }

    void IopVblank::reset() noexcept
    {
        m_fieldStart = 0u;
        m_period = kVblankPeriodCycles * kEeCyclesPerIopCycle;
    }

    void IopVblank::fieldStarted(uint64_t eeCycle, uint64_t eePeriod) noexcept
    {
        m_fieldStart = eeCycle;
        if (eePeriod != 0u)
            m_period = eePeriod;
    }

    bool IopVblank::dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle)
    {
        switch (ordinal)
        {
        case 4: // WaitVblankStart
        case 5: // WaitVblankEnd
        case 6: // WaitVblank
        case 7: // WaitNonVblank
        {
            const bool waitForEnd = ordinal == 5u || ordinal == 7u;
            const uint64_t phase = waitForEnd ? kVblankEndPhaseCycles * kEeCyclesPerIopCycle : 0u;
            const uint64_t now = currentCycle * kEeCyclesPerIopCycle;
            uint64_t wake = m_fieldStart + phase;
            if (wake <= now)
                wake += ((now - wake) / m_period + 1u) * m_period;
            // Rounded up: nobody wakes before the signal.
            m_kernel.delayCurrentUntil((wake + kEeCyclesPerIopCycle - 1u) / kEeCyclesPerIopCycle, cpu);
            cpu.gpr[2] = 0u;
            return true;
        }
        case 8: // RegisterVblankHandler
        case 9: // ReleaseVblankHandler
            // Callback delivery is not required by the scheduler wait ABI yet.
            cpu.gpr[2] = 0u;
            return true;
        default:
            return false;
        }
    }
}
