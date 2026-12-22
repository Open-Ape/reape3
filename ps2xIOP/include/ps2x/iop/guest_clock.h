#pragma once

#include <cstddef>

namespace ps2x
{
    // The EE and IOP run on the guest thread. A runtime can intercept the
    // guest-visible result without introducing a runtime dependency in the IOP.
    struct GuestClock
    {
        inline static GuestClock *active = nullptr;
        virtual void exchange(const char *source, void *data, size_t size) noexcept = 0;

        static void sample(const char *source, void *data, size_t size) noexcept
        {
            if (active)
                active->exchange(source, data, size);
        }

        template <typename T>
        static void sample(const char *source, T &value) noexcept
        {
            sample(source, &value, sizeof(value));
        }
    };
}
