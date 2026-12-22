#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

// dispatchGuestBranch treats "callee came back with ctx->pc still at its own entry" as "the callee
// returned" (native stubs never touch pc). That must NOT fire when control left the callee without
// returning and the resume pc happens to be the callee's entry:
//   - a tail jump (or loop) back to its own first instruction,
//   - a recursive call to itself that yields at a scheduler checkpoint (AE3 FUN_003b9310 through
//     0x3B9088 while the timer interrupt was pending: the caller carried on with the callee's stack
//     frame still allocated and saved registers not restored, then called through garbage).
// In both cases the dispatch has to report "not returned" and leave pc at the entry so the
// scheduler re-enters the function there.
namespace
{
    constexpr uint32_t kNative = 0x00201000u;
    constexpr uint32_t kSelfJump = 0x00202000u;
    constexpr uint32_t kLeaf = 0x00203000u;
    constexpr uint32_t kCaller = 0x00204000u;
    constexpr uint32_t kCallSite = 0x00200100u;
    constexpr uint32_t kFallthrough = 0x00200108u;

    int g_nativeCalls = 0;
    int g_selfJumpEntries = 0;
    int g_leafCalls = 0;
    int g_callerAfterCall = 0;
    int g_checkpointEntries = 0;
    int g_continuations = 0;

    void require(bool value, const char *message)
    {
        if (!value)
            throw std::runtime_error(message);
    }

    // A native stub: does its work and never touches ctx->pc.
    void nativeStub(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        ++g_nativeCalls;
        SET_GPR_U32(ctx, 2, 0x1234u);
    }

    void loopAtEntry(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (++g_checkpointEntries <= 2)
        {
            // First from a nested call, then directly from the scheduler.
            runtime->eeScheduler().postEvent(EeEvent{EeEventType::VBlankEnd, 0u, 0u});
            ctx->pc = kSelfJump;
            require(runtime->eeCheckpointDue(), "a pending event must preempt a loop at entry");
            return;
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    void finishLoop(uint8_t *, R5900Context *, PS2Runtime *runtime)
    {
        ++g_continuations;
        runtime->requestStop();
    }

    // Generated-style function whose first action is a jump back to its own entry
    // (what a `j self` / loop-to-entry looks like once it leaves through the dispatcher).
    void selfJump(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_selfJumpEntries;
        SET_GPR_U32(ctx, 29, GPR_U32(ctx, 29) - 0x20u); // frame allocated, not released
        SET_GPR_U32(ctx, 16, 0xDEAD0000u);              // callee-saved register in mid-function state
        ctx->pc = kSelfJump;
        (void)runtime->dispatchGuestBranch(rdram, ctx, kSelfJump, kSelfJump + 0x10u, 0u,
                                           PS2Runtime::GuestBranchKind::DirectJump, "J self");
    }

    // Generated-style leaf: returns through the dispatcher like `jr ra`.
    void leaf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_leafCalls;
        const uint32_t target = GPR_U32(ctx, 31);
        ctx->pc = target;
        (void)runtime->dispatchGuestBranch(rdram, ctx, target, kLeaf + 4u, 0u,
                                           PS2Runtime::GuestBranchKind::Return, "JR $ra");
    }

    // Generated-style caller: calls selfJump and must NOT continue when that call did not return.
    void caller(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        SET_GPR_U32(ctx, 31, kCaller + 0x10u);
        ctx->pc = kSelfJump;
        if (!runtime->dispatchGuestBranch(rdram, ctx, kSelfJump, kCaller + 0x8u, kCaller + 0x10u,
                                          PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
        {
            return; // unwind, as generated code does
        }
        ++g_callerAfterCall;
    }
}

int main()
{
    try
    {
        auto runtime = std::make_unique<PS2Runtime>();
        auto ctx = std::make_unique<R5900Context>();
        std::vector<uint8_t> ram(PS2_RAM_SIZE, 0);
        require(runtime->registerFunction(kNative, nativeStub), "register native");
        require(runtime->registerFunction(kSelfJump, selfJump), "register selfJump");
        require(runtime->registerFunction(kLeaf, leaf), "register leaf");
        require(runtime->registerFunction(kCaller, caller), "register caller");
        require(runtime->registerFunction(kFallthrough, nativeStub), "register return site");
        unsigned cases = 0;

        // 1. Native stub that never sets pc: the call has returned.
        *ctx = R5900Context{};
        SET_GPR_U32(ctx.get(), 29, 0x01F00000u);
        SET_GPR_U32(ctx.get(), 31, kFallthrough);
        ctx->pc = kNative;
        bool returned = runtime->dispatchGuestBranch(ram.data(), ctx.get(), kNative, kCallSite, kFallthrough,
                                                     PS2Runtime::GuestBranchKind::DirectCall, "JAL");
        require(returned && ctx->pc == kFallthrough && g_nativeCalls == 1 && GPR_U32(ctx.get(), 2) == 0x1234u,
                "a native stub that leaves pc at its entry must count as returned");
        ++cases;

        // 2. Ordinary generated leaf returning through `jr ra`.
        *ctx = R5900Context{};
        SET_GPR_U32(ctx.get(), 29, 0x01F00000u);
        SET_GPR_U32(ctx.get(), 31, kFallthrough);
        ctx->pc = kLeaf;
        returned = runtime->dispatchGuestBranch(ram.data(), ctx.get(), kLeaf, kCallSite, kFallthrough,
                                                PS2Runtime::GuestBranchKind::DirectCall, "JAL");
        require(returned && ctx->pc == kFallthrough && g_leafCalls == 1, "a leaf returning to ra must count as returned");
        ++cases;

        // 3. Callee left through a jump to its own entry: NOT returned, pc stays at the entry,
        //    mid-function state (frame, s0) is left for the resumed execution.
        *ctx = R5900Context{};
        SET_GPR_U32(ctx.get(), 29, 0x01F00000u);
        SET_GPR_U32(ctx.get(), 16, 0x11110000u);
        SET_GPR_U32(ctx.get(), 31, kFallthrough);
        ctx->pc = kSelfJump;
        returned = runtime->dispatchGuestBranch(ram.data(), ctx.get(), kSelfJump, kCallSite, kFallthrough,
                                                PS2Runtime::GuestBranchKind::DirectCall, "JAL");
        require(!returned, "a callee that jumped back to its own entry was reported as returned");
        require(ctx->pc == kSelfJump, "resume pc must stay at the callee's entry");
        require(g_selfJumpEntries == 1, "callee must have run exactly once");
        ++cases;

        // 4. The same through one more generated frame: the caller must unwind, not continue.
        *ctx = R5900Context{};
        SET_GPR_U32(ctx.get(), 29, 0x01F00000u);
        SET_GPR_U32(ctx.get(), 31, kFallthrough);
        ctx->pc = kCaller;
        returned = runtime->dispatchGuestBranch(ram.data(), ctx.get(), kCaller, kCallSite, kFallthrough,
                                                PS2Runtime::GuestBranchKind::DirectCall, "JAL");
        require(!returned && ctx->pc == kSelfJump, "nested unwind must reach the outer dispatch with pc at the entry");
        require(g_callerAfterCall == 0, "the caller continued past a call that had not returned");
        ++cases;

        // 5. After such an unwind, a native stub still counts as returned (state does not stick).
        *ctx = R5900Context{};
        SET_GPR_U32(ctx.get(), 29, 0x01F00000u);
        SET_GPR_U32(ctx.get(), 31, kFallthrough);
        ctx->pc = kNative;
        returned = runtime->dispatchGuestBranch(ram.data(), ctx.get(), kNative, kCallSite, kFallthrough,
                                                PS2Runtime::GuestBranchKind::DirectCall, "JAL");
        require(returned && ctx->pc == kFallthrough && g_nativeCalls == 2, "native stub after an unwind must count as returned");
        ++cases;

        require(runtime->memory().initialize(), "initialize scheduler memory");
        runtime->registerFunction(kSelfJump, loopAtEntry);
        runtime->registerFunction(kCaller + 0x10u, finishLoop);
        *ctx = R5900Context{};
        ctx->pc = kCaller;
        SET_GPR_U32(ctx.get(), 29, 0x01F00000u);
        runtime->eeScheduler().reset(runtime->memory().getRDRAM(), *ctx);
        runtime->eeScheduler().run();
        require(g_checkpointEntries == 3 && g_callerAfterCall == 0 && g_continuations == 1,
                "a checkpoint at entry must resume the loop before its caller continues");
        ++cases;

        std::cout << "PASS: " << cases
                  << " dispatch cases: native stub and jr-ra leaf count as returned; a callee that leaves through a jump "
                     "to its own entry does not, directly and through a generated caller; no sticky state\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
