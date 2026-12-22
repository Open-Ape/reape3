#include "runtime/ps2_reference.h"
#include "runtime/gs/gs_types.h"

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#if defined(_M_X64) || defined(__SSE4_2__)
#include <nmmintrin.h>
#endif

namespace ps2x
{
    namespace
    {
        constexpr const char *header = "# reape3 clock 1";

        const char *setting(const char *name)
        {
            const char *value = std::getenv(name);
            return value && *value ? value : nullptr;
        }

        // Same CRC32C convention as multireplay. Hash only initialized bytes.
        uint32_t crc(uint32_t seed, const void *bytes, size_t length)
        {
            auto *p = static_cast<const uint8_t *>(bytes);
#if defined(_M_X64) || (defined(__SSE4_2__) && defined(__x86_64__))
            while (length >= 8)
            {
                uint64_t word;
                std::memcpy(&word, p, 8);
                seed = static_cast<uint32_t>(_mm_crc32_u64(seed, word));
                length -= 8;
                p += 8;
            }
#endif
            while (length--)
            {
#if defined(_M_X64) || defined(__SSE4_2__)
                seed = _mm_crc32_u8(seed, *p++);
#else
                seed ^= *p++;
                for (int bit = 0; bit < 8; ++bit)
                    seed = (seed >> 1) ^ ((seed & 1u) ? 0x82f63b78u : 0u);
#endif
            }
            return seed;
        }
    }

    ReferenceSession::ReferenceSession()
    {
        const char *pad = setting("PS2X_INPUT_RECORD");
        const char *record = setting("PS2X_CLOCK_RECORD");
        const char *input = setting("PS2X_CLOCK_REPLAY");
        const char *csv = setting("PS2X_REF_TRACE");
        if (!pad && !record && !input && !csv)
            return;

        replay = input != nullptr;
        if (replay && !load(input))
            fail("invalid clock recording");
        if (pad || record)
        {
            namespace fs = std::filesystem;
            const auto path = record ? fs::path(record) : fs::path(pad).parent_path() / "clock.txt";
            std::error_code ec;
            if ((input && fs::equivalent(path, input, ec)) || (pad && fs::equivalent(path, pad, ec)))
                fail("clock output aliases input");
            else
                clockOut = std::fopen(path.string().c_str(), "w");
            if (!clockOut || std::fprintf(clockOut, "%s\n", header) < 0 || std::fflush(clockOut))
                fail("cannot write clock recording");
        }
        if (csv)
        {
            hashes = std::fopen(csv, "w");
            if (!hashes || std::fputs("field,image,gs\n", hashes) < 0)
                fail("cannot write reference trace");
            if (const char *frame = setting("PS2X_REF_FRAME"))
                capture = std::strtoull(frame, nullptr, 10);
            trace = this;
        }
        session = this;
        if (replay || clockOut)
            GuestClock::active = this;
    }

    ReferenceSession::~ReferenceSession()
    {
        if (session != this)
            return;
        GuestClock::active = nullptr;
        trace = session = nullptr;
        if (replay && fields > recordedFields)
            fail("replay exceeds recording");
        if (hashes && std::fclose(hashes))
            fail("trace close failed");
        if (clockOut)
        {
            if (!failed && std::fprintf(clockOut, "end %llu %zu\n", static_cast<unsigned long long>(fields), cursor) < 0)
                fail("clock footer failed");
            if (std::fclose(clockOut))
                fail("clock close failed");
        }
        if (!failed)
            std::fprintf(stderr, "[reference:ok] fields=%llu reads=%zu replay=%d\n",
                         static_cast<unsigned long long>(fields), cursor, int(replay));
    }

    void ReferenceSession::fail(const char *reason) noexcept
    {
        if (!failed)
            std::fprintf(stderr, "[reference:error] field=%llu read=%zu %s\n",
                         static_cast<unsigned long long>(fields), cursor, reason);
        failed = true;
    }

    bool ReferenceSession::load(const char *path)
    {
        std::ifstream in(path);
        std::string line;
        if (!std::getline(in, line) || line != header)
            return false;
        while (std::getline(in, line))
        {
            std::istringstream row(line);
            std::string extra;
            if (line.starts_with("end "))
            {
                std::string end;
                size_t count;
                return (row >> end >> recordedFields >> count) && !(row >> extra) && count == reads.size() &&
                       (reads.empty() || reads.back().field <= recordedFields) && in.peek() == EOF;
            }
            Read entry{};
            std::string hex;
            if (!(row >> entry.field >> entry.source >> hex) || (row >> extra) ||
                (!reads.empty() && reads.back().field > entry.field) || (hex.size() != 8 && hex.size() != 16))
                return false;
            entry.size = hex.size() / 2;
            for (size_t i = 0; i < entry.size; ++i)
            {
                const char *p = hex.data() + i * 2;
                const auto result = std::from_chars(p, p + 2, entry.bytes[i], 16);
                if (result.ec != std::errc{} || result.ptr != p + 2)
                    return false;
            }
            reads.push_back(entry);
        }
        return false;
    }

    void ReferenceSession::exchange(const char *source, void *data, size_t size) noexcept
    {
        if (replay)
        {
            if (cursor >= reads.size() || reads[cursor].field != fields ||
                reads[cursor].source != source || reads[cursor].size != size)
            {
                fail("unexpected clock read");
                std::memset(data, 0, size);
                return;
            }
            std::memcpy(data, reads[cursor].bytes.data(), size);
        }
        if (clockOut)
        {
            const auto *bytes = static_cast<const uint8_t *>(data);
            std::fprintf(clockOut, "%llu %s ", static_cast<unsigned long long>(fields), source);
            for (size_t i = 0; i < size; ++i)
                std::fprintf(clockOut, "%02x", unsigned(bytes[i]));
            if (std::fputc('\n', clockOut) == EOF || std::fflush(clockOut) || std::ferror(clockOut))
                fail("clock write failed");
        }
        ++cursor;
    }

    // Called under the GS frontend lock. The vblank fence retires all jobs
    // before field() consumes and resets this field's hash.
    void ReferenceSession::gs(uint32_t kind, const void *data, uint32_t size)
    {
        const uint32_t tag[] = {kind, size};
        gsHash = crc(crc(gsHash, tag, sizeof(tag)), data, size);
    }

    void ReferenceSession::field(uint64_t tick, const PresentationFrame &frame, uint32_t stride)
    {
        if (tick != fields + 1)
            fail("nonconsecutive fields");
        if (replay && cursor < reads.size() && reads[cursor].field < tick)
            fail("missing clock read");
        fields = tick;
        if (!hashes)
            return;

        const uint32_t width = frame ? frame.width : 0;
        const uint32_t height = frame ? frame.height : 0;
        if (width > stride || size_t(height) * stride * 4 > frame.pixels.size())
        {
            fail("invalid presentation size");
            return;
        }
        std::ofstream image;
        if (tick == capture)
        {
            image.open("frame.rgba", std::ios::binary);
            image.write(reinterpret_cast<const char *>(&width), 4);
            image.write(reinterpret_cast<const char *>(&height), 4);
        }
        uint32_t imageHash = crc(width, &height, sizeof(height));
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = frame.pixels.data() + size_t(y) * stride * 4;
            imageHash = crc(imageHash, row, width * 4);
            if (tick == capture)
                image.write(reinterpret_cast<const char *>(row), width * 4);
        }
        if (tick == capture)
        {
            image.close();
            if (!image)
                fail("frame write failed");
        }
        if (std::fprintf(hashes, "%llu,%08x,%08x\n", static_cast<unsigned long long>(tick), imageHash, gsHash) < 0 ||
            (tick % 60 == 0 && std::fflush(hashes)))
            fail("trace write failed");
        gsHash = 0;
    }
}
