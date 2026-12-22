#pragma once

#include "iop_cpu.h"

#include <cstddef>
#include <cstdint>
#include <map>

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopThreadState : uint8_t
    {
        Dormant,
        Ready,
        Running,
        Sleep,
        Delay,
        Semaphore,
        EventFlag,
        Suspended,
        Dead,
    };

    struct IopThread
    {
        int id = 0;
        IopThreadState state = IopThreadState::Dormant;
        IopCpuState cpu;
        uint32_t entry = 0;
        uint32_t stackBase = 0;
        uint32_t stackSize = 0;
        uint32_t priority = 0x40;
        uint32_t initialPriority = 0x40;
        uint32_t option = 0;
        uint32_t attr = 0;
        uint64_t wakeCycle = 0;
        int waitId = 0;
        uint32_t waitBits = 0;
        uint32_t waitMode = 0;
        uint32_t waitResultAddress = 0;
        int wakeupCount = 0;
        bool exitedExplicitly = false;
        uint64_t instructionsRun = 0; // diagnostics: instructions executed in this thread's slices
    };

    class IopKernel
    {
    public:
        explicit IopKernel(IopMemory &memory) noexcept;

        void reset();

        [[nodiscard]] bool dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);
        [[nodiscard]] bool dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchEventImport(uint16_t ordinal, IopCpuState &cpu);

        [[nodiscard]] int createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits);
        [[nodiscard]] bool setInternalEventFlag(int id, uint32_t bits);

        // Loader-owned context: module_start may block on ordinary IOP workers.
        [[nodiscard]] int createModuleStartThread(uint32_t entry, uint32_t gp,
            uint32_t argc, uint32_t argv);
        // borrowedStackTop != 0: run on that stack (owned by a sleeping server thread; never freed here).
        [[nodiscard]] int createRpcCallThread(uint32_t entry, uint32_t gp,
            uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t borrowedStackTop = 0u);
        // Priority of the next RPC call thread (0 = the default). sifman runs an RPC handler on the server
        // thread that sleeps in sceSifRpcLoop, so the handler must have that thread's priority: a driver's
        // lower-priority workers then cannot pre-empt it, exactly as on the console.
        void setRpcCallPriority(uint32_t priority) noexcept { m_rpcCallPriority = priority; }
        [[nodiscard]] const IopThread *findThread(int id) const noexcept;
        void releaseModuleStartThread(int id);
        void suspendModuleStartThread(int id) noexcept;
        [[nodiscard]] int currentThreadId() const noexcept;
        void restoreCurrentThread(int id) noexcept;

        void sleepCurrent(IopCpuState &cpu);
        void delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu);

        [[nodiscard]] IopThread *beginNextReady(uint64_t currentCycle);
        // A failed ready scan proves that no thread can run before this cycle.
        // Zero means unknown, including after any change to the thread set or state.
        [[nodiscard]] uint64_t idleUntil() const noexcept { return m_idleUntil; }
        void endTimeslice(IopThread &thread, uint32_t returnSentinel);
        void cleanupDeadThreads();
        void terminateThreadsInRange(uint32_t base, uint32_t size);

        [[nodiscard]] size_t threadCount() const noexcept { return m_threads.size(); }
        [[nodiscard]] const std::map<int, IopThread> &threads() const noexcept { return m_threads; }

    private:
        struct Semaphore
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            int current = 0;
            int maximum = 1;
        };

        struct EventFlag
        {
            int id = 0;
            uint32_t bits = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
        };

        [[nodiscard]] bool referThreadStatus(int id, uint32_t outputAddress);
        void wakeOneSemaphore(int id);
        [[nodiscard]] static bool eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode);
        void wakeEventWaiters(EventFlag &event);

        void invalidateIdle() noexcept { m_idleUntil = 0u; }

        IopMemory &m_memory;
        uint64_t m_idleUntil = 0u;
        std::map<int, IopThread> m_threads;
        std::map<int, Semaphore> m_semaphores;
        std::map<int, EventFlag> m_eventFlags;
        uint32_t m_nextThreadId = 1;
        uint32_t m_rpcCallPriority = 0u;
        uint32_t m_nextSemaphoreId = 1;
        uint32_t m_nextEventFlagId = 1;
        IopThread *m_currentThread = nullptr;
    };
}
