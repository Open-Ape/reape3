#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

// Where the runtime puts the stacks it runs guest interrupt / callback handlers on.
//
// On the console those stacks belong to the kernel and live in kernel RAM (below 0x00100000, where no game
// is loaded). A game owns everything from its image up to its root stack. The runtime used to carve the
// handler stacks out of the top of that range, just below the root stack. Ape Escape 3 puts its 2 MiB disc
// streaming buffer exactly there ([0x1DA0000, 0x1FA0000)); handler frames then overwrote the tail of whatever
// file was streaming through it, which corrupted the shopping area's compressed pack (wrong texture list,
// black screen).

static void require(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}

static constexpr uint32_t kOwner = 0x100100u, kCallback = 0x100200u, kFinish = 0x100300u;
static unsigned completed = 0;

static void checkSequentialOwners()
{
    auto runtime = std::make_unique<PS2Runtime>();
    require(runtime->memory().initialize(), "memory initialization failed");
    auto &ee = runtime->eeScheduler();
    R5900Context main{};
    ee.reset(runtime->memory().getRDRAM(), main);
    runtime->registerFunction(kOwner, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt) {
        ctx->pc = 0;
        GuestInvocation callback{};
        callback.context.pc = kCallback;
        rt->eeScheduler().invokeCurrent(std::move(callback));
    });
    runtime->registerFunction(kCallback, [](uint8_t *, R5900Context *ctx, PS2Runtime *rt) {
        const uint32_t sp = GPR_U32(ctx, 29);
        const uint32_t nested = rt->eeScheduler().invocationStackTop();
        require(sp != 0 && nested != 0 && nested != sp, "nested callback reused live stack");
        ++completed;
        rt->eeScheduler().exitCurrent(true);
    });
    runtime->registerFunction(kFinish, [](uint8_t *, R5900Context *, PS2Runtime *rt) { rt->requestStop(); });
    for (int i = 0; i <= 25; ++i)
    {
        EeThreadCreateParams params{};
        params.entry = i == 25 ? kFinish : kOwner;
        params.stack = 0x120000;
        params.stackSize = 0x4000;
        params.priority = 8;
        const int id = ee.createThread(params);
        require(id > 0 && ee.startThread(id, 0, main, false) == 0, "owner thread setup failed");
    }
    ee.run();
    require(completed == 25, "sequential callbacks did not finish");
}

int main()
{
    try
    {
        checkSequentialOwners();
        // Runtime objects are deliberately heap-allocated; the full test suite
        // has unrelated Windows host-stack pressure in its TestEnv fixtures.
        auto runtime = std::make_unique<PS2Runtime>();
        auto ctx = std::make_unique<R5900Context>();
        std::vector<uint8_t> ram(PS2_RAM_SIZE);
        constexpr uint32_t kGameBase = 0x00100000u; // nothing of the game lives below this
        constexpr uint32_t rootBase = 0x01FA0000u;
        constexpr uint32_t rootSize = 0x00060000u;
        constexpr uint32_t kStack = 0x4000u;
        SET_GPR_U32(ctx.get(), 3, 0x3Cu);
        SET_GPR_U32(ctx.get(), 5, rootBase);
        SET_GPR_U32(ctx.get(), 6, rootSize);
        runtime->handleSyscall(ram.data(), ctx.get(), 0u);
        require(GPR_U32(ctx.get(), 2) == PS2_RAM_SIZE, "SetupThread SP changed");

        // A handler stack of `kStack` bytes ends at top + 0x10 and starts at top + 0x10 - kStack.
        const uint32_t irqTop = runtime->reserveAsyncCallbackStack(kStack, 16u);
        require(irqTop != 0u, "no callback stack available");
        require(irqTop + 0x10u <= kGameBase, "callback stack lies in memory the game owns");
        require(irqTop + 0x10u >= kStack, "callback stack wraps below address 0");

        // Repeating setup must not reclaim an already allocated callback stack.
        runtime->handleSyscall(ram.data(), ctx.get(), 0x3Cu);
        const uint32_t nextTop = runtime->reserveAsyncCallbackStack(kStack, 16u);
        require(nextTop == irqTop - kStack, "SetupThread reset callback allocation");
        require(runtime->reserveAsyncCallbackStack(PS2_RAM_SIZE, 16u) == 0u,
                "oversized callback allocation should fail");

        uint32_t count = 2;
        uint32_t lowest = nextTop;
        while (const uint32_t top = runtime->reserveAsyncCallbackStack(kStack, 16u))
        {
            require(top + 0x10u <= kGameBase, "callback stack escaped the kernel area");
            require(top == lowest - kStack, "callback stacks are not disjoint and contiguous");
            lowest = top;
            require(++count <= 64u, "callback arena failed to exhaust");
        }
        require(count >= 16u, "too few callback stacks (threads x nesting depth need room)");
        // The lowest stack must stay clear of the kernel tables the runtime keeps in low memory.
        require(lowest + 0x10u - kStack >= 0x000A0000u, "callback arena reaches into the low kernel tables");
        std::cout << "PASS: " << count << " disjoint callback stacks, all in kernel RAM below 0x100000; "
                  << "none in game memory; safe exhaustion\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
