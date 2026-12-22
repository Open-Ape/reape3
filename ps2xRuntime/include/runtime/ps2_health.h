#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

// PS2X_HEALTH_LOG=<file>. A process runs one play session. Only the host loop
// touches the file. Producers report literals and numbers, never guest strings.
namespace ps2x::health
{
    using Clock = std::chrono::steady_clock;
    inline std::atomic<bool> active{false};
    inline bool enabled() { return active.load(std::memory_order_relaxed); }

    void start();
    void field(uint64_t tick, bool vifStalled);
    void poll(Clock::time_point now);
    void finish();

    void hit(const char *kind, uint32_t detail = 0);
    void aot(bool vu0, bool entered, uint64_t image, uint32_t entry);
}
