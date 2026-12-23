#pragma once

#include <cstdint>

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;

    // The vertical blank is one signal of the video output, and both processors of the console get it at the same moment. The
    // EE's clock decides when a field starts, so every start is reported here, in EE cycles because a field is no whole
    // number of IOP cycles. The next field is expected one period later: the EE reports a start only at its next checkpoint,
    // and the IOP must not depend on where that is.
    class IopVblank
    {
    public:
        explicit IopVblank(IopKernel &kernel) noexcept;

        void reset() noexcept;
        void fieldStarted(uint64_t eeCycle, uint64_t eePeriod) noexcept;
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);

    private:
        IopKernel &m_kernel;
        uint64_t m_fieldStart = 0u; // both in EE cycles
        uint64_t m_period = 0u;
    };
}
