#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "runtime/ee_scheduler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace ps2_syscalls;

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_EVF_COND = -421;

    constexpr uint32_t WEF_OR = 1u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;

    struct Ps2EventFlagInfo
    {
        uint32_t attr;
        uint32_t option;
        uint32_t initBits;
        uint32_t currBits;
        int32_t numThreads;
        int32_t reserved1;
        int32_t reserved2;
    };

    static_assert(sizeof(Ps2EventFlagInfo) == 28u, "Unexpected Ps2EventFlagInfo layout.");

    struct TestEnv
    {
        std::vector<uint8_t> rdram;
        PS2Runtime runtime;

        TestEnv() : rdram(PS2_RAM_SIZE, 0u)
        {
        }
    };

    std::atomic<uint32_t> g_lastIntcArg{0u};
    constexpr uint32_t kIdleVSyncWaitPc = 0x00160000u;
    constexpr uint32_t kVSyncWaitPc = 0x00160100u;
    constexpr uint32_t kVSyncResumePc = 0x00160110u;
    constexpr uint32_t kIrqWaitPc = 0x00160200u;
    constexpr uint32_t kIrqResumePc = 0x00160210u;
    constexpr uint32_t kIntcHandlerPc = 0x00160220u;
    constexpr uint32_t kIrqStackWaitPc = 0x00160230u;
    constexpr uint32_t kIrqStackResumePc = 0x00160240u;
    constexpr uint32_t kIrqStackHandlerPc = 0x00160250u;
    constexpr uint32_t kIrqRegistrationSp = 0x001E0000u;
    constexpr uint32_t kIrqRegistrationGuardAddr = kIrqRegistrationSp - 16u;
    constexpr uint32_t kISemaWaitPc = 0x00160300u;
    constexpr uint32_t kISemaResumePc = 0x00160310u;
    constexpr uint32_t kISemaDriverPc = 0x00160320u;
    constexpr uint32_t kISemaHandlerPc = 0x00160330u;
    constexpr uint32_t kEventWaitPc = 0x00160400u;
    constexpr uint32_t kEventResumePc = 0x00160410u;
    constexpr uint32_t kEventProducerPc = 0x00160420u;
    constexpr uint32_t kTimer2WaitPc = 0x00160500u;
    constexpr uint32_t kTimer2ResumePc = 0x00160510u;
    constexpr uint32_t kTimer2HandlerPc = 0x00160520u;
    constexpr uint32_t kInvocationQueuePc = 0x00160530u;
    constexpr uint32_t kInvocationQueueResumePc = 0x00160540u;
    constexpr uint32_t kInvocationQueueHandlerPc = 0x00160550u;

    constexpr uint32_t kTimer2Count = 0x10001000u;
    constexpr uint32_t kTimer2Mode = 0x10001010u;
    constexpr uint32_t kTimer2Compare = 0x10001020u;
    constexpr uint32_t kTimerModeBusClockDiv256 = 2u;
    constexpr uint32_t kTimerModeCue = 1u << 7u;
    constexpr uint32_t kTimerModeCmpe = 1u << 8u;
    constexpr uint32_t kTimerModeEquf = 1u << 10u;

    constexpr uint32_t kVSyncFlagAddr = 0x1800u;
    constexpr uint32_t kVSyncTickAddr = 0x1810u;
    constexpr uint32_t kEventResultAddr = 0x1820u;

    std::vector<int> g_dispatchTrace;
    int g_testSemaphoreId = 0;
    int g_testEventFlagId = 0;
    int32_t g_resumedResult = 0;
    uint32_t g_vsyncFlag = 0;
    uint64_t g_vsyncTick = 0;
    uint64_t g_vsyncCsr = 0;
    std::atomic<bool> g_timer2Resumed{false};
    uint32_t g_irqObservedSp = 0u;
    uint32_t g_invocationQueueRuns = 0u;
    uint32_t g_invocationQueueSp = 0u;
    bool g_invocationQueueSpChanged = false;

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context &ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(&ctx, reg));
    }

    bool callSyscall(uint32_t syscallNumber, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        return dispatchNumericSyscall(syscallNumber, rdram, ctx, runtime);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    uint64_t readGuestU64(const uint8_t *rdram, uint32_t addr)
    {
        uint64_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    template <typename Predicate>
    bool waitUntil(Predicate pred, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return pred();
    }

    void cleanupRuntime(TestEnv &env)
    {
        env.runtime.requestStop();
    }

    void idleVSyncWait(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        WaitVSyncTick(rdram, ctx, runtime, -1);
    }

    void schedulerVSyncWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.setVSyncFlag(kVSyncFlagAddr, kVSyncTickAddr);
        ctx->pc = kVSyncResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerVSyncResume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_vsyncFlag = readGuestU32(rdram, kVSyncFlagAddr);
        g_vsyncTick = readGuestU64(rdram, kVSyncTickAddr);
        g_vsyncCsr = runtime->memory().gs().csr.load(std::memory_order_acquire);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerIntcHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_dispatchTrace.push_back(2);
        g_lastIntcArg.store(getRegU32(ctx, 5), std::memory_order_relaxed);
        ctx->pc = 0u;
    }

    void schedulerIrqWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.addIrqHandler(false, 2u, kIntcHandlerPc, true, 0xCAFEu, 0u, 0u);
        ctx->pc = kIrqResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerIrqResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerIrqStackHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        g_irqObservedSp = getRegU32(ctx, 29);
        const uint64_t clobber = 0u;
        std::memcpy(rdram + g_irqObservedSp - sizeof(clobber), &clobber, sizeof(clobber));
        ctx->pc = 0u;
    }

    void schedulerIrqStackWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &scheduler = runtime->eeScheduler();
        scheduler.addIrqHandler(false,
                                2u,
                                kIrqStackHandlerPc,
                                true,
                                0u,
                                0u,
                                kIrqRegistrationSp);
        ctx->pc = kIrqStackResumePc;
        scheduler.waitVSync(scheduler.currentVSyncTick());
    }

    void schedulerIrqStackResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerISemaHandler(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
        g_dispatchTrace.push_back(4);
        ctx->pc = 0u;
    }

    void schedulerISemaDriver(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        ctx->pc = 0u;
        runtime->eeScheduler().dispatchIrq(true, 5u);
    }

    void schedulerISemaWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
        scheduler.addIrqHandler(true, 5u, kISemaHandlerPc, true, 0u, 0u, 0u);

        EeThreadCreateParams driver{};
        driver.entry = kISemaDriverPc;
        driver.stack = 0x1C000u;
        driver.stackSize = 0x1000u;
        driver.priority = 10;
        const int driverId = scheduler.createThread(driver);
        scheduler.startThread(driverId, 0u, *ctx, false);

        ctx->pc = kISemaResumePc;
        scheduler.waitSemaphore(g_testSemaphoreId);
    }

    void schedulerISemaResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(5);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerEventProducer(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        ctx->pc = 0u;
        runtime->eeScheduler().setEventFlag(g_testEventFlagId, 0x6u, false);
        runtime->eeScheduler().transferIfRequested(false);
    }

    void schedulerEventWait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testEventFlagId = scheduler.createEventFlag(0u, 0u, 0u);

        EeThreadCreateParams producer{};
        producer.entry = kEventProducerPc;
        producer.stack = 0x1D000u;
        producer.stackSize = 0x1000u;
        producer.priority = 10;
        const int producerId = scheduler.createThread(producer);
        scheduler.startThread(producerId, 0u, *ctx, false);

        ctx->pc = kEventResumePc;
        scheduler.waitEventFlag(g_testEventFlagId, 0x2u, WEF_OR | WEF_CLEAR, kEventResultAddr);
    }

    void schedulerEventResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        g_resumedResult = getRegS32(*ctx, 2);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerTimer2Handler(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        PS2Memory &memory = runtime->memory();
        memory.writeIORegister(kTimer2Mode, memory.readIORegister(kTimer2Mode) | kTimerModeEquf);
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
        ctx->pc = 0u;
    }

    void schedulerTimer2Wait(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(1);
        EeScheduler &scheduler = runtime->eeScheduler();
        g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
        scheduler.addIrqHandler(false, 11u, kTimer2HandlerPc, true, 0u, 0u, 0u);

        PS2Memory &memory = runtime->memory();
        memory.writeIORegister(kTimer2Count, 0u);
        memory.writeIORegister(kTimer2Compare, 8u);
        memory.writeIORegister(kTimer2Mode,
                               kTimerModeBusClockDiv256 | kTimerModeCue | kTimerModeCmpe | kTimerModeEquf);

        ctx->pc = kTimer2ResumePc;
        scheduler.waitSemaphore(g_testSemaphoreId);
    }

    void schedulerTimer2Resume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        g_resumedResult = getRegS32(*ctx, 2);
        g_timer2Resumed.store(true, std::memory_order_release);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void schedulerInvocationQueueHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t sp = getRegU32(ctx, 29);
        if (g_invocationQueueSp == 0u)
        {
            g_invocationQueueSp = sp;
        }
        else if (g_invocationQueueSp != sp)
        {
            g_invocationQueueSpChanged = true;
        }
        ++g_invocationQueueRuns;
        ctx->pc = 0u;
    }

    void schedulerQueueManyInvocations(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kInvocationCount = 96u;
        EeScheduler &scheduler = runtime->eeScheduler();
        for (uint32_t i = 0u; i < kInvocationCount; ++i)
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::Interrupt;
            invocation.tag = i;
            invocation.context.pc = kInvocationQueueHandlerPc;
            setRegU32(invocation.context, 31, 0u);
            scheduler.queueInvocation(std::move(invocation));
        }
        ctx->pc = kInvocationQueueResumePc;
    }

    void schedulerInvocationQueueResume(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = 0u;
        runtime->requestStop();
    }

    // Interrupts of the picture decoder. chipGame stands for the decoder library: it gives the chip a command inside a call and
    // passes a checkpoint, as every translated function does at its next call or loop.
    constexpr uint32_t kChipGamePc = 0x00160600u;
    constexpr uint32_t kChipGameReturnPc = 0x00160608u;
    constexpr uint32_t kChipCommandPc = 0x00160620u;
    constexpr uint32_t kChipHandlerPc = 0x00160640u;
    constexpr uint32_t kChipHandlerRestPc = 0x00160648u;
    constexpr uint32_t kChipSecondHandlerPc = 0x00160660u;
    constexpr uint32_t kChipMainPc = 0x00160680u;
    constexpr uint32_t kChipMainResumePc = 0x00160688u;
    constexpr uint32_t kIntcIpu = 8u;
    constexpr uint32_t kEie = 0x10000u;

    int32_t g_chipFirstResult = 0;
    uint32_t g_chipHandlerSp = 0u;
    bool g_chipLeft = false; // chipGame had to go back to the scheduler

    void giveChipCommand(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        runtime->Store32(rdram, ctx, 0x10002000u, 0x90000000u); // SETTH, which ends at once
    }

    void chipCommand(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(2);
        giveChipCommand(rdram, ctx, runtime);
        ctx->pc = getRegU32(ctx, 31);
    }

    void chipGame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipGamePc)
        {
            g_dispatchTrace.push_back(1);
            setRegU32(*ctx, 16, 0x12345678u);
            setRegU32(*ctx, 31, kChipGameReturnPc);
            if (!runtime->dispatchGuestBranch(rdram, ctx, kChipCommandPc, kChipGamePc, kChipGameReturnPc,
                                              PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                return;
            ctx->pc = kChipGameReturnPc;
            if (runtime->eeCheckpointDue(8u))
            {
                g_chipLeft = true;
                return;
            }
        }
        g_dispatchTrace.push_back(6);
        g_resumedResult = getRegS32(*ctx, 16);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void chipGameWithoutInterrupts(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->cop0_status &= ~kEie; // di
        giveChipCommand(rdram, ctx, runtime);
        giveChipCommand(rdram, ctx, runtime);
        for (int i = 0; i < 3; ++i)
            g_chipLeft = runtime->eeCheckpointDue(8u) || g_chipLeft;
        g_dispatchTrace.push_back(1);
        ctx->cop0_status |= kEie; // ei
        g_chipLeft = runtime->eeCheckpointDue(8u) || g_chipLeft;
        g_dispatchTrace.push_back(4);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void chipHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_dispatchTrace.push_back(3);
        g_lastIntcArg.store(getRegU32(ctx, 4) << 24 | getRegU32(ctx, 5) << 16 | getRegU32(ctx, 28), std::memory_order_relaxed);
        g_chipHandlerSp = getRegU32(ctx, 29);
        for (int reg = 1; reg < 31; ++reg)
            setRegU32(*ctx, reg, 0xDEADBEEFu);
        setRegU32(*ctx, 2, static_cast<uint32_t>(g_chipFirstResult));
        ctx->pc = getRegU32(ctx, 31);
    }

    void chipSecondHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_dispatchTrace.push_back(4);
        setRegU32(*ctx, 2, 0u);
        ctx->pc = getRegU32(ctx, 31);
    }

    // A handler that passes a checkpoint while the scheduler has other work.
    void chipHandlerInTwoParts(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipHandlerPc)
        {
            g_dispatchTrace.push_back(3);
            runtime->eeScheduler().postEvent(EeEvent{EeEventType::ExternalWake, 1u, 1u});
            ctx->pc = kChipHandlerRestPc;
            if (runtime->eeCheckpointDue(8u))
                return;
        }
        g_dispatchTrace.push_back(4);
        ctx->pc = getRegU32(ctx, 31);
    }

    // A loop of commands with work between them, and a handler with a loop of its own. Every checkpoint takes another number of cycles.
    constexpr uint32_t kChipLoops = 3000u;
    uint32_t g_chipCalls = 0u;

    void chipGameWithLoops(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipGamePc)
        {
            setRegU32(*ctx, 16, 0u);
            setRegU32(*ctx, 17, 0u);
        }
        ctx->pc = kChipGameReturnPc; // where the scheduler comes back to
        for (; getRegU32(ctx, 16) < kChipLoops; setRegU32(*ctx, 16, getRegU32(ctx, 16) + 1u), setRegU32(*ctx, 17, 0u))
        {
            const uint32_t i = getRegU32(ctx, 16);
            if (getRegU32(ctx, 17) == 0u && i % 3u != 0u)
                giveChipCommand(rdram, ctx, runtime);
            while (getRegU32(ctx, 17) < i % 11u)
            {
                setRegU32(*ctx, 17, getRegU32(ctx, 17) + 1u);
                if (runtime->eeCheckpointDue(1u + i * 7u % 61u))
                    return;
            }
        }
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void chipHandlerWithLoop(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipHandlerPc)
        {
            ++g_chipCalls;
            setRegU32(*ctx, 16, 0u);
        }
        ctx->pc = kChipHandlerRestPc;
        while (getRegU32(ctx, 16) < g_chipCalls % 7u)
        {
            setRegU32(*ctx, 16, getRegU32(ctx, 16) + 1u);
            if (runtime->eeCheckpointDue(5u + g_chipCalls % 23u))
                return;
        }
        setRegU32(*ctx, 2, 0u);
        ctx->pc = getRegU32(ctx, 31);
    }

    void chipHandlerWakes(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(3);
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
        g_dispatchTrace.push_back(4);
        ctx->pc = getRegU32(ctx, 31);
    }

    // Not allowed on the console either, but it must not lose anything: the handler waits, and another thread ends the wait.
    void chipHandlerWaits(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipHandlerPc)
        {
            g_dispatchTrace.push_back(3);
            ctx->pc = kChipHandlerRestPc;
            runtime->eeScheduler().waitSemaphore(g_testSemaphoreId);
        }
        g_dispatchTrace.push_back(5);
        ctx->pc = getRegU32(ctx, 31);
    }

    void chipSignaller(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_dispatchTrace.push_back(4);
        ctx->pc = 0u;
        runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, false);
        runtime->eeScheduler().transferIfRequested(false);
    }

    // The thread that gets woken: more important than the one that runs chipGame.
    void chipMain(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipMainPc)
        {
            EeScheduler &scheduler = runtime->eeScheduler();
            EeThreadCreateParams game{};
            game.entry = kChipGamePc;
            game.stack = 0x1C000u;
            game.stackSize = 0x1000u;
            game.priority = 10;
            scheduler.startThread(scheduler.createThread(game), 0u, *ctx, false);
            ctx->pc = kChipMainResumePc;
            scheduler.waitSemaphore(g_testSemaphoreId);
        }
        g_dispatchTrace.push_back(5);
        ctx->pc = 0u;
    }

    // A section without interrupts, like the one around the game's allocator. A vertical blank starts and ends inside it, the time slice runs out, and
    // a thread as important as this one is ready.
    void sectionGame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipGamePc)
        {
            EeThreadCreateParams peer{};
            peer.entry = kChipCommandPc;
            peer.stack = 0x1D000u;
            peer.stackSize = 0x1000u;
            peer.priority = 10;
            EeScheduler &scheduler = runtime->eeScheduler();
            scheduler.startThread(scheduler.createThread(peer), 0u, *ctx, false);
            ctx->cop0_status &= ~kEie; // di
            setRegU32(*ctx, 16, 0u);
            setRegU32(*ctx, 17, 0u);
            ctx->pc = kChipGameReturnPc; // where the scheduler comes back to
        }
        if ((ctx->cop0_status & kEie) == 0u)
        {
            // INTC_STAT shows the vertical blank with interrupts off too. Not more than eight fields, should it not come.
            while (getRegU32(ctx, 16) < 50u && getRegU32(ctx, 17) < 2000u)
            {
                setRegU32(*ctx, 17, getRegU32(ctx, 17) + 1u);
                if ((runtime->Load32(rdram, ctx, 0x1000F000u) & 4u) != 0u)
                    setRegU32(*ctx, 16, getRegU32(ctx, 16) + 1u);
                if (runtime->eeCheckpointDue(20000u))
                    return;
            }
            g_dispatchTrace.push_back(getRegU32(ctx, 16) == 50u ? 1 : 0);
            ctx->cop0_status |= kEie; // ei
            if (runtime->eeCheckpointDue(8u))
                return;
        }
        g_dispatchTrace.push_back(6);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    // The same section, but the running code wakes the other thread itself.
    void sectionGameSignals(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipGamePc)
        {
            ctx->cop0_status &= ~kEie; // di
            ctx->pc = kChipGameReturnPc;
            runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, false);
            runtime->eeScheduler().transferIfRequested(false);
        }
        g_dispatchTrace.push_back((ctx->cop0_status & kEie) == 0u ? 1 : 0);
        ctx->cop0_status |= kEie; // ei
        g_dispatchTrace.push_back(6);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    // A handler that wakes the more important thread and then passes checkpoints for longer than three time slices. The end of the vertical blank
    // comes meanwhile, and a thread as important as the interrupted one is ready all the time.
    bool g_longHandlerRuns = false;
    bool g_longHandlerChip = false;

    void longHandler(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kChipHandlerPc)
        {
            g_dispatchTrace.push_back(3);
            g_longHandlerRuns = true;
            runtime->eeScheduler().signalSemaphore(g_testSemaphoreId, true);
            setRegU32(*ctx, 16, 0u);
            ctx->pc = kChipHandlerRestPc; // where the scheduler comes back to
        }
        while (getRegU32(ctx, 16) < 40u)
        {
            setRegU32(*ctx, 16, getRegU32(ctx, 16) + 1u);
            if (runtime->eeCheckpointDue(5000u))
                return;
        }
        g_longHandlerRuns = false;
        g_dispatchTrace.push_back(4);
        setRegU32(*ctx, 2, 0u);
        ctx->pc = getRegU32(ctx, 31);
    }

    void longHandlerGame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_longHandlerRuns)
            g_dispatchTrace.push_back(1);
        if (ctx->pc == kChipGamePc)
        {
            EeThreadCreateParams peer{};
            peer.entry = kChipCommandPc;
            peer.stack = 0x1D000u;
            peer.stackSize = 0x1000u;
            peer.priority = 10;
            EeScheduler &scheduler = runtime->eeScheduler();
            scheduler.startThread(scheduler.createThread(peer), 0u, *ctx, false);
            setRegU32(*ctx, 17, 0u);
            ctx->pc = kChipGameReturnPc;
            if (g_longHandlerChip)
                giveChipCommand(rdram, ctx, runtime);
        }
        // Not more than four fields, should the woken thread not run.
        while (std::find(g_dispatchTrace.begin(), g_dispatchTrace.end(), 5) == g_dispatchTrace.end() && getRegU32(ctx, 17) < 1000u)
        {
            setRegU32(*ctx, 17, getRegU32(ctx, 17) + 1u);
            if (runtime->eeCheckpointDue(20000u))
                return;
        }
        g_dispatchTrace.push_back(6);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void longHandlerPeer(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        do
        {
            if (g_longHandlerRuns)
                g_dispatchTrace.push_back(7);
        } while (!runtime->eeCheckpointDue(20000u));
        ctx->pc = kChipCommandPc;
    }

    void blankEndHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_dispatchTrace.push_back(9);
        ctx->pc = getRegU32(ctx, 31);
    }

    void sectionPeer(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_dispatchTrace.push_back(7);
        ctx->pc = 0u;
    }

    struct ChipEnv : TestEnv
    {
        explicit ChipEnv(PS2Runtime::RecompiledFunction game = chipGame, PS2Runtime::RecompiledFunction handler = chipHandler)
        {
            (void)runtime.memory().initialize();
            runtime.registerFunction(kChipGamePc, game);
            runtime.registerFunction(kChipGameReturnPc, game);
            runtime.registerFunction(kChipCommandPc, chipCommand);
            runtime.registerFunction(kChipHandlerPc, handler);
            runtime.registerFunction(kChipHandlerRestPc, handler);
            runtime.registerFunction(kChipSecondHandlerPc, chipSecondHandler);
            runtime.registerFunction(kChipMainPc, chipMain);
            runtime.registerFunction(kChipMainResumePc, chipMain);
            g_dispatchTrace.clear();
            g_chipLeft = false;
            g_chipFirstResult = 0;
            g_resumedResult = 0;
            start(kChipGamePc);
        }

        void start(uint32_t pc)
        {
            R5900Context mainContext{};
            mainContext.pc = pc;
            runtime.eeScheduler().reset(rdram.data(), mainContext);
            runtime.eeScheduler().addIrqHandler(false, kIntcIpu, kChipHandlerPc, true, 0x55u, 0x1234u, 0u);
        }
    };

    // The handler lists of ps2autotests, tests/kernel/ee/interrupt: intc_order and dmac_order. The orders below were recorded
    // on consoles, for INTC 2 (vertical blank) and DMAC 9. The kernel has one kind of list, so they hold for every cause.
    constexpr uint32_t kListGamePc = 0x001606A0u;
    constexpr uint32_t kListHandlerPc[] = {0x001606C0u, 0x001606D0u, 0x001606E0u, 0x001606F0u};
    constexpr int kBack = -1;
    constexpr int kFront = 0;

    struct ListedHandler
    {
        int next; // kBack, kFront, or in front of the handler with this number
        uint32_t result = 0u;
    };

    struct ListCase
    {
        const char *name;
        std::vector<ListedHandler> handlers;
        int removed;
        std::vector<int> order;
    };

    const std::vector<ListCase> kConsoleLists{
        {"push back", {{kBack}, {kBack}, {kBack}}, 0, {1, 2, 3}},
        {"push front", {{kFront}, {kFront}, {kFront}}, 0, {3, 2, 1}},
        {"mixed front back", {{kBack}, {kFront}, {kBack}, {kFront}}, 0, {4, 2, 1, 3}},
        {"relative", {{kBack}, {kBack}, {kBack}, {2}}, 0, {1, 4, 2, 3}},
        {"remove", {{kBack}, {kBack}, {kBack}}, 2, {1, 3}},
        {"cancel", {{kBack}, {kBack, 0xFFFFFFFFu}, {kBack}}, 0, {1, 2}},
        {"return value", {{kBack, 0x01234567u}, {kBack, 0x76543210u}, {kBack, 0x89ABCDEFu}, {kBack, 0xDEADBEEFu}}, 0, {1, 2, 3}}};

    std::vector<ListedHandler> g_listed;
    std::vector<int> g_listOrder;
    int g_listRounds = 0;
    bool g_listDmac = false;
    uint32_t g_listCause = 0u;

    template <int Number>
    void listedHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        g_listOrder.push_back(getRegU32(ctx, 5) == static_cast<uint32_t>(Number) ? Number : -Number); // the argument of AddIntcHandler2
        setRegU32(*ctx, 2, g_listed[static_cast<size_t>(Number) - 1u].result);
        ctx->pc = getRegU32(ctx, 31);
    }

    void listGame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        while (g_listRounds > 0)
        {
            --g_listRounds;
            if (g_listCause == kIntcIpu)
                giveChipCommand(rdram, ctx, runtime);
            else
                runtime->eeScheduler().dispatchIrq(g_listDmac, g_listCause);
            if (runtime->eeCheckpointDue(8u))
                return; // comes back here
        }
        ctx->pc = 0u;
        runtime->requestStop();
    }
}

void register_ps2_runtime_interrupt_tests()
{
    MiniTest::Case("PS2RuntimeInterrupt", [](TestCase &tc)
    {
        tc.Run("negative interrupt-safe EE syscall ids dispatch", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kEventParamAddr = 0x1200u;
            constexpr uint32_t kStatusAddr = 0x1210u;

            const uint32_t eventParam[3] = {
                0u,
                0u,
                0u
            };
            std::memcpy(env.rdram.data() + kEventParamAddr, eventParam, sizeof(eventParam));

            R5900Context createCtx{};
            setRegU32(createCtx, 4, kEventParamAddr);
            CreateEventFlag(env.rdram.data(), &createCtx, &env.runtime);
            const int32_t eid = getRegS32(createCtx, 2);
            t.IsTrue(eid > 0, "CreateEventFlag should return a valid event id");

            R5900Context disableIntcCtx{};
            setRegU32(disableIntcCtx, 4, 2u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1B), env.rdram.data(), &disableIntcCtx, &env.runtime),
                     "negative iDisableIntc syscall id should dispatch");
            t.Equals(getRegS32(disableIntcCtx, 2), KE_OK, "negative iDisableIntc should return KE_OK");

            R5900Context enableIntcCtx{};
            setRegU32(enableIntcCtx, 4, 2u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1A), env.rdram.data(), &enableIntcCtx, &env.runtime),
                     "negative iEnableIntc syscall id should dispatch");
            t.Equals(getRegS32(enableIntcCtx, 2), KE_OK, "negative iEnableIntc should return KE_OK");

            R5900Context disableDmacCtx{};
            setRegU32(disableDmacCtx, 4, 5u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1D), env.rdram.data(), &disableDmacCtx, &env.runtime),
                     "negative iDisableDmac syscall id should dispatch");
            t.Equals(getRegS32(disableDmacCtx, 2), KE_OK, "negative iDisableDmac should return KE_OK");

            R5900Context enableDmacCtx{};
            setRegU32(enableDmacCtx, 4, 5u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x1C), env.rdram.data(), &enableDmacCtx, &env.runtime),
                     "negative iEnableDmac syscall id should dispatch");
            t.Equals(getRegS32(enableDmacCtx, 2), KE_OK, "negative iEnableDmac should return KE_OK");

            R5900Context setEventFlagCtx{};
            setRegU32(setEventFlagCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(setEventFlagCtx, 5, 0x6u);
            t.IsTrue(callSyscall(static_cast<uint32_t>(-0x53), env.rdram.data(), &setEventFlagCtx, &env.runtime),
                     "negative iSetEventFlag syscall id should dispatch");
            t.Equals(getRegS32(setEventFlagCtx, 2), KE_OK, "negative iSetEventFlag should return KE_OK");

            R5900Context referCtx{};
            setRegU32(referCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(referCtx, 5, kStatusAddr);
            ReferEventFlagStatus(env.rdram.data(), &referCtx, &env.runtime);
            t.Equals(getRegS32(referCtx, 2), KE_OK, "ReferEventFlagStatus should succeed after iSetEventFlag");
            t.Equals(readGuestU32(env.rdram.data(), kStatusAddr + 12u), 0x6u,
                     "negative iSetEventFlag should publish the requested bits");

            R5900Context deleteCtx{};
            setRegU32(deleteCtx, 4, static_cast<uint32_t>(eid));
            DeleteEventFlag(env.rdram.data(), &deleteCtx, &env.runtime);

            cleanupRuntime(env);
        });

        tc.Run("PollEventFlag WEF_CLEAR clears only matched bits", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kParamAddr = 0x1400u;
            constexpr uint32_t kResBitsAddr = 0x1410u;
            constexpr uint32_t kStatusAddr = 0x1420u;

            const uint32_t eventParam[3] = {
                0u, // attr
                0u, // option
                0x7u // init bits: 0b111
            };
            std::memcpy(env.rdram.data() + kParamAddr, eventParam, sizeof(eventParam));

            R5900Context createCtx{};
            setRegU32(createCtx, 4, kParamAddr);
            CreateEventFlag(env.rdram.data(), &createCtx, &env.runtime);
            const int32_t eid = getRegS32(createCtx, 2);
            t.IsTrue(eid > 0, "CreateEventFlag should return a valid id");

            R5900Context pollCtx{};
            setRegU32(pollCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(pollCtx, 5, 0x1u);
            setRegU32(pollCtx, 6, WEF_OR | WEF_CLEAR);
            setRegU32(pollCtx, 7, kResBitsAddr);
            PollEventFlag(env.rdram.data(), &pollCtx, &env.runtime);
            t.Equals(getRegS32(pollCtx, 2), KE_OK, "PollEventFlag should succeed when condition is met");
            t.Equals(readGuestU32(env.rdram.data(), kResBitsAddr), 0x7u, "PollEventFlag should report bits before clear");

            R5900Context referCtx{};
            setRegU32(referCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(referCtx, 5, kStatusAddr);
            ReferEventFlagStatus(env.rdram.data(), &referCtx, &env.runtime);
            t.Equals(getRegS32(referCtx, 2), KE_OK, "ReferEventFlagStatus should succeed");

            Ps2EventFlagInfo info{};
            std::memcpy(&info, env.rdram.data() + kStatusAddr, sizeof(info));
            t.Equals(info.currBits, 0x6u, "WEF_CLEAR should clear only requested bits, not all bits");

            R5900Context pollMissCtx{};
            setRegU32(pollMissCtx, 4, static_cast<uint32_t>(eid));
            setRegU32(pollMissCtx, 5, 0x1u);
            setRegU32(pollMissCtx, 6, WEF_OR);
            setRegU32(pollMissCtx, 7, 0u);
            PollEventFlag(env.rdram.data(), &pollMissCtx, &env.runtime);
            t.Equals(getRegS32(pollMissCtx, 2), KE_EVF_COND,
                     "after clearing bit 0, polling for bit 0 should fail condition");

            R5900Context deleteCtx{};
            setRegU32(deleteCtx, 4, static_cast<uint32_t>(eid));
            DeleteEventFlag(env.rdram.data(), &deleteCtx, &env.runtime);
            t.Equals(getRegS32(deleteCtx, 2), KE_OK, "DeleteEventFlag should succeed");

            cleanupRuntime(env);
        });

        tc.Run("VBlank deadline resumes the waiter and publishes flag tick and FIELD atomically", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kVSyncWaitPc, schedulerVSyncWait);
            env.runtime.registerFunction(kVSyncResumePc, schedulerVSyncResume);

            g_resumedResult = -1;
            g_vsyncFlag = 0u;
            g_vsyncTick = 0u;
            g_vsyncCsr = 0u;
            R5900Context mainContext{};
            mainContext.pc = kVSyncWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            t.Equals(g_vsyncFlag, 1u, "VBlank start should set the registered guest flag");
            t.Equals(g_vsyncTick, 1ull, "the first centralized VBlank deadline should publish tick one");
            t.Equals(g_resumedResult, 0, "the first VBlank field should return even-field parity");
            t.Equals(g_vsyncCsr & 0x2000ull, 0x2000ull,
                     "the first VBlank should publish GS CSR.FIELD before resuming guest code");
        });

        tc.Run("VBlank IRQ invocation completes before the resumed base context", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIrqWaitPc, schedulerIrqWait);
            env.runtime.registerFunction(kIrqResumePc, schedulerIrqResume);
            env.runtime.registerFunction(kIntcHandlerPc, schedulerIntcHandler);

            g_dispatchTrace.clear();
            g_lastIntcArg.store(0u, std::memory_order_relaxed);
            R5900Context mainContext{};
            mainContext.pc = kIrqWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "the dispatcher should run wait, IRQ frame, then the resumed base context in exact order");
            t.Equals(g_lastIntcArg.load(std::memory_order_relaxed), 0xCAFEu,
                     "the IRQ frame should receive its registered argument");
        });

        tc.Run("IRQ callbacks use an isolated invocation stack", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIrqStackWaitPc, schedulerIrqStackWait);
            env.runtime.registerFunction(kIrqStackResumePc, schedulerIrqStackResume);
            env.runtime.registerFunction(kIrqStackHandlerPc, schedulerIrqStackHandler);

            constexpr uint64_t guard = 0x1122334455667788ull;
            std::memcpy(env.rdram.data() + kIrqRegistrationGuardAddr, &guard, sizeof(guard));
            g_irqObservedSp = 0u;

            R5900Context mainContext{};
            mainContext.pc = kIrqStackWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            uint64_t guardAfter = 0u;
            std::memcpy(&guardAfter,
                        env.rdram.data() + kIrqRegistrationGuardAddr,
                        sizeof(guardAfter));
            t.IsTrue(g_irqObservedSp != 0u && g_irqObservedSp != kIrqRegistrationSp,
                     "IRQ handler must not reuse the transient stack captured at registration");
            t.Equals(guardAfter, guard,
                     "IRQ handler stack writes must not clobber the registering thread's live frame");
        });

        tc.Run("pending async callbacks execute sequentially on a reusable invocation stack", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kInvocationQueuePc, schedulerQueueManyInvocations);
            env.runtime.registerFunction(kInvocationQueueResumePc, schedulerInvocationQueueResume);
            env.runtime.registerFunction(kInvocationQueueHandlerPc, schedulerInvocationQueueHandler);

            g_invocationQueueRuns = 0u;
            g_invocationQueueSp = 0u;
            g_invocationQueueSpChanged = false;

            R5900Context mainContext{};
            mainContext.pc = kInvocationQueuePc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);

            bool exhausted = false;
            try
            {
                env.runtime.eeScheduler().run();
            }
            catch (const std::runtime_error &error)
            {
                exhausted = std::string_view(error.what()) == "EE invocation stack space exhausted";
            }

            t.IsFalse(exhausted, "queued callbacks must not consume one invocation stack per pending item");
            t.Equals(g_invocationQueueRuns, 96u, "every queued callback should execute exactly once");
            t.IsFalse(g_invocationQueueSpChanged, "sequential callbacks should reuse the same stack depth");
        });

        tc.Run("iSignalSema defers selection until IRQ return", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kISemaWaitPc, schedulerISemaWait);
            env.runtime.registerFunction(kISemaResumePc, schedulerISemaResume);
            env.runtime.registerFunction(kISemaDriverPc, schedulerISemaDriver);
            env.runtime.registerFunction(kISemaHandlerPc, schedulerISemaHandler);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            R5900Context mainContext{};
            mainContext.pc = kISemaWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3, 4, 5};
            t.IsTrue(g_dispatchTrace == expected,
                     "iSignalSema should make the waiter ready but finish the IRQ frame before selecting it");
            t.Equals(g_resumedResult, g_testSemaphoreId,
                     "the resumed waiter should receive the semaphore id from the direct FIFO handoff");
            const EeSemaphore *semaphore = env.runtime.eeScheduler().semaphore(g_testSemaphoreId);
            t.IsTrue(semaphore != nullptr, "the signaled semaphore should still exist");
            if (semaphore)
            {
                t.Equals(semaphore->count, 0, "direct handoff must not increment the semaphore count");
                t.Equals(static_cast<uint32_t>(semaphore->waiters.size()), 0u,
                         "the awakened waiter must be removed from the semaphore queue");
            }
        });

        tc.Run("event-flag completion writes observed bits before strict-priority resume", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kEventWaitPc, schedulerEventWait);
            env.runtime.registerFunction(kEventResumePc, schedulerEventResume);
            env.runtime.registerFunction(kEventProducerPc, schedulerEventProducer);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            R5900Context mainContext{};
            mainContext.pc = kEventWaitPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
            env.runtime.eeScheduler().run();

            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "the higher-priority event waiter should resume at the producer scheduling point");
            t.Equals(g_resumedResult, KE_OK, "the resumed event waiter should receive KE_OK");
            t.Equals(readGuestU32(env.rdram.data(), kEventResultAddr), 0x6u,
                     "the event output should contain the bits observed before clear mode is applied");
            const EeEventFlag *flag = env.runtime.eeScheduler().eventFlag(g_testEventFlagId);
            t.IsTrue(flag != nullptr, "the event flag should still exist");
            if (flag)
            {
                t.Equals(flag->bits, 0x4u, "WEF_CLEAR should remove only the requested matched bit");
            }
        });

        tc.Run("EE Timer2 compare IRQ wakes a DelayThread-style semaphore wait", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.memory().initialize(), "runtime memory initialize should succeed");
            env.runtime.registerFunction(kTimer2WaitPc, schedulerTimer2Wait);
            env.runtime.registerFunction(kTimer2ResumePc, schedulerTimer2Resume);
            env.runtime.registerFunction(kTimer2HandlerPc, schedulerTimer2Handler);

            g_dispatchTrace.clear();
            g_resumedResult = -1;
            g_timer2Resumed.store(false, std::memory_order_release);
            R5900Context mainContext{};
            mainContext.pc = kTimer2WaitPc;
            std::atomic<bool> schedulerThrew{false};
            std::thread gameThread([&]()
            {
                try
                {
                    env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                    env.runtime.eeScheduler().run();
                }
                catch (...)
                {
                    schedulerThrew.store(true, std::memory_order_release);
                }
            });

            const bool resumed = waitUntil([]()
            {
                return g_timer2Resumed.load(std::memory_order_acquire);
            }, std::chrono::seconds(30));
            if (!resumed)
            {
                env.runtime.requestStop();
            }
            gameThread.join();

            t.IsTrue(resumed, "Timer2 compare should dispatch INTC_TIM2 and wake the semaphore waiter");
            t.IsFalse(schedulerThrew.load(std::memory_order_acquire), "Timer2 IRQ path should not throw");
            const std::vector<int> expected{1, 2, 3};
            t.IsTrue(g_dispatchTrace == expected,
                     "Timer2 flow should run wait, interrupt handler, then the resumed thread");
            t.Equals(g_resumedResult, g_testSemaphoreId,
                     "the Timer2 handler should hand the semaphore directly to the waiter");
        });

        tc.Run("scheduler stop wakes an idle VSync wait without a timeout", [](TestCase &t)
        {
            TestEnv env;
            env.runtime.registerFunction(kIdleVSyncWaitPc, idleVSyncWait);

            R5900Context mainContext{};
            mainContext.pc = kIdleVSyncWaitPc;
            std::atomic<bool> schedulerDone{false};
            std::atomic<bool> schedulerThrew{false};
            std::thread gameThread([&]()
            {
                try
                {
                    env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                    env.runtime.eeScheduler().run();
                }
                catch (...)
                {
                    schedulerThrew.store(true, std::memory_order_release);
                }
                schedulerDone.store(true, std::memory_order_release);
            });

            const bool becameIdle = waitUntil([&]() {
                const EeKernelSnapshot snapshot = env.runtime.eeScheduler().snapshot();
                return snapshot.runningThreadId == 0 &&
                       !snapshot.threads.empty() &&
                       snapshot.threads.front().waitReason == EeWaitReason::VSync;
            }, std::chrono::seconds(30)); // a stop before the thread has come to reset() would be forgotten, and it would run for ever

            env.runtime.requestStop();
            gameThread.join();

            t.IsTrue(becameIdle, "VSync wait should leave the sole guest thread waiting");
            t.IsTrue(schedulerDone.load(std::memory_order_acquire),
                     "requestStop should wake the scheduler's event wait");
            t.IsFalse(schedulerThrew.load(std::memory_order_acquire),
                      "the scheduler stop path should not throw");

            cleanupRuntime(env);
        });

        tc.Run("a handler of the picture decoder is called on top of the interrupted function", [](TestCase &t)
        {
            ChipEnv env;
            env.runtime.eeScheduler().run();
            t.IsTrue(g_dispatchTrace == std::vector<int>{1, 2, 3, 6}, "command, handler at the next checkpoint, then the rest of the function");
            t.IsFalse(g_chipLeft, "the interrupted function should not go back to the scheduler");
            t.Equals(g_lastIntcArg.load(std::memory_order_relaxed), 0x08551234u, "the handler should get its cause, its argument and its global pointer");
            t.Equals(static_cast<uint32_t>(g_resumedResult), 0x12345678u, "the registers of the interrupted function should stay as they were");
            t.IsTrue(g_chipHandlerSp != 0u, "the handler should have a stack");
        });

        tc.Run("the picture decoder's interrupts wait while the guest has switched interrupts off", [](TestCase &t)
        {
            ChipEnv env(chipGameWithoutInterrupts);
            env.runtime.eeScheduler().run();
            t.IsTrue(g_dispatchTrace == std::vector<int>{1, 3, 4}, "two commands should give one call, after interrupts are on again");
            t.IsFalse(g_chipLeft, "a request that has to wait should not send the function to the scheduler");
        });

        tc.Run("no handler and no other thread comes while the guest has switched interrupts off", [](TestCase &t)
        {
            ChipEnv env(sectionGame, chipHandlerWakes);
            env.runtime.registerFunction(kChipCommandPc, sectionPeer);
            env.start(kChipMainPc);
            EeScheduler &scheduler = env.runtime.eeScheduler();
            g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
            scheduler.addIrqHandler(false, 2u, kChipHandlerPc, true, 0u, 0u, 0u);
            env.runtime.eeScheduler().run();
            // 1: the end of the section, 3 4: the handler of the vertical blank, 5: the more important thread it woke, 6: the rest. 7, the other thread, may
            // run anywhere behind the section.
            const bool sectionFirst = !g_dispatchTrace.empty() && g_dispatchTrace.front() == 1;
            std::erase(g_dispatchTrace, 7);
            t.IsTrue(sectionFirst, "nothing should run before the end of the section");
            t.IsTrue(g_dispatchTrace == std::vector<int>{1, 3, 4, 5, 6}, "then the handler, the thread it wakes and the rest of the function");
        });

        tc.Run("a handler of an interrupt runs to its end before anything else", [](TestCase &t)
        {
            for (const bool chip : {false, true})
            {
                g_longHandlerRuns = false;
                g_longHandlerChip = chip;
                ChipEnv env(longHandlerGame, longHandler);
                env.runtime.registerFunction(kChipCommandPc, longHandlerPeer);
                env.runtime.registerFunction(kListHandlerPc[0], blankEndHandler);
                env.start(kChipMainPc);
                EeScheduler &scheduler = env.runtime.eeScheduler();
                g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
                if (chip)
                    scheduler.addIrqHandler(false, kIntcIpu, kChipSecondHandlerPc, true, 0u, 0u, 0u);
                else
                {
                    scheduler.addIrqHandler(false, 2u, kChipHandlerPc, true, 0u, 0u, 0u);
                    scheduler.addIrqHandler(false, 2u, kChipSecondHandlerPc, true, 0u, 0u, 0u);
                    scheduler.addIrqHandler(false, 3u, kListHandlerPc[0], true, 0u, 0u, 0u);
                }
                scheduler.run();
                // 3 4: the long handler, 4: the next one of its list, 9: the handler of the vertical blank's end, which came meanwhile, 5: the woken thread,
                // 6: the interrupted one. 1 and 7: a thread ran while the handler was not through.
                const std::vector<int> order = chip ? std::vector<int>{3, 4, 4, 5, 6} : std::vector<int>{3, 4, 4, 9, 5, 6};
                t.IsTrue(g_dispatchTrace == order, chip ? "a handler of the picture decoder" : "a handler of the vertical blank");
            }
        });

        tc.Run("a system call switches threads with interrupts off too", [](TestCase &t)
        {
            ChipEnv env(sectionGameSignals);
            env.start(kChipMainPc);
            g_testSemaphoreId = env.runtime.eeScheduler().createSemaphore(0, 1, 0u, 0u);
            env.runtime.eeScheduler().run();
            t.IsTrue(g_dispatchTrace == std::vector<int>{5, 1, 6}, "the more important thread should run at once, and the section should go on after it");
        });

        tc.Run("a negative result ends the list of the picture decoder's handlers", [](TestCase &t)
        {
            for (const int32_t result : {0, -1})
            {
                ChipEnv env;
                env.runtime.eeScheduler().addIrqHandler(false, kIntcIpu, kChipSecondHandlerPc, true, 0u, 0u, 0u);
                g_chipFirstResult = result;
                env.runtime.eeScheduler().run();
                t.IsTrue(g_dispatchTrace == (result == 0 ? std::vector<int>{1, 2, 3, 4, 6} : std::vector<int>{1, 2, 3, 6}),
                         "the second handler should be called only after a result that is not negative");
            }
        });

        tc.Run("lists of interrupt handlers are called as recorded from consoles", [](TestCase &t)
        {
            for (const auto &[dmac, cause] : {std::pair{false, 2u}, std::pair{true, 9u}, std::pair{false, kIntcIpu}})
            {
                for (const ListCase &list : kConsoleLists)
                {
                    TestEnv env;
                    (void)env.runtime.memory().initialize();
                    constexpr PS2Runtime::RecompiledFunction functions[] = {listedHandler<1>, listedHandler<2>, listedHandler<3>, listedHandler<4>};
                    for (size_t i = 0u; i < std::size(functions); ++i)
                        env.runtime.registerFunction(kListHandlerPc[i], functions[i]);
                    env.runtime.registerFunction(kListGamePc, listGame);
                    R5900Context mainContext{};
                    mainContext.pc = kListGamePc;
                    env.runtime.eeScheduler().reset(env.rdram.data(), mainContext);
                    g_listed = list.handlers;
                    g_listOrder.clear();
                    g_listRounds = 3;
                    g_listDmac = dmac;
                    g_listCause = cause;
                    std::vector<int> ids;
                    for (size_t i = 0u; i < list.handlers.size(); ++i)
                    {
                        const int next = list.handlers[i].next;
                        R5900Context call{};
                        setRegU32(call, 4, cause);
                        setRegU32(call, 5, kListHandlerPc[i]);
                        setRegU32(call, 6, static_cast<uint32_t>(next > 0 ? ids[static_cast<size_t>(next) - 1u] : next));
                        setRegU32(call, 7, static_cast<uint32_t>(i + 1u));
                        (dmac ? AddDmacHandler2 : AddIntcHandler2)(env.rdram.data(), &call, &env.runtime);
                        ids.push_back(getRegS32(call, 2));
                    }
                    if (list.removed != 0)
                    {
                        R5900Context call{};
                        setRegU32(call, 4, cause);
                        setRegU32(call, 5, static_cast<uint32_t>(ids[static_cast<size_t>(list.removed) - 1u]));
                        (dmac ? RemoveDmacHandler : RemoveIntcHandler)(env.rdram.data(), &call, &env.runtime);
                    }
                    env.runtime.eeScheduler().run();
                    std::vector<int> expected;
                    for (int round = 0; round < 3; ++round)
                        expected.insert(expected.end(), list.order.begin(), list.order.end());
                    t.IsTrue(g_listOrder == expected, std::string(list.name) + (dmac ? ", DMAC " : ", INTC ") + std::to_string(cause));
                    cleanupRuntime(env);
                }
            }
        });

        tc.Run("a thread woken by the first handler of a list runs after the last one", [](TestCase &t)
        {
            for (const bool chip : {false, true})
            {
                ChipEnv env(chip ? chipGame : listGame, chipHandlerWakes);
                env.start(kChipMainPc);
                EeScheduler &scheduler = env.runtime.eeScheduler();
                g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
                g_listDmac = false;
                g_listCause = 2u;
                g_listRounds = 1;
                scheduler.addIrqHandler(false, 2u, kChipHandlerPc, true, 0u, 0u, 0u);
                for (const uint32_t cause : {2u, kIntcIpu})
                    scheduler.addIrqHandler(false, cause, kChipSecondHandlerPc, true, 0u, 0u, 0u);
                env.runtime.eeScheduler().run();
                // 3 4: the first handler, 4: the second, 5: the thread
                t.IsTrue(g_dispatchTrace == (chip ? std::vector<int>{1, 2, 3, 4, 4, 5, 6} : std::vector<int>{3, 4, 4, 5}),
                         chip ? "the picture decoder's list" : "every other list");
            }
        });

        tc.Run("a masked interrupt of the picture decoder calls nothing", [](TestCase &t)
        {
            ChipEnv env;
            env.runtime.eeScheduler().setIrqCauseEnabled(false, kIntcIpu, false);
            env.runtime.eeScheduler().run();
            t.IsTrue(g_dispatchTrace == std::vector<int>{1, 2, 6}, "the handler should not be called");
            t.IsFalse(g_chipLeft, "nothing should send the function to the scheduler");
        });

        tc.Run("cycles that a handler of the picture decoder only counts are booked", [](TestCase &t)
        {
            // The first runtime owns the timer batch and opens quiet windows. The second cannot, so each of its checkpoints is a full one.
            ChipEnv quiet(chipGameWithLoops, chipHandlerWithLoop), full(chipGameWithLoops, chipHandlerWithLoop);
            uint32_t calls[2] = {};
            uint64_t eeCycles[2] = {}, iopCycles[2] = {};
            for (const int i : {0, 1})
            {
                PS2Runtime &runtime = (i == 0 ? quiet : full).runtime;
                g_chipCalls = 0u;
                runtime.eeScheduler().run();
                calls[i] = g_chipCalls;
                eeCycles[i] = runtime.eeScheduler().snapshot().eeCycle;
                iopCycles[i] = runtime.iopDebugSnapshot().emulatorCycles;
            }
            quiet.runtime.memory().stopBatchingEeTimers();
            t.Equals(calls[0], 1909u, "commands should call the handler once, at the next checkpoint: 1,909 times for these loops");
            t.Equals(calls[0], calls[1], "both ways should call the handler equally often");
            t.IsTrue(eeCycles[0] > 400000u, "the loops should take their time");
            t.Equals(eeCycles[0], eeCycles[1], "both clocks should show the same time");
            t.Equals(iopCycles[0], iopCycles[1], "so should the second processor's");
        });

        tc.Run("a handler of the picture decoder runs to its end before the scheduler's other work", [](TestCase &t)
        {
            ChipEnv env(chipGame, chipHandlerInTwoParts);
            env.runtime.eeScheduler().run();
            t.IsTrue(g_dispatchTrace == std::vector<int>{1, 2, 3, 4, 6}, "both parts of the handler, then the interrupted function");
            t.IsTrue(g_chipLeft, "the event that came meanwhile should get its turn after the handler");
        });

        tc.Run("a thread woken by the picture decoder's handler runs after the handler", [](TestCase &t)
        {
            ChipEnv env(chipGame, chipHandlerWakes);
            env.start(kChipMainPc);
            g_testSemaphoreId = env.runtime.eeScheduler().createSemaphore(0, 1, 0u, 0u);
            env.runtime.eeScheduler().run();
            t.IsTrue(g_dispatchTrace == std::vector<int>{1, 2, 3, 4, 5, 6}, "the handler, the more important thread, then the interrupted function");
        });

        tc.Run("a handler of the picture decoder that waits goes on in the scheduler", [](TestCase &t)
        {
            ChipEnv env(chipGame, chipHandlerWaits);
            env.runtime.registerFunction(kEventProducerPc, chipSignaller);
            EeScheduler &scheduler = env.runtime.eeScheduler();
            g_testSemaphoreId = scheduler.createSemaphore(0, 1, 0u, 0u);
            EeThreadCreateParams signaller{};
            signaller.entry = kEventProducerPc;
            signaller.stack = 0x1C000u;
            signaller.stackSize = 0x1000u;
            signaller.priority = 10;
            scheduler.startThread(scheduler.createThread(signaller), 0u, R5900Context{}, false);
            scheduler.run();
            t.IsTrue(g_dispatchTrace == std::vector<int>{1, 2, 3, 4, 5, 6}, "the wait, the other thread, the rest of the handler, then the interrupted function");
        });
    });
}
