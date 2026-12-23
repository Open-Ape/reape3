#include "ps2x/iop/legacy_card.h"
#include "../../ps2xRuntime/src/lib/Kernel/Stubs/SIF.h"
#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_iop_transport.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"
#include "runtime/ee_scheduler.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace ps2_syscalls;

namespace ps2_stubs
{
    void resetSifState();
    void pumpRawSifCommands(uint8_t *rdram, PS2Runtime *runtime);
}

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_SEMA_ZERO = -419;

    constexpr uint32_t K_SIF_RPC_MODE_NOWAIT = 0x01u;
    constexpr uint32_t K_STACK_ADDR = 0x00100000u;
    constexpr uint32_t IOP_SID_MCSERV = 0x80000400u;
    constexpr uint32_t IOP_SID_LIBSD = 0x80000701u;

    #pragma pack(push, 1)
    struct SifRpcHeader
    {
        uint32_t pkt_addr;
        uint32_t rpc_id;
        int32_t sema_id;
        uint32_t mode;
    };

    struct SifRpcClientData
    {
        SifRpcHeader hdr;
        uint32_t command;
        uint32_t buf;
        uint32_t cbuf;
        uint32_t end_function;
        uint32_t end_param;
        uint32_t server;
    };

    struct SifRpcServerData
    {
        int32_t sid;
        uint32_t func;
        uint32_t buf;
        int32_t size;
        uint32_t cfunc;
        uint32_t cbuf;
        int32_t size2;
        uint32_t client;
        uint32_t pkt_addr;
        int32_t rpc_number;
        uint32_t recvbuf;
        int32_t rsize;
        int32_t rmode;
        int32_t rid;
        uint32_t link;
        uint32_t next;
        uint32_t base;
    };

    struct SifRpcDataQueue
    {
        int32_t thread_id;
        int32_t active;
        uint32_t link;
        uint32_t start;
        uint32_t end;
        uint32_t next;
    };

    struct McDescParam
    {
        int32_t fd;
        int32_t port;
        int32_t slot;
        int32_t size;
        int32_t offset;
        int32_t origin;
        uint32_t buffer;
        uint32_t param;
        uint8_t data[16];
    };
    #pragma pack(pop)

    static_assert(sizeof(SifRpcHeader) == 0x10u, "Unexpected SifRpcHeader size.");
    static_assert(sizeof(SifRpcClientData) == 0x28u, "Unexpected SifRpcClientData size.");
    static_assert(sizeof(SifRpcServerData) == 0x44u, "Unexpected SifRpcServerData size.");
    static_assert(sizeof(SifRpcDataQueue) == 0x18u, "Unexpected SifRpcDataQueue size.");
    static_assert(sizeof(McDescParam) == 0x30u, "Unexpected McDescParam size.");

    struct TestEnv
    {
        std::vector<uint8_t> rdram;
        R5900Context ctx{};
        PS2Runtime runtime;

        TestEnv() : rdram(PS2_RAM_SIZE, 0)
        {
            ps2_stubs::resetSifState();
            std::memset(&ctx, 0, sizeof(ctx));
        }
    };

    ps2x::iop::RpcResult callIop(TestEnv &env,
                                 uint32_t sid,
                                 uint32_t function,
                                 uint32_t sendAddress,
                                 uint32_t sendSize,
                                 uint32_t receiveAddress,
                                 uint32_t receiveSize)
    {
        ps2x::iop::RpcRequest request{};
        request.sid = sid;
        request.function = function;
        request.send = {sendAddress, sendSize};
        request.receive = {receiveAddress, receiveSize};
        return PS2IopTransport::handleRpc(
            &env.runtime, env.rdram.data(), &env.ctx, std::move(request));
    }

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context &ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(&ctx, reg));
    }

    uint32_t getRegU32Result(const R5900Context &ctx, int reg)
    {
        return ::getRegU32(&ctx, reg);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    struct ScopedTempDir
    {
        std::filesystem::path path;

        explicit ScopedTempDir(const std::string &name)
        {
            path = std::filesystem::temp_directory_path() /
                   ("ps2recomp_" + name + "_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)));
            std::filesystem::remove_all(path);
            std::filesystem::create_directories(path);
        }

        ~ScopedTempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };

    template <typename T>
    void writeGuestStruct(uint8_t *rdram, uint32_t addr, const T &value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    template <typename T>
    T readGuestStruct(const uint8_t *rdram, uint32_t addr)
    {
        T value{};
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    constexpr uint32_t kAbortRpcSid = 0x20000417u;
    constexpr uint32_t kAbortRpcEntry = 0x00111000u, kAbortRpcResume = 0x00111010u;
    constexpr uint32_t kAbortRpcCallback = 0x00111020u, kAbortRpcFallback = 0x00111030u;
    constexpr uint32_t kAbortRpcQueue = 0x37000u, kAbortRpcServer = 0x37100u;
    constexpr uint32_t kAbortRpcClient = 0x37200u, kAbortRpcBuffer = 0x37300u;
    constexpr uint32_t kAbortRpcSend = 0x37400u, kAbortRpcReceive = 0x37500u, kAbortRpcSema = 0x37600u;
    constexpr uint32_t kAbortRpcArgument = 0x5A5A4170u;
    constexpr uint32_t kNativeReply = 0x00410041u, kPartialReply = 0xBAD04100u, kFallbackReply = 0xFA11BAC0u;

    // Use the wire DMA entry point and the retail receive buffer, so a false
    // RPC_END cannot hide behind a typed host return value.
    struct RawRpcWire
    {
        TestEnv &env;
        uint32_t command = 0u, handle = 0u, buffer = 0u;
        static constexpr uint32_t kReply = 0x39000u;
        static constexpr uint32_t kCommand = 0x39100u;

        explicit RawRpcWire(TestEnv &test) : env(test)
        {
            env.runtime.eeScheduler().bindMainContextForSyscall(env.ctx, env.rdram.data());
            const std::array<uint32_t, 8> data{kReply, 0, 0, 1, 1, 0, 0, 1};
            writeGuestStruct(env.rdram.data(), 0x39200u, data);
            setRegU32(env.ctx, 4, 0x80000001u);
            setRegU32(env.ctx, 5, 0x39200u);
            ps2_stubs::sceSifSetReg(env.rdram.data(), &env.ctx, &env.runtime);
        }

        bool dma(uint32_t source, uint32_t dest, uint32_t size, uint32_t attr = 0u)
        {
            const std::array<uint32_t, 4> transfer{source, dest, size, attr};
            writeGuestStruct(env.rdram.data(), 0x39300u, transfer);
            setRegU32(env.ctx, 4, 0x39300u);
            setRegU32(env.ctx, 5, 1);
            ps2_stubs::sceSifSetDma(env.rdram.data(), &env.ctx, &env.runtime);
            return getRegU32Result(env.ctx, 2) != 0u;
        }

        uint32_t submit(uint32_t kind, uint32_t function, uint32_t size)
        {
            const std::array<uint32_t, 16> packet{64, 0, kind, 0, 0, 1, 2, kAbortRpcClient,
                                                function, size, kAbortRpcReceive, 4, 0, handle};
            auto *ram = env.rdram.data();
            writeGuestStruct(ram, kCommand, packet);
            std::memset(ram + kReply, 0, 112);
            if (!command || !dma(kCommand, command, sizeof(packet), 0x40u))
                return UINT32_MAX;
            // A server on the IOP works while the EE's clock goes on.
            for (uint32_t i = 0u; i < 100000u && !ps2_stubs::rawSifCommandWaits(); ++i)
                env.runtime.eeScheduler().accountCycles(256u);
            ps2_stubs::pumpRawSifCommands(ram, &env.runtime);
            return readGuestStruct<uint32_t>(ram, kReply + 8u);
        }

        bool bind(uint32_t sid)
        {
            command = env.runtime.allocateIopMemory(64u, 64u);
            if (submit(0x80000009u, sid, 0u) != 0x80000008u)
                return false;
            handle = readGuestStruct<uint32_t>(env.rdram.data(), kReply + 36u);
            buffer = readGuestStruct<uint32_t>(env.rdram.data(), kReply + 40u);
            return handle != 0 && buffer != 0;
        }
    };

    // A game with a SIF library of its own: its thread sends a call and sleeps, its handler for channel 5 takes each packet out of the buffer.
    struct SleepingCaller
    {
        RawRpcWire *wire = nullptr;
        int semaphore = 0;
        unsigned interrupts = 0u, empty = 0u, beforeCheckpoint = 0u, afterFirst = 0u, afterSecond = 0u;
        uint64_t sent = 0u, woken = 0u, fields = 0u;
        uint32_t reply = 0u, function = 0u;
    } g_caller;

    constexpr uint32_t kCallerPc = 0x00112000u, kCallerResumePc = 0x00112010u, kCallerHandlerPc = 0x00112020u;

    void callerHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_caller.interrupts;
        g_caller.empty += rdram[RawRpcWire::kReply] == 0u;
        rdram[RawRpcWire::kReply] = 0u;
        runtime->eeScheduler().signalSemaphore(g_caller.semaphore, true);
        ctx->pc = 0u;
    }

    void callerEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_caller.semaphore = runtime->eeScheduler().createSemaphore(0, 8, 0u, 0u);
        runtime->eeScheduler().addIrqHandler(true, 5u, kCallerHandlerPc, true, 0u, 0u, 0u);
        const std::array<uint32_t, 16> packet{64, 0, 0x8000000Au, 0, 0, 1, 2, kAbortRpcClient, 0u, 0u, kAbortRpcReceive, 4, 0, g_caller.wire->handle};
        writeGuestStruct(rdram, RawRpcWire::kCommand, packet);
        std::memset(rdram + RawRpcWire::kReply, 0, 112);
        (void)g_caller.wire->dma(RawRpcWire::kCommand, g_caller.wire->command, sizeof(packet), 0x40u);
        g_caller.sent = runtime->eeScheduler().snapshot().eeCycle;
        ctx->pc = kCallerResumePc;
        runtime->eeScheduler().waitSemaphore(g_caller.semaphore);
    }

    void callerResume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_caller.reply == 0u)
        {
            g_caller.woken = runtime->eeScheduler().snapshot().eeCycle;
            g_caller.fields = runtime->eeScheduler().currentVSyncTick();
            g_caller.reply = readGuestStruct<uint32_t>(rdram, kAbortRpcReceive);
            const std::array<uint32_t, 4> packet{16u, 0u, 0x80000011u, 0u};
            for (int i = 0; i < 2; ++i)
                (void)ps2_stubs::dispatchSifCommand(rdram, runtime, packet[2], packet.data(), sizeof(packet));
            g_caller.beforeCheckpoint = g_caller.interrupts;
        }
        else if (g_caller.afterFirst == 0u)
            g_caller.afterFirst = g_caller.interrupts;
        // The thread does not stop by itself, so only the packets can bring it back to the scheduler before its time slice ends.
        for (int i = 0; i < 100 && !runtime->eeCheckpointDue(8u); ++i)
            if (i == 99)
            {
                g_caller.afterSecond = g_caller.interrupts;
                ctx->pc = 0u;
                runtime->requestStop();
            }
    }

    // Calls at other moments: from a handler of the vertical blank that then goes on for longer than the call takes, and from the handler that has
    // just taken an answer.
    struct HandlerCalls
    {
        RawRpcWire *wire = nullptr;
        std::vector<int> trace; // 1 2: the vertical blank's handler, 3: an answer, 4: the next call, 8 9: something ran in the middle of that handler
        unsigned blanks = 0u, more = 0u, empty = 0u;
        bool inside = false;
        uint32_t reply = 0u;
    } g_handlerCalls;

    constexpr uint32_t kBlankPc = 0x00112030u, kBlankRestPc = 0x00112040u, kAnswerPc = 0x00112050u, kBusyPc = 0x00112060u, kBusyLoopPc = 0x00112070u;

    void sendRawCall(uint8_t *rdram, const RawRpcWire &wire, uint32_t function = 0u, uint32_t size = 0u)
    {
        const std::array<uint32_t, 16> packet{64, 0, 0x8000000Au, 0, 0, 1, 2, kAbortRpcClient, function, size, kAbortRpcReceive, 8, 0, wire.handle};
        writeGuestStruct(rdram, RawRpcWire::kCommand, packet);
        (void)g_handlerCalls.wire->dma(RawRpcWire::kCommand, wire.command, sizeof(packet), 0x40u);
    }

    void answerHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        g_handlerCalls.trace.push_back(g_handlerCalls.inside ? 9 : 3);
        g_handlerCalls.empty += rdram[RawRpcWire::kReply] == 0u;
        rdram[RawRpcWire::kReply] = 0u;
        g_handlerCalls.reply = readGuestStruct<uint32_t>(rdram, kAbortRpcReceive);
        if (g_handlerCalls.more != 0u)
        {
            --g_handlerCalls.more;
            writeGuestU32(rdram, kAbortRpcReceive, 0u);
            g_handlerCalls.trace.push_back(4);
            sendRawCall(rdram, *g_handlerCalls.wire);
        }
        ctx->pc = 0u;
    }

    void blankHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kBlankPc)
        {
            setRegU32(*ctx, 16, 0u);
            ctx->pc = kBlankRestPc; // where the scheduler comes back to
            if (++g_handlerCalls.blanks == 1u)
            {
                g_handlerCalls.inside = true;
                g_handlerCalls.trace.push_back(1);
                sendRawCall(rdram, *g_handlerCalls.wire);
            }
        }
        while (g_handlerCalls.inside && ::getRegU32(ctx, 16) < 40u)
        {
            setRegU32(*ctx, 16, ::getRegU32(ctx, 16) + 1u);
            if (runtime->eeCheckpointDue(5000u))
                return;
        }
        if (g_handlerCalls.inside)
            g_handlerCalls.trace.push_back(2);
        g_handlerCalls.inside = false;
        setRegU32(*ctx, 2, 0u);
        ctx->pc = 0u;
    }

    void busyGame(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kBusyPc)
        {
            runtime->eeScheduler().addIrqHandler(true, 5u, kAnswerPc, true, 0u, 0u, 0u);
            runtime->eeScheduler().addIrqHandler(false, 2u, kBlankPc, true, 0u, 0u, 0u);
            ctx->pc = kBusyLoopPc;
        }
        if (g_handlerCalls.inside)
            g_handlerCalls.trace.push_back(8);
        while (!runtime->eeCheckpointDue(64u))
            if (g_handlerCalls.blanks >= 3u)
            {
                ctx->pc = 0u;
                runtime->requestStop();
                return;
            }
    }

    // The game switches interrupts off, makes a call and stays in that section for three fields. The answer waits, and the scheduler comes by
    // at every vertical blank meanwhile.
    void closedCaller(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kEie = 0x00010000u;
        EeScheduler &scheduler = runtime->eeScheduler();
        if (ctx->pc == kBusyPc)
        {
            scheduler.addIrqHandler(true, 5u, kAnswerPc, true, 0u, 0u, 0u);
            ctx->cop0_status &= ~kEie; // di
            sendRawCall(rdram, *g_handlerCalls.wire);
            ctx->pc = kBusyLoopPc;
        }
        if ((ctx->cop0_status & kEie) == 0u)
        {
            while (scheduler.currentVSyncTick() < 3u)
                if (runtime->eeCheckpointDue(5000u))
                    return;
            g_handlerCalls.trace.push_back(1);
            ctx->cop0_status |= kEie; // ei
        }
        while (scheduler.currentVSyncTick() < 5u)
            if (runtime->eeCheckpointDue(5000u))
                return;
        ctx->pc = 0u;
        runtime->requestStop();
    }

    // A thread that starts a module (LOADFILE, function 6), or calls a server, and sleeps until the answer comes.
    void waitingCaller(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kCallerPc)
        {
            g_caller.semaphore = runtime->eeScheduler().createSemaphore(0, 8, 0u, 0u);
            runtime->eeScheduler().addIrqHandler(true, 5u, kCallerHandlerPc, true, 0u, 0u, 0u);
            std::memset(rdram + RawRpcWire::kReply, 0, 112);
            sendRawCall(rdram, *g_caller.wire, g_caller.function, g_caller.function != 0u ? 260u : 0u);
            ctx->pc = kCallerResumePc;
            runtime->eeScheduler().waitSemaphore(g_caller.semaphore);
        }
        g_caller.reply = readGuestStruct<uint32_t>(rdram, kAbortRpcReceive);
        ctx->pc = 0u;
        runtime->requestStop();
    }

    void runWaitingCaller(TestEnv &env, RawRpcWire &wire, uint32_t function)
    {
        env.runtime.registerFunction(kCallerPc, waitingCaller);
        env.runtime.registerFunction(kCallerResumePc, waitingCaller);
        env.runtime.registerFunction(kCallerHandlerPc, callerHandler);
        g_caller = {};
        g_caller.wire = &wire;
        g_caller.function = function;
        g_handlerCalls = {};
        g_handlerCalls.wire = &wire;
        R5900Context main{};
        main.pc = kCallerPc;
        env.runtime.eeScheduler().reset(env.rdram.data(), main);
    }

    struct AbortRpcRun
    {
        uint32_t function = 0u, mode = 0u;
        bool withCallback = false;
        int32_t result = 123, busy = 123, semaphore = -1;
        std::array<int32_t, 3> polls{123, 123, 123};
        uint32_t resumed = 0u, callbacks = 0u, fallbackCalls = 0u, callbackArgument = 0u;
    } g_abortRpcRun;

    void abortRpcCallback(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        ++g_abortRpcRun.callbacks;
        g_abortRpcRun.callbackArgument = ::getRegU32(ctx, 4);
        ctx->pc = 0u;
    }

    void abortRpcFallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        ++g_abortRpcRun.fallbackCalls;
        writeGuestU32(rdram, kAbortRpcBuffer, kFallbackReply);
        setRegU32(*ctx, 2, kAbortRpcBuffer);
        ctx->pc = 0u;
    }

    void abortRpcEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // Create the completion semaphore after scheduler.reset(), which clears EE semaphores.
        const std::array<uint32_t, 6> sema{0u, 4u, 0u, 0u, 0u, 0u};
        std::memcpy(rdram + kAbortRpcSema, sema.data(), sizeof(sema));
        setRegU32(*ctx, 4, kAbortRpcSema);
        CreateSema(rdram, ctx, runtime);
        g_abortRpcRun.semaphore = getRegS32(*ctx, 2);
        auto client = readGuestStruct<SifRpcClientData>(rdram, kAbortRpcClient);
        client.hdr.sema_id = g_abortRpcRun.semaphore;
        writeGuestStruct(rdram, kAbortRpcClient, client);
        setRegU32(*ctx, 4, kAbortRpcClient);
        setRegU32(*ctx, 5, g_abortRpcRun.function);
        setRegU32(*ctx, 6, g_abortRpcRun.mode);
        setRegU32(*ctx, 7, kAbortRpcSend);
        setRegU32(*ctx, 8, 8u);
        setRegU32(*ctx, 9, kAbortRpcReceive);
        setRegU32(*ctx, 10, 8u);
        setRegU32(*ctx, 11, g_abortRpcRun.withCallback ? kAbortRpcCallback : 0u);
        setRegU32(*ctx, 29, K_STACK_ADDR);
        writeGuestU32(rdram, K_STACK_ADDR, kAbortRpcArgument);
        ctx->pc = kAbortRpcResume;
        SifCallRpc(rdram, ctx, runtime);
    }

    void abortRpcResume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_abortRpcRun.resumed;
        g_abortRpcRun.result = getRegS32(*ctx, 2);
        setRegU32(*ctx, 4, kAbortRpcClient);
        SifCheckStatRpc(rdram, ctx, runtime);
        g_abortRpcRun.busy = getRegS32(*ctx, 2);
        for (auto &poll : g_abortRpcRun.polls)
        {
            setRegU32(*ctx, 4, static_cast<uint32_t>(g_abortRpcRun.semaphore));
            PollSema(rdram, ctx, runtime);
            poll = getRegS32(*ctx, 2);
        }
        ctx->pc = 0u;
        runtime->requestStop();
    }

    ps2x::iop::ModuleLoadResult loadAbortRpcIrx(TestEnv &env, bool abortHandler, uint32_t sid = kAbortRpcSid)
    {
        // Same flat ELF/import-registration pattern as the IOP smoke fixture. No files or cards.
        const std::array<uint32_t, 13> elf{
            0x464C457Fu, 0x00010101u, 0u, 0u, 0x00080002u, 1u, 0x10000u,
            52u, 0u, 0u, 0x00200034u, 1u, 0u};
        const std::array<uint32_t, 8> program{1u, 0x100u, 0x10000u, 0x10000u, 0x500u, 0x500u, 7u, 4u};
        const uint32_t entry[] = {
            0x27BDFFE0u, 0xAFBF001Cu, // stack frame, saved ra
            0x3C040001u, 0x34840200u, // server data
            0x3C050000u | (sid >> 16u), 0x34A50000u | (sid & 0xFFFFu),
            0x3C060001u, 0x34C60300u, 0x3C070001u, 0x34E70400u,
            0xAFA00010u, 0xAFA00014u, 0xAFA00018u,
            0x0C004045u, 0u, // jal 0x10114 (sceSifRegisterRpc)
            0x8FBF001Cu, 0u, 0x27BD0020u, 0x03E00008u, 0x24020002u,
        };
        const uint32_t sifcmd[] = {
            0x41E00000u, 0u, 0x101u, 0x63666973u, 0x0000646Du,
            0x03E00008u, 0x24000011u, 0u, 0u};
        const uint32_t thbase[] = {
            0x41E00000u, 0u, 0x101u, 0x61626874u, 0x00006573u,
            0x03E00008u, 0x24000008u, 0u, 0u};
        const uint32_t reply = abortHandler ? kPartialReply : kNativeReply;
        const uint32_t handler[] = {
            0x3C080001u, 0x8D090480u, 0u, 0x25290001u, 0xAD090480u, // execution counter
            0x3C020001u, 0x34420400u,
            0x3C090000u | (reply >> 16u), 0x35290000u | (reply & 0xFFFFu), 0xAC490000u,
            abortHandler ? 0x08004065u : 0x03E00008u, 0u, // j ExitThread at 0x10194, original ra unchanged
        };
        static_assert(sizeof(entry) <= 0x100u && sizeof(sifcmd) <= 0x80u && sizeof(thbase) <= 0x80u);
        std::array<uint8_t, 0x600> image{};
        std::memcpy(image.data(), elf.data(), sizeof(elf));
        std::memcpy(image.data() + sizeof(elf), program.data(), sizeof(program));
        std::memcpy(image.data() + 0x100u, entry, sizeof(entry));
        std::memcpy(image.data() + 0x200u, sifcmd, sizeof(sifcmd));
        std::memcpy(image.data() + 0x280u, thbase, sizeof(thbase));
        std::memcpy(image.data() + 0x400u, handler, sizeof(handler));
        if (!env.runtime.memory().initialize())
            return {};
        std::memcpy(env.runtime.memory().getRDRAM() + 0x70000u, image.data(), image.size());
        return env.runtime.loadIopModuleBuffer(0x70000u);
    }

    void runAbortRpcScenario(TestCase &t, unsigned variant, uint32_t mode, bool withCallback)
    {
        // 0: native abort; 1: native success; 2: legitimate HLE/no-signal near match; 3: EE fallback control.
        TestEnv env;
        g_abortRpcRun = {};
        g_abortRpcRun.mode = mode;
        g_abortRpcRun.withCallback = withCallback;
        uint32_t sid = kAbortRpcSid;
        if (variant < 2u)
        {
            const auto loaded = loadAbortRpcIrx(env, variant == 0u);
            t.IsTrue(loaded.handled && loaded.moduleId > 0 && loaded.startResult == 2,
                     "native runtime-abort fixture must register its RPC handler");
            if (loaded.moduleId <= 0) return;
            t.IsTrue(PS2IopTransport::hasEmulatedRpcServer(&env.runtime, sid), "native SID must not use an HLE stand-in");
        }
        else if (variant == 2u)
        {
            sid = 0x80001300u;
            g_abortRpcRun.function = 0x80001363u;
            t.IsTrue(env.runtime.loadIopModule("rom0:DBCMAN").moduleId > 0, "near-match HLE route must load");
            const auto nearMatch = callIop(env, sid, g_abortRpcRun.function, 0u, 0u, 0u, 0u);
            t.IsTrue(nearMatch.handled && !nearMatch.signalCompletion && !nearMatch.signalNowaitCompletion &&
                     nearMatch.callbackPolicy == ps2x::iop::CallbackPolicy::RuntimeDefault,
                     "near-match control must really be handled without completion signals");
        }
        else sid = 0x20000418u;
        env.runtime.registerFunction(kAbortRpcEntry, abortRpcEntry);
        env.runtime.registerFunction(kAbortRpcResume, abortRpcResume);
        env.runtime.registerFunction(kAbortRpcCallback, abortRpcCallback);
        env.runtime.registerFunction(kAbortRpcFallback, abortRpcFallback);
        SifInitRpc(env.rdram.data(), &env.ctx, &env.runtime);
        setRegU32(env.ctx, 4, kAbortRpcQueue); setRegU32(env.ctx, 5, 1u);
        SifSetRpcQueue(env.rdram.data(), &env.ctx, &env.runtime);
        setRegU32(env.ctx, 29, K_STACK_ADDR);
        writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x10u, 0u);
        writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x14u, 0u);
        writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x18u, kAbortRpcQueue);
        setRegU32(env.ctx, 4, kAbortRpcServer); setRegU32(env.ctx, 5, sid);
        setRegU32(env.ctx, 6, variant == 2u ? 0u : kAbortRpcFallback);
        setRegU32(env.ctx, 7, kAbortRpcBuffer);
        SifRegisterRpc(env.rdram.data(), &env.ctx, &env.runtime);
        setRegU32(env.ctx, 4, kAbortRpcClient); setRegU32(env.ctx, 5, sid); setRegU32(env.ctx, 6, 0u);
        SifBindRpc(env.rdram.data(), &env.ctx, &env.runtime);
        const auto client = readGuestStruct<SifRpcClientData>(env.rdram.data(), kAbortRpcClient);
        t.Equals(client.server, kAbortRpcServer, "runtime fixture must bind its real EE descriptor");
        const std::array<uint32_t, 2> payload{0x1234ABCDu, 0x76543210u};
        std::memcpy(env.rdram.data() + kAbortRpcSend, payload.data(), sizeof(payload));
        std::array<uint8_t, 32> expected{};
        expected.fill(0xA5u);
        std::memcpy(env.rdram.data() + kAbortRpcReceive - 8u, expected.data(), expected.size());
        if (variant != 0u)
        {
            const std::array<uint32_t, 2> reply{
                variant == 1u ? kNativeReply : variant == 2u ? 0x0310u : kFallbackReply,
                variant == 2u ? 0x0310u : payload[1]};
            std::memcpy(expected.data() + 8u, reply.data(), sizeof(reply));
        }
        R5900Context main{};
        main.pc = kAbortRpcEntry;
        env.runtime.eeScheduler().reset(env.rdram.data(), main);
        env.runtime.eeScheduler().run();
        t.Equals(g_abortRpcRun.result, variant == 0u ? -1 : KE_OK,
                 "aborted native RPC must return -1, while success and near matches remain successful");
        t.Equals(g_abortRpcRun.resumed, 1u, "RPC syscall caller must resume exactly once");
        t.Equals(g_abortRpcRun.busy, 0, "RPC abort must clear client busy as error cleanup");
        t.IsTrue(std::memcmp(env.rdram.data() + kAbortRpcReceive - 8u, expected.data(), expected.size()) == 0,
                 "RPC must preserve aborted receive bytes and guards, or return only the successful bounded reply");
        t.Equals(g_abortRpcRun.fallbackCalls, variant == 3u ? 1u : 0u,
                 "native abort/success must not enter EE fallback; unhandled control must still dispatch it");
        const uint32_t expectedCallbacks = variant != 0u && withCallback ? 1u : 0u;
        t.Equals(g_abortRpcRun.callbacks, expectedCallbacks, "aborted RPC must not call its registered end function");
        t.Equals(g_abortRpcRun.callbackArgument, expectedCallbacks != 0u ? kAbortRpcArgument : 0u,
                 "successful end callback must retain its parameter");
        t.IsTrue(g_abortRpcRun.semaphore > 0, "completion semaphore must be valid, not an invalid-ID false negative");
        const unsigned signals = variant == 1u ? ((mode & K_SIF_RPC_MODE_NOWAIT) != 0u ? 2u : 1u) : 0u;
        for (unsigned i = 0; i < g_abortRpcRun.polls.size(); ++i)
            t.Equals(g_abortRpcRun.polls[i], i < signals ? g_abortRpcRun.semaphore : KE_SEMA_ZERO,
                     "abort/no-signal near match must not signal completion; native success keeps existing signaling");
        if (variant < 2u)
        {
            uint32_t executions = 0u;
            t.IsTrue(env.runtime.readIopMemory(0x10480u, &executions, sizeof(executions)) && executions == 1u,
                     "native handler must actually execute exactly once before return/abort");
        }
    }
}

void register_ps2_sif_rpc_tests()
{
    MiniTest::Case("PS2SifRpc", [](TestCase &tc)
    {
        if (!ps2x::iop::legacyCardEnabled())
        tc.Run("both card SIDs use the registered guest over raw SIF", [](TestCase &t)
        {
            for (auto sid : {IOP_SID_MCSERV, 0x80000480u})
            {
                TestEnv env;
                t.IsTrue(loadAbortRpcIrx(env, false, sid).moduleId > 0, "native module");
                RawRpcWire wire(env);
                t.IsTrue(wire.bind(sid), "raw card bind");
                t.Equals(wire.submit(0x8000000Au, 0u, 0u), 0x80000008u, "CALL reply");
                t.Equals(readGuestStruct<uint32_t>(env.rdram.data(), kAbortRpcReceive), kNativeReply,
                         "guest card reply");
                uint32_t executions = 0;
                t.IsTrue(env.runtime.readIopMemory(0x10480u, &executions, sizeof(executions)) && executions == 1,
                         "guest card handler must run once");
            }
        });

        tc.Run("a caller sleeps until the IOP answers, and every packet is one interrupt", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(loadAbortRpcIrx(env, false).moduleId > 0, "native module");
            RawRpcWire wire(env);
            t.IsTrue(wire.bind(kAbortRpcSid), "bind");
            env.runtime.registerFunction(kCallerPc, callerEntry);
            env.runtime.registerFunction(kCallerResumePc, callerResume);
            env.runtime.registerFunction(kCallerHandlerPc, callerHandler);
            g_caller = {};
            g_caller.wire = &wire;
            R5900Context main{};
            main.pc = kCallerPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), main);
            env.runtime.eeScheduler().run();
            t.Equals(g_caller.reply, kNativeReply, "the result should be there when the caller wakes");
            t.Equals(g_caller.fields, uint64_t{0u}, "the caller should not sleep until the next vertical blank");
            t.IsTrue(g_caller.woken - g_caller.sent > 8u && g_caller.woken - g_caller.sent < 20000u, "the call should take the time that the IOP needs for it");
            t.Equals(g_caller.beforeCheckpoint, 1u, "a packet should not come before a checkpoint");
            t.Equals(g_caller.afterSecond, 3u, "two more packets should give two more interrupts, without waiting for the end of the time slice");
            t.Equals(g_caller.empty, 0u, "no interrupt without a packet");
        });

        tc.Run("a call from a handler is answered after that handler", [](TestCase &t)
        {
            for (const unsigned more : {0u, 3u}) // the handler of an answer makes this many calls more
            {
                TestEnv env;
                t.IsTrue(loadAbortRpcIrx(env, false).moduleId > 0, "native module");
                RawRpcWire wire(env);
                t.IsTrue(wire.bind(kAbortRpcSid), "bind");
                env.runtime.registerFunction(kBusyPc, busyGame);
                env.runtime.registerFunction(kBusyLoopPc, busyGame);
                env.runtime.registerFunction(kBlankPc, blankHandler);
                env.runtime.registerFunction(kBlankRestPc, blankHandler);
                env.runtime.registerFunction(kAnswerPc, answerHandler);
                g_handlerCalls = {};
                g_handlerCalls.wire = &wire;
                g_handlerCalls.more = more;
                std::memset(env.rdram.data() + RawRpcWire::kReply, 0, 112);
                R5900Context main{};
                main.pc = kBusyPc;
                env.runtime.eeScheduler().reset(env.rdram.data(), main);
                env.runtime.eeScheduler().run();
                std::vector<int> order{1, 2, 3};
                for (unsigned i = 0u; i < more; ++i)
                    order.insert(order.end(), {4, 3});
                t.IsTrue(g_handlerCalls.trace == order, "the handler runs to its end, then every answer comes once");
                t.Equals(g_handlerCalls.reply, kNativeReply, "the result belongs to the call");
                t.Equals(g_handlerCalls.empty, 0u, "no interrupt without a packet");
            }
        });

        tc.Run("an answer waits while the game has interrupts off, and comes once", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(loadAbortRpcIrx(env, false).moduleId > 0, "native module");
            RawRpcWire wire(env);
            t.IsTrue(wire.bind(kAbortRpcSid), "bind");
            env.runtime.registerFunction(kBusyPc, closedCaller);
            env.runtime.registerFunction(kBusyLoopPc, closedCaller);
            env.runtime.registerFunction(kAnswerPc, answerHandler);
            g_handlerCalls = {};
            g_handlerCalls.wire = &wire;
            std::memset(env.rdram.data() + RawRpcWire::kReply, 0, 112);
            R5900Context main{};
            main.pc = kBusyPc;
            env.runtime.eeScheduler().reset(env.rdram.data(), main);
            env.runtime.eeScheduler().run();
            t.IsTrue(g_handlerCalls.trace == std::vector<int>{1, 3}, "the answer comes once, when interrupts are on again");
            t.Equals(g_handlerCalls.reply, kNativeReply, "the result belongs to the call");
            t.Equals(g_handlerCalls.empty, 0u, "no interrupt without a packet");
        });

        tc.Run("a module start over the wire is answered when the module has started", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(loadAbortRpcIrx(env, false).moduleId > 0, "native module");
            std::vector<uint8_t> image(0x600u);
            std::memcpy(image.data(), env.runtime.memory().getRDRAM() + 0x70000u, image.size());
            RawRpcWire wire(env);
            t.IsTrue(wire.bind(0x80000006u), "bind LOADFILE");
            const uint32_t address = env.runtime.allocateIopMemory(static_cast<uint32_t>(image.size()), 64u);
            const std::array<uint32_t, 65> arguments{address, 0u};
            t.IsTrue(address != 0u && env.runtime.writeIopMemory(address, image.data(), image.size()) &&
                     env.runtime.writeIopMemory(wire.buffer, arguments.data(), sizeof(arguments)), "the image is in the IOP's memory");
            runWaitingCaller(env, wire, 6u);
            env.runtime.eeScheduler().run();
            t.IsTrue(static_cast<int32_t>(g_caller.reply) > 0, "the answer has the module's number");
            t.Equals(g_caller.interrupts, 1u, "one answer");
            t.Equals(g_caller.empty, 0u, "no interrupt without a packet");
        });

        tc.Run("the end of the program does not wait for an answer of the IOP", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(loadAbortRpcIrx(env, true).moduleId > 0, "native module"); // its server never answers
            RawRpcWire wire(env);
            t.IsTrue(wire.bind(kAbortRpcSid), "bind");
            runWaitingCaller(env, wire, 0u);
            std::thread window([&env]
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                env.runtime.requestStop();
            });
            env.runtime.eeScheduler().run();
            window.join();
            t.Equals(g_caller.interrupts, 0u, "no answer came");
            t.Equals(g_caller.reply, 0u, "the caller did not wake");
        });

        tc.Run("raw RPC preserves transferred arguments after EE source reuse without touching the guest heap", [](TestCase &t)
        {
            TestEnv env;
            t.IsTrue(env.runtime.loadIopModule("rom0:LIBSD").moduleId > 0, "load service");
            RawRpcWire wire(env);
            t.IsTrue(wire.bind(IOP_SID_LIBSD), "raw bind");
            const std::array<uint32_t, 5> arg{3, 0, 0x1000, 0x120000, 0};
            auto *ram = env.rdram.data();
            writeGuestStruct(ram, kAbortRpcSend, arg);
            t.IsTrue(wire.dma(kAbortRpcSend, wire.buffer, sizeof(arg)), "send descriptor");
            std::memset(ram + kAbortRpcSend, 0, sizeof(arg));
            const auto base = env.runtime.guestHeapBase();
            std::array<uint8_t, 128> canary;
            canary.fill(0xA5);
            writeGuestStruct(ram, base, canary);
            t.Equals(wire.submit(0x8000000Au, 0x8010, sizeof(arg)), 0x80000008u, "CALL reply");
            t.IsTrue(std::memcmp(ram + ps2_stubs::kRawRpcScratch, arg.data(), sizeof(arg)) == 0,
                     "service must see transferred descriptor");
            t.IsTrue(std::memcmp(ram + base, canary.data(), canary.size()) == 0, "guest allocator bytes changed");
        });

        tc.Run("FILEIO opens and reads a ROM file over the wire", [](TestCase &t)
        {
            PS2RomProfile profile;
            profile.id = "fileio-wire";
            profile.matcher.elfName = "fileio_wire_test.elf";
            std::vector<uint8_t> contents(300);
            for (size_t i = 0; i < contents.size(); ++i)
                contents[i] = static_cast<uint8_t>(i * 7u + 1u);
            profile.files["WIRE"] = contents;
            PS2RomDevice::registerProfile(std::move(profile));

            TestEnv env;
            std::string error;
            t.IsTrue(env.runtime.romDevice().configure({"fileio_wire_test.elf", 0u, 0u}, &error), "ROM profile");
            RawRpcWire wire(env);
            auto *ram = env.rdram.data();
            static constexpr uint32_t kBuffers[] = {0x3A000u, 0x3A440u}, kResult = 0x3B000u, kData = 0x3C000u;
            uint32_t turn = 0u;
            const auto send = [&](uint32_t function, const void *data, uint32_t size)
            {
                std::memcpy(ram + kAbortRpcSend, data, size);
                writeGuestU32(ram, kAbortRpcReceive, 0xCCCCCCCCu);
                return wire.dma(kAbortRpcSend, wire.buffer, size) &&
                       wire.submit(0x8000000Au, function, size) == 0x80000008u;
            };
            // Returns the result word after checking the command that announces it.
            const auto result = [&](uint32_t function, uint32_t semaphore)
            {
                t.Equals(readGuestStruct<uint32_t>(ram, kAbortRpcReceive), 1u, "request accepted");
                std::memset(ram + RawRpcWire::kReply, 0, 112);
                ps2_stubs::pumpRawSifCommands(ram, &env.runtime);
                const auto command = readGuestStruct<std::array<uint32_t, 4>>(ram, RawRpcWire::kReply);
                t.Equals(command[2], 0x80000011u, "result command");
                t.Equals(command[3], turn, "buffer in use");
                const auto words = readGuestStruct<std::array<uint32_t, 5>>(ram, kBuffers[turn]);
                turn ^= 1u;
                t.Equals(words[0], semaphore, "semaphore");
                t.Equals(words[1], function, "function");
                t.Equals(words[2], kResult, "result address");
                t.Equals(words[3], 4u, "result size");
                return static_cast<int32_t>(words[4]);
            };
            t.IsTrue(wire.bind(0x80000001u), "FILEIO binds");
            t.IsTrue(send(0xFFu, kBuffers, sizeof(kBuffers)), "initialize");
            t.Equals(readGuestStruct<uint32_t>(ram, kAbortRpcReceive), 0x30303033u, "retail version 3000");

            struct Open
            {
                uint32_t semaphore, result, size, flags, mode;
                char name[0x400];
                uint32_t index;
            };
            const auto open = [&](const char *name, uint32_t flags)
            {
                Open request{5u, kResult, 4u, flags, 0u, {}, 0u};
                std::strncpy(request.name, name, sizeof(request.name) - 1u);
                t.IsTrue(send(0u, &request, sizeof(request)), "open call");
                return result(0u, 5u);
            };
            t.Equals(open("rom0:NOTHERE", 1u), -2, "missing file");
            t.Equals(open("rom0:WIRE", 2u), -13, "ROM is read only");
            t.Equals(open("mc0:WIRE", 1u), -19, "no such device here");
            const int32_t fd = open("rom0:WIRE", 1u);
            t.IsTrue(fd > 0, "open");

            const auto read = [&](uint32_t destination, uint32_t size)
            {
                const std::array<uint32_t, 8> request{6u, kResult, 4u, static_cast<uint32_t>(fd), destination, size, 0u, 0u};
                t.IsTrue(send(2u, request.data(), sizeof(request)), "read call");
                const uint32_t used = kBuffers[turn];
                const int32_t count = result(2u, 6u);
                // What the retail handler does with the unaligned ends.
                const auto ends = readGuestStruct<std::array<uint32_t, 4>>(ram, used + 20u);
                std::memcpy(ram + ends[2], ram + used + 36u, ends[0]);
                std::memcpy(ram + ends[3], ram + used + 100u, ends[1]);
                return count;
            };
            std::memset(ram + kData, 0xEE, 0x200);
            t.Equals(read(kData, 14u), 14, "short read");
            t.IsTrue(std::memcmp(ram + kData, contents.data(), 14) == 0 && ram[kData + 14] == 0xEE, "short read bytes");
            const std::array<uint32_t, 7> seek{7u, kResult, 4u, static_cast<uint32_t>(fd), 3u, 0u, 0u};
            t.IsTrue(send(4u, seek.data(), sizeof(seek)), "seek call");
            t.Equals(result(4u, 7u), 3, "seek");
            std::memset(ram + kData, 0xEE, 0x200);
            t.Equals(read(kData + 5u, 230u), 230, "unaligned read");
            t.IsTrue(std::memcmp(ram + kData + 5, contents.data() + 3, 230) == 0 && ram[kData + 4] == 0xEE &&
                         ram[kData + 235] == 0xEE, "unaligned read bytes");
            t.Equals(read(kData, 200u), 67, "read at the end of the file");
            t.IsTrue(std::memcmp(ram + kData, contents.data() + 233, 67) == 0, "last bytes");
            t.Equals(read(kData, 200u), 0, "end of file");

            const std::array<uint32_t, 5> close{8u, kResult, 4u, static_cast<uint32_t>(fd), 0u};
            t.IsTrue(send(1u, close.data(), sizeof(close)), "close call");
            t.Equals(result(1u, 8u), 0, "close");
            t.IsTrue(send(1u, close.data(), sizeof(close)), "second close call");
            t.Equals(result(1u, 8u), -9, "a closed descriptor is refused");
            t.IsTrue(send(6u, close.data(), sizeof(close)), "call without an implementation");
            t.Equals(readGuestStruct<uint32_t>(ram, kAbortRpcReceive), 0u, "it is refused, not faked");
        });

        tc.Run("IOP reset invalidates raw server buffers before rebind", [](TestCase &t)
        {
            TestEnv env;
            RawRpcWire wire(env);
            t.IsTrue(wire.bind(0x80000003u), "bind before reset");
            const uint32_t oldBuffer = wire.buffer;
            PS2IopTransport::reset(&env.runtime);
            const uint32_t reserved = env.runtime.allocateIopMemory(1024u, 64u);
            const uint32_t canary = 0xDADACAFEu;
            t.IsTrue(oldBuffer >= reserved && oldBuffer + 4u <= reserved + 1024u &&
                     env.runtime.writeIopMemory(oldBuffer, &canary, sizeof(canary)), "new allocation must cover old buffer");
            t.IsTrue(wire.bind(0x80000003u), "bind after reset without reinitializing SIF");
            writeGuestU32(env.rdram.data(), kAbortRpcSend, 128u);
            t.IsTrue(wire.dma(kAbortRpcSend, wire.buffer, 4u), "transfer to rebound server");
            uint32_t actual = 0;
            t.IsTrue(env.runtime.readIopMemory(oldBuffer, &actual, sizeof(actual)) && actual == canary,
                     "server DMA overwrote the new owner of the old buffer");
        });

        tc.Run("raw RPC_END requires normal native handler return", [](TestCase &t)
        {
            for (bool abort : {true, false})
            {
                TestEnv env;
                t.IsTrue(loadAbortRpcIrx(env, abort).moduleId > 0, "native module");
                RawRpcWire wire(env);
                t.IsTrue(wire.bind(kAbortRpcSid), "raw physical bind");
                auto *ram = env.rdram.data();
                writeGuestU32(ram, kAbortRpcReceive, 0xCCCCCCCCu);
                t.Equals(wire.submit(0x8000000Au, 0u, 0u), abort ? 0u : 0x80000008u, "wrong RPC_END");
                t.Equals(readGuestStruct<uint32_t>(ram, kAbortRpcReceive), abort ? 0xCCCCCCCCu : kNativeReply,
                         "wrong physical receive bytes");
                uint32_t executions = 0;
                t.IsTrue(env.runtime.readIopMemory(0x10480u, &executions, sizeof(executions)) && executions == 1,
                         "physical handler must run once");
                t.IsFalse(env.runtime.eeScheduler().hasInvocation(GuestInvocationKind::SifCommand, 0x80000008u),
                          "no EE end callback may be queued");
            }
        });

        tc.Run("native RPC abort returns an error without publishing completion", [](TestCase &t)
        {
            for (const uint32_t mode : {0u, K_SIF_RPC_MODE_NOWAIT})
                for (const bool callback : {false, true}) runAbortRpcScenario(t, 0u, mode, callback);
        });

        tc.Run("native RPC success preserves replies callbacks and completion", [](TestCase &t)
        {
            for (const uint32_t mode : {0u, K_SIF_RPC_MODE_NOWAIT})
                for (const bool callback : {false, true}) runAbortRpcScenario(t, 1u, mode, callback);
        });

        tc.Run("handled no-signal RPC near match is not treated as an abort", [](TestCase &t)
        {
            for (const uint32_t mode : {0u, K_SIF_RPC_MODE_NOWAIT})
                for (const bool callback : {false, true}) runAbortRpcScenario(t, 2u, mode, callback);
        });

        tc.Run("unhandled RPC still dispatches the registered EE fallback", [](TestCase &t)
        {
            runAbortRpcScenario(t, 3u, K_SIF_RPC_MODE_NOWAIT, true);
        });

        tc.Run("SifInitRpc does not reset the running IOP", [](TestCase &t)
        {
            TestEnv env;

            env.runtime.eeScheduler().accountCycles(800u);
            const uint64_t cyclesBeforeInit = env.runtime.iopDebugSnapshot().emulatorCycles;
            t.IsTrue(cyclesBeforeInit != 0u, "IOP cycle counter should advance before RPC initialization");

            SifInitRpc(env.rdram.data(), &env.ctx, &env.runtime);

            t.Equals(env.runtime.iopDebugSnapshot().emulatorCycles, cyclesBeforeInit,
                     "SifInitRpc must not reboot or reset the IOP");
        });

        tc.Run("SifLoadModule validates ROM modules and activates their HLE service", [](TestCase &t)
        {
            TestEnv env;
            constexpr uint32_t kPathAddress = 0x00021000u;

            const auto load = [&](std::string_view path)
            {
                std::memcpy(env.rdram.data() + kPathAddress, path.data(), path.size());
                env.rdram[kPathAddress + path.size()] = 0u;
                setRegU32(env.ctx, 4, kPathAddress);
                setRegU32(env.ctx, 5, 0u);
                setRegU32(env.ctx, 6, 0u);
                SifLoadModule(env.rdram.data(), &env.ctx, &env.runtime);
                return getRegS32(env.ctx, 2);
            };

            t.Equals(load("rom0:NOT_A_REAL_MODULE"), -1,
                     "SifLoadModule must reject unknown ROM modules instead of fabricating success");

            const int32_t libsdId = load("rom0:LIBSD");
            t.IsTrue(libsdId > 0, "registered no-BIOS ROM module should receive a real managed ID");

            const auto snapshot = env.runtime.iopDebugSnapshot();
            bool libsdActive = false;
            for (const auto &service : snapshot.services)
            {
                if (service.name == "libsd")
                {
                    libsdActive = service.active;
                    break;
                }
            }
            t.IsTrue(libsdActive, "loading LIBSD should activate its HLE RPC route");
        });

        tc.Run("emulated RPC bind waits for a registered IOP server", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kClientAddr = 0x00021F00u;
            constexpr uint32_t kUnregisteredSid = 0x13572468u;

            SifInitRpc(env.rdram.data(), &env.ctx, &env.runtime);
            setRegU32(env.ctx, 4, kClientAddr);
            setRegU32(env.ctx, 5, kUnregisteredSid);
            setRegU32(env.ctx, 6, 0u);
            SifBindRpc(env.rdram.data(), &env.ctx, &env.runtime);

            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifBindRpc transport should complete");
            const SifRpcClientData client = readGuestStruct<SifRpcClientData>(env.rdram.data(), kClientAddr);
            t.Equals(client.server, 0u,
                     "client server pointer must stay null until the emulated IRX registers its SID");
        });

        tc.Run("register bind call updates descriptors and payload", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kQdAddr = 0x00022000u;
            constexpr uint32_t kSdAddr = 0x00022100u;
            constexpr uint32_t kClientAddr = 0x00022200u;
            constexpr uint32_t kServerBufAddr = 0x00022300u;
            constexpr uint32_t kClientCbufAddr = 0x00022400u;
            constexpr uint32_t kSendAddr = 0x00022500u;
            constexpr uint32_t kRecvAddr = 0x00022600u;
            constexpr uint32_t kSid = 0x20000111u;

            SifInitRpc(env.rdram.data(), &env.ctx, &env.runtime);

            setRegU32(env.ctx, 4, kQdAddr);
            setRegU32(env.ctx, 5, 0x33u);
            SifSetRpcQueue(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifSetRpcQueue should succeed");

            setRegU32(env.ctx, 29, K_STACK_ADDR);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x10u, 0x9000u);          // cfunc
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x14u, kClientCbufAddr);  // cbuf
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x18u, kQdAddr);          // qd

            setRegU32(env.ctx, 4, kSdAddr);
            setRegU32(env.ctx, 5, kSid);
            setRegU32(env.ctx, 6, 0u); // no server callback
            setRegU32(env.ctx, 7, kServerBufAddr);
            SifRegisterRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifRegisterRpc should succeed");

            const SifRpcDataQueue qdAfterRegister = readGuestStruct<SifRpcDataQueue>(env.rdram.data(), kQdAddr);
            const SifRpcServerData sdAfterRegister = readGuestStruct<SifRpcServerData>(env.rdram.data(), kSdAddr);
            t.Equals(qdAfterRegister.link, kSdAddr, "queue link should point at registered server");
            t.Equals(static_cast<uint32_t>(sdAfterRegister.sid), kSid, "server sid should match registered sid");
            t.Equals(sdAfterRegister.buf, kServerBufAddr, "server buf should match register arg");
            t.Equals(sdAfterRegister.cbuf, kClientCbufAddr, "server cbuf should match stack arg");
            t.Equals(sdAfterRegister.base, kQdAddr, "server base should point to queue");

            setRegU32(env.ctx, 4, kClientAddr);
            setRegU32(env.ctx, 5, kSid);
            setRegU32(env.ctx, 6, 0u);
            SifBindRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifBindRpc should succeed");

            const SifRpcClientData clientAfterBind = readGuestStruct<SifRpcClientData>(env.rdram.data(), kClientAddr);
            t.Equals(clientAfterBind.server, kSdAddr, "client should bind to registered server");
            t.Equals(clientAfterBind.buf, kServerBufAddr, "client buf should mirror server buf");
            t.Equals(clientAfterBind.cbuf, kClientCbufAddr, "client cbuf should mirror server cbuf");

            std::array<uint8_t, 16> payload{};
            for (size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<uint8_t>(0x50u + i);
            }
            std::memcpy(env.rdram.data() + kSendAddr, payload.data(), payload.size());
            std::memset(env.rdram.data() + kServerBufAddr, 0, payload.size());
            std::memset(env.rdram.data() + kRecvAddr, 0, payload.size());

            setRegU32(env.ctx, 4, kClientAddr);
            setRegU32(env.ctx, 5, 0x55u);
            setRegU32(env.ctx, 6, 0u);
            setRegU32(env.ctx, 7, kSendAddr);
            setRegU32(env.ctx, 8, static_cast<uint32_t>(payload.size()));
            setRegU32(env.ctx, 9, kRecvAddr);
            setRegU32(env.ctx, 10, static_cast<uint32_t>(payload.size()));
            setRegU32(env.ctx, 11, 0u);
            setRegU32(env.ctx, 29, K_STACK_ADDR);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x00u, 0u); // endParam

            SifCallRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifCallRpc should succeed");

            const SifRpcServerData sdAfterCall = readGuestStruct<SifRpcServerData>(env.rdram.data(), kSdAddr);
            t.Equals(sdAfterCall.client, kClientAddr, "server should record caller client pointer");
            t.Equals(static_cast<uint32_t>(sdAfterCall.rpc_number), 0x55u, "server rpc_number should match request");
            t.Equals(static_cast<uint32_t>(sdAfterCall.size), static_cast<uint32_t>(payload.size()), "server size should match sendSize");
            t.Equals(sdAfterCall.recvbuf, kRecvAddr, "server recvbuf should match request recv pointer");
            t.Equals(static_cast<uint32_t>(sdAfterCall.rsize), static_cast<uint32_t>(payload.size()), "server rsize should match recvSize");
            t.Equals(static_cast<uint32_t>(sdAfterCall.rmode), 1u, "blocking call should set rmode to 1");

            t.IsTrue(std::memcmp(env.rdram.data() + kServerBufAddr, payload.data(), payload.size()) == 0,
                     "send payload should be copied into server buffer");
            t.IsTrue(std::memcmp(env.rdram.data() + kRecvAddr, payload.data(), payload.size()) == 0,
                     "unhandled RPC should copy payload into recv buffer");

            setRegU32(env.ctx, 4, kClientAddr);
            SifCheckStatRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), 0, "SifCheckStatRpc should report not busy after synchronous completion");
        });

#ifdef REAPE3_DEV_LEGACY_MC
        if (ps2x::iop::legacyCardEnabled())
        tc.Run("MCSERV RPC init and get info report a formatted PS2 card", [](TestCase &t)
        {
            TestEnv env;
            const auto mcservModule = env.runtime.loadIopModule("rom0:MCSERV");
            t.IsTrue(mcservModule.moduleId > 0, "MCSERV test should load its IOP module first");
            ScopedTempDir temp("mcserv_rpc");

            const PS2Runtime::IoPaths oldPaths = PS2Runtime::getIoPaths();
            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = temp.path;
            ioPaths.hostRoot = temp.path;
            ioPaths.cdRoot = temp.path;
            ioPaths.mcRoot = temp.path / "mc0";
            PS2Runtime::setIoPaths(ioPaths);

            constexpr uint32_t kSendAddr = 0x00034000u;
            constexpr uint32_t kRecvAddr = 0x00035000u;
            constexpr uint32_t kEndParamAddr = 0x00036000u;

            const ps2x::iop::RpcResult initResult =
                callIop(env, IOP_SID_MCSERV, 0xFEu,
                        kSendAddr, sizeof(McDescParam), kRecvAddr, 12u);
            t.IsTrue(initResult.handled, "MCSERV init RPC should be handled");
            t.Equals(initResult.resultAddress, kRecvAddr, "MCSERV init should return recv buffer");
            t.IsFalse(initResult.signalNowaitCompletion, "MCSERV init should not request special nowait signaling");
            t.Equals(readGuestStruct<int32_t>(env.rdram.data(), kRecvAddr + 0u), 0,
                     "MCSERV init result should succeed");
            t.IsTrue(readGuestStruct<uint32_t>(env.rdram.data(), kRecvAddr + 4u) >= 0x205u,
                     "MCSERV init should expose a supported mcserv version");
            t.IsTrue(readGuestStruct<uint32_t>(env.rdram.data(), kRecvAddr + 8u) >= 0x206u,
                     "MCSERV init should expose a supported mcman version");

            McDescParam getInfo{};
            getInfo.port = 0;
            getInfo.slot = 0;
            getInfo.size = 1;   // formatted requested by XMCSERV libmc
            getInfo.offset = 1; // free clusters requested by XMCSERV libmc
            getInfo.origin = 1; // type requested by XMCSERV libmc
            getInfo.param = kEndParamAddr;
            writeGuestStruct(env.rdram.data(), kSendAddr, getInfo);
            std::memset(env.rdram.data() + kRecvAddr, 0xCC, 12u);
            std::memset(env.rdram.data() + kEndParamAddr, 0xCC, 192u);

            const ps2x::iop::RpcResult getInfoResult =
                callIop(env, IOP_SID_MCSERV, 0x01u,
                        kSendAddr, sizeof(McDescParam), kRecvAddr, 4u);

            PS2Runtime::setIoPaths(oldPaths);

            t.IsTrue(getInfoResult.handled, "MCSERV get info RPC should be handled");
            t.Equals(readGuestStruct<int32_t>(env.rdram.data(), kRecvAddr), 0,
                     "get info result should succeed");
            t.Equals(readGuestStruct<int32_t>(env.rdram.data(), kEndParamAddr + 0u), 2,
                     "get info should report PS2 card type");
            t.Equals(readGuestStruct<int32_t>(env.rdram.data(), kEndParamAddr + 4u), 0x2000,
                     "get info should report free clusters");
            t.Equals(readGuestStruct<int32_t>(env.rdram.data(), kEndParamAddr + 144u), 1,
                     "get info should report formatted card");
        });

#endif
        tc.Run("DBCMAN version RPC returns the 3.10 compatibility response", [](TestCase &t)
        {
            TestEnv env;
            const auto dbcmanModule = env.runtime.loadIopModule("rom0:DBCMAN");
            t.IsTrue(dbcmanModule.moduleId > 0, "DBCMAN test should load its IOP module first");

            constexpr uint32_t kDbcManSid = 0x80001300u;
            constexpr uint32_t kCheckVersionRpc = 0x80001363u;
            constexpr uint32_t kRecvAddr = 0x00035A00u;
            constexpr uint32_t kDbcManVersion = 0x0310u;

            std::memset(env.rdram.data() + kRecvAddr, 0xCC, 16u);
            const ps2x::iop::RpcResult result =
                callIop(env, kDbcManSid, kCheckVersionRpc,
                        0u, 0u, kRecvAddr, 16u);

            t.IsTrue(result.handled, "DBCMAN check-version RPC should be handled");
            t.Equals(result.resultAddress, kRecvAddr, "DBCMAN check-version RPC should return the receive buffer");
            t.IsFalse(result.signalNowaitCompletion, "DBCMAN check-version RPC should not request special nowait signaling");
            for (uint32_t index = 0u; index < 4u; ++index)
            {
                t.Equals(readGuestStruct<uint32_t>(env.rdram.data(), kRecvAddr + (index * 4u)),
                         kDbcManVersion,
                         "DBCMAN should repeat version 3.10 across the response words");
            }
        });

        tc.Run("LIBSD RPC routes through the IOP audio service", [](TestCase &t)
        {
            TestEnv env;
            const auto libsdModule = env.runtime.loadIopModule("rom0:LIBSD");
            t.IsTrue(libsdModule.moduleId > 0, "LIBSD test should load its IOP module first");

            constexpr uint32_t kSetVoiceRpc = 0x8010u;
            constexpr uint32_t kSendAddr = 0x00035B00u;
            constexpr uint32_t kRecvAddr = 0x00035C00u;

            std::array<uint32_t, 5> command{};
            command[0] = 3u;          // voice index
            command[2] = 0x1000u;    // neutral pitch
            command[3] = 0x00120000u; // plausible sample address
            writeGuestStruct(env.rdram.data(), kSendAddr, command);
            std::memset(env.rdram.data() + kRecvAddr, 0xA5, 16u);
            const ps2x::iop::RpcResult result =
                callIop(env, IOP_SID_LIBSD, kSetVoiceRpc,
                        kSendAddr, static_cast<uint32_t>(sizeof(command)),
                        kRecvAddr, 16u);

            t.IsTrue(result.handled, "LIBSD SID should be handled by the IOP audio service");
            t.Equals(result.resultAddress, kRecvAddr, "LIBSD should return the audio backend receive buffer");
            t.IsFalse(result.signalNowaitCompletion, "LIBSD should not request special nowait signaling");
            for (uint32_t index = 0u; index < 16u; ++index)
            {
                t.Equals(env.rdram[kRecvAddr + index], static_cast<uint8_t>(0xA5),
                         "LIBSD should preserve the backend-owned response buffer");
            }
        });

        tc.Run("hybrid bind before register waits then remaps", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kQdAddr = 0x00024000u;
            constexpr uint32_t kSdAddr = 0x00024100u;
            constexpr uint32_t kClientAddr = 0x00024200u;
            constexpr uint32_t kServerBufAddr = 0x00024300u;
            constexpr uint32_t kServerCbufAddr = 0x00024400u;
            constexpr uint32_t kSid = 0x20000122u;

            SifInitRpc(env.rdram.data(), &env.ctx, &env.runtime);

            setRegU32(env.ctx, 4, kClientAddr);
            setRegU32(env.ctx, 5, kSid);
            setRegU32(env.ctx, 6, 0u);
            SifBindRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "initial bind without registered server should still succeed");

            const SifRpcClientData clientBeforeRegister = readGuestStruct<SifRpcClientData>(env.rdram.data(), kClientAddr);
            t.Equals(clientBeforeRegister.server, 0u, "bind must wait until a hybrid backend owns the SID");
            t.Equals(clientBeforeRegister.buf, 0u, "unbound client starts with empty buf");
            t.Equals(clientBeforeRegister.cbuf, 0u, "unbound client starts with empty cbuf");

            setRegU32(env.ctx, 4, kQdAddr);
            setRegU32(env.ctx, 5, 0x44u);
            SifSetRpcQueue(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifSetRpcQueue should succeed");

            setRegU32(env.ctx, 29, K_STACK_ADDR);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x10u, 0u);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x14u, kServerCbufAddr);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x18u, kQdAddr);

            setRegU32(env.ctx, 4, kSdAddr);
            setRegU32(env.ctx, 5, kSid);
            setRegU32(env.ctx, 6, 0u);
            setRegU32(env.ctx, 7, kServerBufAddr);
            SifRegisterRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifRegisterRpc should succeed");

            const SifRpcClientData clientAfterRegister = readGuestStruct<SifRpcClientData>(env.rdram.data(), kClientAddr);
            t.Equals(clientAfterRegister.server, kSdAddr, "register should remap pre-bound clients to concrete server descriptor");
            t.Equals(clientAfterRegister.buf, kServerBufAddr, "register should update client buf from server descriptor");
            t.Equals(clientAfterRegister.cbuf, kServerCbufAddr, "register should update client cbuf from server descriptor");
            t.IsTrue(clientAfterRegister.server != clientBeforeRegister.server, "client server pointer should switch from unbound to real server");

            setRegU32(env.ctx, 4, kSdAddr);
            setRegU32(env.ctx, 5, kQdAddr);
            SifRemoveRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegU32Result(env.ctx, 2), kSdAddr, "SifRemoveRpc should return removed server pointer");

            const SifRpcDataQueue qdAfterRemove = readGuestStruct<SifRpcDataQueue>(env.rdram.data(), kQdAddr);
            const SifRpcServerData sdAfterRemove = readGuestStruct<SifRpcServerData>(env.rdram.data(), kSdAddr);
            t.Equals(qdAfterRemove.link, 0u, "queue link should detach removed server");
            t.Equals(sdAfterRemove.link, 0u, "removed server link should be cleared");
        });

        tc.Run("SifSetRpcQueue remove roundtrip is stable", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kQdAddr = 0x00026000u;

            SifInitRpc(env.rdram.data(), &env.ctx, &env.runtime);

            setRegU32(env.ctx, 4, kQdAddr);
            setRegU32(env.ctx, 5, 0x55u);
            SifSetRpcQueue(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifSetRpcQueue should succeed");

            const SifRpcDataQueue qd = readGuestStruct<SifRpcDataQueue>(env.rdram.data(), kQdAddr);
            t.Equals(static_cast<uint32_t>(qd.thread_id), 0x55u, "queue thread id should match argument");

            setRegU32(env.ctx, 4, kQdAddr);
            SifRemoveRpcQueue(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegU32Result(env.ctx, 2), kQdAddr, "SifRemoveRpcQueue should return removed queue pointer");

            setRegU32(env.ctx, 4, kQdAddr);
            SifRemoveRpcQueue(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegU32Result(env.ctx, 2), 0u, "removing the same queue twice should return 0");
        });

        tc.Run("SifCallRpc falls back to stack ABI when register pack is implausible", [](TestCase &t)
        {
            TestEnv env;

            constexpr uint32_t kQdAddr = 0x0002A000u;
            constexpr uint32_t kSdAddr = 0x0002A100u;
            constexpr uint32_t kClientAddr = 0x0002A200u;
            constexpr uint32_t kServerBufAddr = 0x0002A300u;
            constexpr uint32_t kSendAddr = 0x0002A400u;
            constexpr uint32_t kRecvAddr = 0x0002A500u;
            constexpr uint32_t kSid = 0x20000133u;

            SifInitRpc(env.rdram.data(), &env.ctx, &env.runtime);

            setRegU32(env.ctx, 4, kQdAddr);
            setRegU32(env.ctx, 5, 0x66u);
            SifSetRpcQueue(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifSetRpcQueue should succeed");

            setRegU32(env.ctx, 29, K_STACK_ADDR);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x10u, 0u);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x14u, 0u);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x18u, kQdAddr);

            setRegU32(env.ctx, 4, kSdAddr);
            setRegU32(env.ctx, 5, kSid);
            setRegU32(env.ctx, 6, 0u);
            setRegU32(env.ctx, 7, kServerBufAddr);
            SifRegisterRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifRegisterRpc should succeed");

            setRegU32(env.ctx, 4, kClientAddr);
            setRegU32(env.ctx, 5, kSid);
            setRegU32(env.ctx, 6, 0u);
            SifBindRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifBindRpc should succeed");

            std::array<uint8_t, 12> payload{};
            for (size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<uint8_t>(0xA0u + i);
            }
            std::memcpy(env.rdram.data() + kSendAddr, payload.data(), payload.size());
            std::memset(env.rdram.data() + kRecvAddr, 0, payload.size());

            setRegU32(env.ctx, 29, K_STACK_ADDR);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x10u, static_cast<uint32_t>(payload.size()));
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x14u, kRecvAddr);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x18u, static_cast<uint32_t>(payload.size()));
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x1Cu, 0u);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x20u, 0u);
            writeGuestU32(env.rdram.data(), K_STACK_ADDR + 0x00u, 0u);

            setRegU32(env.ctx, 4, kClientAddr);
            setRegU32(env.ctx, 5, 0x99u);
            setRegU32(env.ctx, 6, 0u);
            setRegU32(env.ctx, 7, kSendAddr);
            setRegU32(env.ctx, 8, 0x03000000u); // implausible size (> 0x02000000 threshold)
            setRegU32(env.ctx, 9, 0x00000004u); // implausible guest pointer
            setRegU32(env.ctx, 10, 0x03000001u);
            setRegU32(env.ctx, 11, 0u);

            SifCallRpc(env.rdram.data(), &env.ctx, &env.runtime);
            t.Equals(getRegS32(env.ctx, 2), KE_OK, "SifCallRpc should succeed with stack ABI fallback");

            const SifRpcServerData sdAfterCall = readGuestStruct<SifRpcServerData>(env.rdram.data(), kSdAddr);
            t.Equals(static_cast<uint32_t>(sdAfterCall.size), static_cast<uint32_t>(payload.size()),
                     "stack ABI sendSize should be selected when register ABI is implausible");
            t.Equals(sdAfterCall.recvbuf, kRecvAddr, "stack ABI recvBuf should be selected");
            t.Equals(static_cast<uint32_t>(sdAfterCall.rsize), static_cast<uint32_t>(payload.size()),
                     "stack ABI recvSize should be selected");

            t.IsTrue(std::memcmp(env.rdram.data() + kRecvAddr, payload.data(), payload.size()) == 0,
                     "recv payload should match stack-selected transfer size");
        });

    });
}
