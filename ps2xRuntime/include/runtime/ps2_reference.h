#pragma once

#include "ps2x/iop/guest_clock.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct PresentationFrame;
class PS2Memory;
class VU1Interpreter;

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

    // PS2X_PICTURE_AT=<field>,<field>,...: records what a picture is drawn from, for the renderer of the PC port.
    // During two fields from each of these on, <PS2X_PICTURE_DIR>/<field>/kick<n>/ is written at every start of DMA
    // channel 1 (VIF1) or 2 (GIF) with all that the transfer can read or change: main memory, scratchpad, VU1's memories
    // and registers, the GS's memory and registers. Then shown<n>/ has the GS's memory and the picture of the next three
    // fields. The run must not use threads and must draw in software: PS2X_GS_THREAD=0 PS2X_VIF1_THREAD=0
    // PS2X_VIF1_DEFER=0, no PS2X_GS_BACKEND. The files hold the game's data: they are private.
    // PS2X_PICTURE_FILM=<field>:<number>: many fields in a row and much smaller. <PS2X_PICTURE_DIR>/film/start/ has the same
    // files as a kick<n>, film.bin what every list after it reads and has not read before; see struct Film.
    class PictureRecorder
    {
    public:
        inline static PictureRecorder *active = nullptr; // null unless one of the two settings is there
        static void install(PS2Memory &memory, VU1Interpreter &vu1);

        void kick(uint32_t channel, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr, uint32_t asr0, uint32_t asr1);
        void field(uint64_t tick, const PresentationFrame &frame, uint32_t stride);

        // The value written last to each general register of the GS. Kept here and not in class GS: its layout is built
        // into the translated game code.
        inline static std::array<uint64_t, 128> gsWritten{};

    private:
        PictureRecorder(PS2Memory &m, VU1Interpreter &v) : memory(m), vu1(v) {}
        std::string folder(const char *name, unsigned n) const;
        void state(const std::string &path, const std::string &first) const;
        struct Film;
        struct Kick
        {
            uint32_t channel, chcr, madr, qwc, tadr, asr0, asr1;
        };
        void snapshot(const std::string &path, const Kick &kick) const;
        void film_kick(uint64_t tick, const Kick &kick);
        void film_field(uint64_t tick);

        PS2Memory &memory;
        VU1Interpreter &vu1;
        std::vector<uint64_t> at;
        std::string root;
        size_t next = 0;
        unsigned kicks = 0, shown = 0;
        Film *film = nullptr;
    };
}
