#include "runtime/ps2_reference.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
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

    // film.bin is a list of records, numbers in little endian.
    //   'K': u32 field, channel, CHCR, MADR, QWC, TADR, ASR0, ASR1, number of pages; for every page u32 address and 4,096 bytes.
    //        The pages are the ones that this list reads and whose content is new for the reader of the file. Addresses from
    //        0x02000000 on are the scratchpad.
    //   'S': u32 field; u64 PMODE, SMODE2, DISPFB1, DISPLAY1, DISPFB2, DISPLAY2 and the sum of the GS's memory at the moment
    //        when the field is shown: for each u64 of the 4 MB, sum = (sum ^ word) * 0x100000001B3, starting with 0.
    // The kind is a u32 as well. film/end/vram.bin is the GS's memory at the last 'S'.
    struct PictureRecorder::Film
    {
        static constexpr uint32_t kPage = 4096u;
        uint64_t first = 0, end = 0;
        std::FILE *out = nullptr;
        std::vector<uint8_t> known; // main memory and behind it the scratchpad, as the reader has them
        std::mutex mutex;

        void number(uint32_t value) { std::fwrite(&value, 4, 1, out); }
        void wide(uint64_t value) { std::fwrite(&value, 8, 1, out); }
    };

    void PictureRecorder::install(PS2Memory &memory, VU1Interpreter &vu1)
    {
        const char *fields = setting("PS2X_PICTURE_AT"), *folder = setting("PS2X_PICTURE_DIR"), *film = setting("PS2X_PICTURE_FILM");
        if ((!fields && !film) || !folder || active)
            return;
        active = new PictureRecorder(memory, vu1); // lives as long as the program
        active->root = folder;
        if (film)
        {
            char *end = nullptr;
            active->film = new Film;
            active->film->first = std::strtoull(film, &end, 10);
            active->film->end = active->film->first + (*end == ':' ? std::strtoull(end + 1, nullptr, 10) : 1u);
        }
        for (const char *p = fields ? fields : ""; *p;)
        {
            char *end = nullptr;
            active->at.push_back(std::strtoull(p, &end, 10));
            p = end == p ? "" : (*end == ',' ? end + 1 : end);
        }
    }

    std::string PictureRecorder::folder(const char *name, unsigned n) const
    {
        const auto path = std::filesystem::path(root) / std::to_string(at[next]) / (name + std::to_string(n));
        std::filesystem::create_directories(path);
        return path.string() + "/";
    }

    void PictureRecorder::state(const std::string &path, const std::string &first) const
    {
        std::FILE *f = std::fopen((path + "state.json").c_str(), "w");
        if (!f)
            return;
        const GSRegisters &g = memory.gs();
        const VIFRegisters &v = memory.vif1_regs;
        const VU1State &u = vu1.state();
        const auto word = [](float x) { uint32_t w; std::memcpy(&w, &x, 4); return w; };
        const auto quad = [&](const float *x) { std::fprintf(f, "[\"%08x\",\"%08x\",\"%08x\",\"%08x\"]", word(x[0]), word(x[1]), word(x[2]), word(x[3])); };
        std::fprintf(f, "{\n%s,\n\"field\": %llu,\n\"gs\": {", first.c_str(), static_cast<unsigned long long>(g.vsyncTick.load()));
        for (unsigned i = 0; i < 0x63; ++i)
            std::fprintf(f, "%s\"%02x\":\"%016llx\"", i ? "," : "", i, static_cast<unsigned long long>(gsWritten[i]));
        std::fprintf(f, "},\n\"gs_privileged\": {\"pmode\":\"%llx\",\"smode1\":\"%llx\",\"smode2\":\"%llx\",\"dispfb1\":\"%llx\",\"display1\":\"%llx\","
                        "\"dispfb2\":\"%llx\",\"display2\":\"%llx\",\"bgcolor\":\"%llx\",\"csr\":\"%llx\"},\n",
                     static_cast<unsigned long long>(g.pmode), static_cast<unsigned long long>(g.smode1), static_cast<unsigned long long>(g.smode2),
                     static_cast<unsigned long long>(g.dispfb1), static_cast<unsigned long long>(g.display1), static_cast<unsigned long long>(g.dispfb2),
                     static_cast<unsigned long long>(g.display2), static_cast<unsigned long long>(g.bgcolor), static_cast<unsigned long long>(g.csr.load()));
        std::fprintf(f, "\"vif1\": {\"stat\":%u,\"mark\":%u,\"cycle\":%u,\"mode\":%u,\"num\":%u,\"mask\":%u,\"code\":%u,\"itops\":%u,\"base\":%u,\"ofst\":%u,"
                        "\"tops\":%u,\"itop\":%u,\"top\":%u,\"row\":[%u,%u,%u,%u],\"col\":[%u,%u,%u,%u]},\n",
                     v.stat, v.mark, v.cycle, v.mode, v.num, v.mask, v.code, v.itops, v.base, v.ofst, v.tops, v.itop, v.top,
                     v.row[0], v.row[1], v.row[2], v.row[3], v.col[0], v.col[1], v.col[2], v.col[3]);
        std::fprintf(f, "\"vu1\": {\"vf\": [");
        for (unsigned i = 0; i < 32; ++i)
        {
            std::fprintf(f, i ? "," : "");
            quad(u.vf[i]);
        }
        std::fprintf(f, "],\n\"vi\": [");
        for (unsigned i = 0; i < 16; ++i)
            std::fprintf(f, "%s%u", i ? "," : "", static_cast<unsigned>(u.vi[i]) & 0xFFFFu);
        std::fprintf(f, "],\n\"acc\": ");
        quad(u.acc);
        std::fprintf(f, ",\"q\":\"%08x\",\"p\":\"%08x\",\"i\":\"%08x\",\"r\":\"%08x\",\"pc\":%u,\"mac\":%u,\"clip\":%u,\"status\":%u}\n}\n",
                     word(u.q), word(u.p), word(u.i), u.r, u.pc, u.mac, u.clip, u.status);
        std::fclose(f);
    }

    namespace
    {
        void put(const std::string &path, const void *data, size_t size)
        {
            std::ofstream(path, std::ios::binary).write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
        }
    }

    void PictureRecorder::kick(uint32_t channel, uint32_t chcr, uint32_t madr, uint32_t qwc, uint32_t tadr, uint32_t asr0, uint32_t asr1)
    {
        const uint64_t tick = memory.gs().vsyncTick.load(std::memory_order_acquire);
        const Kick registers{channel, chcr, madr, qwc, tadr, asr0, asr1};
        if (film && tick >= film->first && tick < film->end)
            film_kick(tick, registers);
        if (next >= at.size() || tick < at[next] || tick >= at[next] + 2u || kicks >= 24u)
            return;
        snapshot(folder("kick", kicks++), registers);
    }

    void PictureRecorder::snapshot(const std::string &path, const Kick &kick) const
    {
        put(path + "ram.bin", memory.getRDRAM(), PS2_RAM_SIZE);
        put(path + "scratchpad.bin", memory.getScratchpad(), PS2_SCRATCHPAD_SIZE);
        put(path + "vu1_data.bin", memory.getVU1Data(), PS2_VU1_DATA_SIZE);
        put(path + "vu1_code.bin", memory.getVU1Code(), PS2_VU1_CODE_SIZE);
        put(path + "vram.bin", memory.getGSVRAM(), PS2_GS_VRAM_SIZE);
        char dma[200];
        std::snprintf(dma, sizeof dma, "\"dma\": {\"channel\":%u,\"chcr\":%u,\"madr\":%u,\"qwc\":%u,\"tadr\":%u,\"asr0\":%u,\"asr1\":%u}",
                      kick.channel, kick.chcr, kick.madr, kick.qwc, kick.tadr, kick.asr0, kick.asr1);
        state(path, dma);
    }

    void PictureRecorder::film_kick(uint64_t tick, const Kick &kick)
    {
        Film &f = *film;
        const std::scoped_lock lock(f.mutex);
        const uint8_t *ram = memory.getRDRAM(), *scratchpad = memory.getScratchpad();
        if (!f.out)
        {
            std::filesystem::create_directories(std::filesystem::path(root) / "film/start");
            snapshot(root + "/film/start/", kick);
            f.out = std::fopen((root + "/film/film.bin").c_str(), "wb");
            if (!f.out)
            {
                f.end = 0u;
                return;
            }
            f.known.assign(ram, ram + PS2_RAM_SIZE);
            f.known.insert(f.known.end(), scratchpad, scratchpad + PS2_SCRATCHPAD_SIZE);
        }

        // The pages that the transfer reads, found the way the DMA controller goes through the list.
        std::set<uint32_t> pages;
        const auto inScratchpad = [](uint32_t a) { return (a & 0x80000000u) != 0u || (a & 0xF0000000u) == 0x70000000u; };
        const auto touch = [&](uint32_t address, uint64_t size) {
            const bool s = inScratchpad(address);
            const uint32_t mask = (s ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE) - 1u, base = s ? PS2_RAM_SIZE : 0u;
            const uint64_t end = (address & mask) + size;
            for (uint64_t at = address & mask & ~(Film::kPage - 1u); at < end; at += Film::kPage)
                pages.insert(base + (static_cast<uint32_t>(at) & mask));
        };
        touch(kick.madr, uint64_t(kick.qwc) * 16u);
        if ((kick.chcr >> 2 & 3u) == 1u)
        {
            uint32_t callers[2]{kick.asr0, kick.asr1}, at = kick.tadr;
            unsigned depth = kick.chcr >> 4 & 3u;
            bool last = false;
            for (unsigned tags = 0; tags < 1u << 20 && !last; ++tags)
            {
                const bool s = inScratchpad(at);
                uint64_t tag;
                std::memcpy(&tag, (s ? scratchpad : ram) + (at & ((s ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE) - 1u) & ~15u), sizeof tag);
                touch(at & ~15u, 16u);
                const uint32_t size = static_cast<uint32_t>(tag & 0xFFFFu) * 16u, address = static_cast<uint32_t>(tag >> 32), after = at + 16u;
                uint32_t data = after;
                last = (tag & 0x80000000u) != 0u && (kick.chcr & 0x80u) != 0u;
                switch (tag >> 28 & 7u)
                {
                case 0: data = address; last = true; break;             // refe
                case 1: at = after + size; break;                       // cnt
                case 2: at = address; break;                            // next
                case 3: case 4: data = address; at = after; break;      // ref, refs
                case 5:                                                 // call
                    if (depth < 2u)
                        callers[depth++] = after + size;
                    at = address;
                    break;
                case 6:                                                 // ret
                    if (depth)
                        at = callers[--depth];
                    else
                        last = true;
                    break;
                default: last = true; break;                            // end
                }
                touch(data, size);
            }
        }

        std::vector<uint32_t> changed;
        const auto current = [&](uint32_t page) { return page < PS2_RAM_SIZE ? ram + page : scratchpad + (page - PS2_RAM_SIZE); };
        for (const uint32_t page : pages)
            if (std::memcmp(f.known.data() + page, current(page), Film::kPage) != 0)
                changed.push_back(page);
        for (const uint32_t value : {uint32_t{'K'}, static_cast<uint32_t>(tick), kick.channel, kick.chcr, kick.madr, kick.qwc, kick.tadr,
                                     kick.asr0, kick.asr1, static_cast<uint32_t>(changed.size())})
            f.number(value);
        for (const uint32_t page : changed)
        {
            f.number(page);
            std::fwrite(current(page), 1, Film::kPage, f.out);
            std::memcpy(f.known.data() + page, current(page), Film::kPage);
        }
    }

    void PictureRecorder::film_field(uint64_t tick)
    {
        Film &f = *film;
        const std::scoped_lock lock(f.mutex);
        if (!f.out)
            return;
        const GSRegisters &g = memory.gs();
        const uint8_t *vram = memory.getGSVRAM();
        uint64_t sum = 0;
        for (size_t at = 0; at < PS2_GS_VRAM_SIZE; at += 8)
        {
            uint64_t word;
            std::memcpy(&word, vram + at, 8);
            sum = (sum ^ word) * 0x100000001B3ull;
        }
        f.number('S');
        f.number(static_cast<uint32_t>(tick));
        for (const uint64_t value : {g.pmode, g.smode2, g.dispfb1, g.display1, g.dispfb2, g.display2, sum})
            f.wide(value);
        if (tick < f.end)
            return;
        std::fclose(f.out);
        f.out = nullptr;
        f.end = 0u;
        std::filesystem::create_directories(std::filesystem::path(root) / "film/end");
        put(root + "/film/end/vram.bin", vram, PS2_GS_VRAM_SIZE);
        std::fprintf(stderr, "[film] recorded up to field %llu\n", static_cast<unsigned long long>(tick));
    }

    void PictureRecorder::field(uint64_t tick, const PresentationFrame &frame, uint32_t stride)
    {
        if (film)
            film_field(tick);
        if (next >= at.size() || tick < at[next] + 2u)
            return;
        const std::string path = folder("shown", shown);
        put(path + "vram.bin", memory.getGSVRAM(), PS2_GS_VRAM_SIZE);
        std::ofstream image(path + "picture.rgba", std::ios::binary); // width, height, rows of RGBA
        image.write(reinterpret_cast<const char *>(&frame.width), 4);
        image.write(reinterpret_cast<const char *>(&frame.height), 4);
        for (uint32_t y = 0; y < frame.height && size_t(y + 1) * stride * 4 <= frame.pixels.size(); ++y)
            image.write(reinterpret_cast<const char *>(frame.pixels.data() + size_t(y) * stride * 4), std::streamsize(frame.width) * 4);
        state(path, "\"kicks\": " + std::to_string(kicks));
        if (++shown == 3u)
        {
            ++next;
            kicks = shown = 0;
        }
    }
}
