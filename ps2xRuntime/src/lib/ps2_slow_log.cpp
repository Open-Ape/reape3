#include "runtime/ps2_slow_log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ps2x::slowlog
{
    namespace
    {
        constexpr unsigned kThreads = static_cast<unsigned>(Thread::Count);
        constexpr unsigned kWaits = static_cast<unsigned>(Wait::Count);
        constexpr double kFullSpeed = 57.0; // fields per second; below it a second counts as slow

        using Counter = std::atomic<uint64_t>;
        std::array<std::array<Counter, kWaits>, kThreads> g_wait{};
        std::array<Counter, kThreads> g_work{};
        std::array<std::atomic<void *>, kThreads> g_handle{};
        std::atomic<const char *> g_cause{""};
        thread_local Thread t_thread = Thread::Other;

        uint64_t ns(std::chrono::steady_clock::duration time)
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(time).count());
        }

        struct Totals
        {
            std::array<std::array<uint64_t, kWaits>, kThreads> wait{};
            std::array<uint64_t, kThreads> work{}, cpu{};
            uint64_t processCpu = 0, systemBusy = 0, systemAll = 0;
        };

        Totals read()
        {
            Totals now;
            for (unsigned t = 0; t < kThreads; ++t)
            {
                for (unsigned w = 0; w < kWaits; ++w)
                    now.wait[t][w] = g_wait[t][w].load(std::memory_order_relaxed);
                now.work[t] = g_work[t].load(std::memory_order_relaxed);
            }
#if defined(_WIN32)
            const auto value = [](const FILETIME &f)
            { return ((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 100u; };
            FILETIME created, exited, kernel, user, idle;
            for (unsigned t = 0; t < kThreads; ++t)
                if (HANDLE handle = g_handle[t].load(std::memory_order_acquire);
                    handle && GetThreadTimes(handle, &created, &exited, &kernel, &user))
                    now.cpu[t] = value(kernel) + value(user);
            if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
                now.processCpu = value(kernel) + value(user);
            if (GetSystemTimes(&idle, &kernel, &user)) // kernel time includes idle time
            {
                now.systemAll = value(kernel) + value(user);
                now.systemBusy = now.systemAll - value(idle);
            }
#endif
            return now;
        }
    }

    bool enabled()
    {
        static const bool on = []
        {
            const char *value = std::getenv("PS2X_SLOW_LOG");
            return value && *value;
        }();
        return on;
    }

    void enterThread(Thread thread)
    {
        if (!enabled() || t_thread == thread)
            return;
        t_thread = thread;
#if defined(_WIN32)
        HANDLE handle = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                            THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0))
            if (HANDLE old = g_handle[static_cast<unsigned>(thread)].exchange(handle, std::memory_order_acq_rel))
                CloseHandle(old);
#endif
    }

    void addWait(Wait kind, std::chrono::steady_clock::duration time)
    {
        g_wait[static_cast<unsigned>(t_thread)][static_cast<unsigned>(kind)].fetch_add(ns(time), std::memory_order_relaxed);
    }

    void addWork(Thread thread, std::chrono::steady_clock::duration time)
    {
        g_work[static_cast<unsigned>(thread)].fetch_add(ns(time), std::memory_order_relaxed);
    }

    const char *classify(const Sample &s)
    {
        if (s.wall <= 0 || s.fields * 1000.0 / s.wall >= kFullSpeed)
            return "";
        const double eeBusy = std::max(0.0, s.wall - s.pace - s.idle - s.eeVif1 - s.eeGs);
        // Follow the wait to the thread that kept the others waiting.
        const double vif1Own = std::max(0.0, s.vif1Busy - s.vif1Gs);
        const bool vif1ForGs = s.vif1Busy > 0 && s.vif1Gs > vif1Own;
        const double gs = s.eeGs + (vif1ForGs ? s.eeVif1 : 0.0);
        const double vif1 = vif1ForGs ? 0.0 : s.eeVif1;
        // A busy thread that received little processor time was held up from outside.
        const auto starved = [](double busy, double cpu) { return busy > 0 && cpu > 0 && cpu < busy * 0.7; };
        if (eeBusy >= vif1 && eeBusy >= gs)
            return starved(eeBusy, s.eeCpu) ? "other programs are using the CPU" : "game code (EE)";
        if (vif1 >= gs)
            return starved(vif1Own, s.vif1Cpu) ? "other programs are using the CPU" : "3D geometry (VU1)";
        return starved(s.gsBusy, s.gsCpu) ? "the graphics card" : "graphics commands (GS)";
    }

    const char *currentCause()
    {
        return g_cause.load(std::memory_order_relaxed);
    }

    void field(uint64_t tick)
    {
        if (!enabled())
            return;
        enterThread(Thread::Ee);
        using Clock = std::chrono::steady_clock;
        static std::FILE *file = []
        {
            std::FILE *out = std::fopen(std::getenv("PS2X_SLOW_LOG"), "w");
            if (out)
                std::fputs("field,wall_ms,fields,hz,longest_ms,ee_busy,ee_cpu,ee_wait_vif1,ee_wait_gs,ee_pace,ee_idle,"
                           "vif1_busy,vif1_cpu,vif1_wait_gs,gs_busy,gs_cpu,process_cpu,pc_cpu_pct,cause\n", out);
            return out;
        }();
        static Clock::time_point windowStart = Clock::now(), lastField = windowStart;
        static uint64_t windowTick = tick;
        static double longest = 0;
        static Totals before = read();
        const auto now = Clock::now();
        longest = std::max(longest, static_cast<double>(ns(now - lastField)) / 1e6);
        lastField = now;
        if (now - windowStart < std::chrono::seconds(1))
            return;
        const Totals after = read();
        const auto ms = [](uint64_t a, uint64_t b) { return static_cast<double>(b - a) / 1e6; };
        const auto wait = [&](Thread t, Wait w)
        {
            const auto i = static_cast<unsigned>(t), k = static_cast<unsigned>(w);
            return ms(before.wait[i][k], after.wait[i][k]);
        };
        const auto cpu = [&](Thread t)
        { return ms(before.cpu[static_cast<unsigned>(t)], after.cpu[static_cast<unsigned>(t)]); };
        const auto work = [&](Thread t)
        { return ms(before.work[static_cast<unsigned>(t)], after.work[static_cast<unsigned>(t)]); };
        Sample s;
        s.wall = static_cast<double>(ns(now - windowStart)) / 1e6;
        s.fields = static_cast<double>(tick - windowTick);
        s.pace = wait(Thread::Ee, Wait::Pace);
        s.idle = wait(Thread::Ee, Wait::Idle);
        s.eeVif1 = wait(Thread::Ee, Wait::Vif1);
        s.eeGs = wait(Thread::Ee, Wait::Gs);
        s.vif1Gs = wait(Thread::Vif1, Wait::Gs);
        s.vif1Busy = work(Thread::Vif1);
        s.gsBusy = work(Thread::Gs);
        s.eeCpu = cpu(Thread::Ee);
        s.vif1Cpu = cpu(Thread::Vif1);
        s.gsCpu = cpu(Thread::Gs);
        const char *cause = classify(s);
        g_cause.store(cause, std::memory_order_relaxed);
        if (file)
        {
            const double all = ms(before.systemAll, after.systemAll);
            std::fprintf(file, "%llu,%.1f,%.0f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%s\n",
                         static_cast<unsigned long long>(tick), s.wall, s.fields, s.fields * 1000.0 / s.wall, longest,
                         std::max(0.0, s.wall - s.pace - s.idle - s.eeVif1 - s.eeGs), s.eeCpu, s.eeVif1, s.eeGs, s.pace,
                         s.idle, s.vif1Busy, s.vif1Cpu, s.vif1Gs, s.gsBusy, s.gsCpu,
                         ms(before.processCpu, after.processCpu),
                         all > 0 ? ms(before.systemBusy, after.systemBusy) / all * 100.0 : 0.0, cause);
            std::fflush(file);
        }
        windowStart = now;
        windowTick = tick;
        longest = 0;
        before = after;
    }
}
