#pragma once

#include "ps2x/iop/guest_clock.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct PresentationFrame;

namespace ps2x
{
    // Installed before guest execution and removed after the final join.
    class ReferenceSession final : public GuestClock
    {
    public:
        ReferenceSession();
        ~ReferenceSession();
        ReferenceSession(const ReferenceSession &) = delete;
        ReferenceSession &operator=(const ReferenceSession &) = delete;

        inline static ReferenceSession *session = nullptr;
        inline static ReferenceSession *trace = nullptr;

        void field(uint64_t tick, const PresentationFrame &frame, uint32_t stride);
        void gs(uint32_t kind, const void *data, uint32_t size);

    private:
        struct Read
        {
            uint64_t field;
            std::string source;
            std::array<uint8_t, 8> bytes;
            size_t size;
        };

        void exchange(const char *source, void *data, size_t size) noexcept override;
        bool load(const char *path);
        void fail(const char *reason) noexcept;

        std::vector<Read> reads;
        FILE *clockOut = nullptr;
        FILE *hashes = nullptr;
        uint64_t fields = 0, recordedFields = 0, capture = 0;
        size_t cursor = 0;
        uint32_t gsHash = 0;
        bool replay = false, failed = false;
    };
}
