#pragma once

#include <cstddef>

namespace ps2x::iop::detail
{
    // Values the IOP model takes from the computer it runs on, not through IopHost: the clock, random numbers and
    // the operating system's cryptography. A recording notes them here; a replay puts the recorded ones back.
    struct ExternalValues
    {
        inline static ExternalValues *active = nullptr;
        virtual void exchange(const char *name, bool &ok, void *data, size_t size) noexcept = 0;

        static bool pass(const char *name, bool ok, void *data, size_t size) noexcept
        {
            if (active)
                active->exchange(name, ok, data, size);
            return ok;
        }

    protected:
        ~ExternalValues() = default;
    };
}
