#include "runtime/ps2_health.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace ps2x::health
{
    namespace
    {
        struct Counter
        {
            uint64_t first = 0, count = 0;
            void add(uint64_t tick)
            {
                if (!count)
                    first = tick;
                ++count;
            }
        };

        struct Event
        {
            const char *kind = nullptr;
            uint32_t detail = 0;
            Counter hits;
        };

        struct Program
        {
            uint64_t image = 0;
            uint32_t entry = 0;
            Counter declined, partial;
        };

        struct Unit
        {
            std::array<Program, 32> programs{};
            size_t used = 0;
            Program other;
        };

        struct Counts
        {
            uint64_t tick = 0;
            unsigned stalled = 0;
            std::array<Event, 64> events{};
            Unit vu0, vu1;
        };

        Counts counts;
        std::mutex mutex;
        std::FILE *file = nullptr;
        Clock::time_point nextSample;

        void snapshot(const char *phase)
        {
            Counts copy;
            {
                std::lock_guard lock(mutex);
                copy = counts;
            }
            const auto row = [&](const char *kind, const Counter &c, const char *format, auto... detail) {
                if (!c.count)
                    return;
                std::fprintf(file, "%s,%llu,%s,%llu,%llu,", phase, static_cast<unsigned long long>(copy.tick),
                             kind, static_cast<unsigned long long>(c.count), static_cast<unsigned long long>(c.first));
                std::fprintf(file, format, detail...);
            };
            for (const auto &event : copy.events)
                row(event.kind, event.hits, "0x%x,,\n", event.detail);
            const auto unit = [&](const Unit &u, const char *declined, const char *partial) {
                for (size_t i = 0; i < u.used; ++i)
                {
                    const auto &p = u.programs[i];
                    const auto image = static_cast<unsigned long long>(p.image);
                    row(declined, p.declined, ",%016llx,0x%x\n", image, p.entry);
                    row(partial, p.partial, ",%016llx,0x%x\n", image, p.entry);
                }
                row(declined, u.other.declined, "%s,,\n", "other");
                row(partial, u.other.partial, "%s,,\n", "other");
            };
            unit(copy.vu0, "vu0.declined", "vu0.partial");
            unit(copy.vu1, "vu1.declined", "vu1.partial");
            // End marker also records quiet seconds and incomplete final writes.
            std::fprintf(file, "%s,%llu,,,,,,\n", phase, static_cast<unsigned long long>(copy.tick));
            std::fflush(file);
        }
    }

    void start()
    {
        const char *path = std::getenv("PS2X_HEALTH_LOG");
        if (!path || !*path || file)
            return;
        file = std::fopen(path, "w");
        if (!file)
        {
            std::perror("[health] cannot open PS2X_HEALTH_LOG");
            return;
        }
        std::fputs("phase,field,kind,count,first,detail,image,entry\n", file);
        counts = {};
        nextSample = Clock::now() + std::chrono::seconds(1);
        active.store(true, std::memory_order_relaxed);
    }

    void poll(Clock::time_point now)
    {
        if (file && now >= nextSample)
        {
            snapshot("sample");
            nextSample = now + std::chrono::seconds(1);
        }
    }

    void finish()
    {
        if (!file)
            return;
        active.store(false, std::memory_order_relaxed);
        snapshot("total");
        std::fclose(file);
        file = nullptr;
    }

    void field(uint64_t tick, bool vifStalled)
    {
        if (!enabled())
            return;
        bool prolonged;
        {
            std::lock_guard lock(mutex);
            counts.tick = tick;
            counts.stalled = vifStalled ? counts.stalled + 1 : 0;
            prolonged = counts.stalled == 3;
        }
        if (prolonged)
            hit("vif1.stall");
    }

    void hit(const char *kind, uint32_t detail)
    {
        if (!enabled())
            return;
        std::lock_guard lock(mutex);
        for (auto &event : counts.events)
        {
            if (!event.kind)
            {
                event.kind = kind;
                event.detail = detail;
            }
            if (std::strcmp(event.kind, kind) == 0)
            {
                event.hits.add(counts.tick);
                return;
            }
        }
    }

    void aot(bool vu0, bool entered, uint64_t image, uint32_t entry)
    {
        if (!enabled())
            return;
        std::lock_guard lock(mutex);
        Unit &unit = vu0 ? counts.vu0 : counts.vu1;
        size_t i = 0;
        while (i < unit.used && (unit.programs[i].image != image || unit.programs[i].entry != entry))
            ++i;
        if (i == unit.used && i < unit.programs.size())
            unit.programs[unit.used++] = {image, entry};
        auto &p = i < unit.used ? unit.programs[i] : unit.other;
        (entered ? p.partial : p.declined).add(counts.tick);
    }
}
