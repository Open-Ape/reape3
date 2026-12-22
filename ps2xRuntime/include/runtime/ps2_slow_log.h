#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

// PS2X_SLOW_LOG=<file> writes one line per host second: the speed and where the time went.
// It reads host clocks only and never changes what the guest sees. Off without the variable.
namespace ps2x::slowlog
{
    enum class Thread : unsigned
    {
        Ee,
        Vif1,
        Gs,
        Other,
        Count
    };

    enum class Wait : unsigned
    {
        Pace,  // ahead of schedule
        Idle,  // guest idle, waiting for its next event
        Vif1,  // for the VIF1 and VU1 worker
        Gs,    // for the GS worker
        Count
    };

    bool enabled();
    // Names the calling thread, so its waits and processor time are counted separately.
    void enterThread(Thread thread);
    void addWait(Wait kind, std::chrono::steady_clock::duration time);
    void addWork(Thread thread, std::chrono::steady_clock::duration time);
    // Called on the EE thread once per field.
    void field(uint64_t tick);
    // The cause of the last slow second in plain words, or an empty string at full speed.
    const char *currentCause();

    // One second of measurements, in milliseconds. A busy time includes any preemption.
    struct Sample
    {
        double wall = 0, fields = 0;
        double pace = 0, idle = 0, eeVif1 = 0, eeGs = 0, vif1Gs = 0;
        double vif1Busy = 0, gsBusy = 0;
        double eeCpu = 0, vif1Cpu = 0, gsCpu = 0; // processor time the threads really received
    };
    const char *classify(const Sample &sample);

    class ScopedWait
    {
    public:
        explicit ScopedWait(Wait kind) : m_kind(kind), m_on(enabled())
        {
            if (m_on)
                m_start = std::chrono::steady_clock::now();
        }
        ~ScopedWait()
        {
            if (m_on)
                addWait(m_kind, std::chrono::steady_clock::now() - m_start);
        }
        ScopedWait(const ScopedWait &) = delete;
        ScopedWait &operator=(const ScopedWait &) = delete;

    private:
        Wait m_kind;
        bool m_on;
        std::chrono::steady_clock::time_point m_start;
    };

    class ScopedWork
    {
    public:
        explicit ScopedWork(Thread thread) : m_thread(thread), m_on(enabled())
        {
            if (m_on)
                m_start = std::chrono::steady_clock::now();
        }
        ~ScopedWork()
        {
            if (m_on)
                addWork(m_thread, std::chrono::steady_clock::now() - m_start);
        }
        ScopedWork(const ScopedWork &) = delete;
        ScopedWork &operator=(const ScopedWork &) = delete;

    private:
        Thread m_thread;
        bool m_on;
        std::chrono::steady_clock::time_point m_start;
    };
}
