#pragma once

#include "ps2_runtime.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2_iop_host.h"

#include <utility>

class PS2IopTransport
{
public:
    // A bounded physical handler that did not return owns the request but
    // publishes neither a server fallback nor any form of completion.
    [[nodiscard]] static bool aborted(const ps2x::iop::RpcResult &result) noexcept
    {
        return result.handled &&
               result.serverDispatchPolicy == ps2x::iop::ServerDispatchPolicy::Suppress &&
               result.callbackPolicy == ps2x::iop::CallbackPolicy::Suppress &&
               !result.signalCompletion && !result.signalNowaitCompletion;
    }

    [[nodiscard]] static bool receiveCommand(PS2Runtime *runtime, const void *packet, size_t size)
    {
        return runtime && runtime->m_iopSubsystem->receiveSifCommand(packet,size);
    }

    [[nodiscard]] static ps2x::iop::ModuleLoadResult loadIopBuffer(
        PS2Runtime *runtime,uint8_t *rdram,R5900Context *ctx,uint32_t address,const void *args,uint32_t bytes)
    {
        if (!runtime) return {true,-1,-1};
        auto scope=runtime->m_iopHost->enterCall(ctx,rdram);
        return runtime->m_iopSubsystem->loadModuleIopBuffer(address,args,bytes);
    }

    [[nodiscard]] static uint32_t allocateHigh(PS2Runtime *runtime, uint32_t size, uint32_t alignment)
    {
        return runtime ? runtime->m_iopSubsystem->allocateMemoryHigh(size,alignment) : 0u;
    }

    [[nodiscard]] static ps2x::iop::RpcAbi selectRpcAbi(
        const PS2Runtime *runtime,
        const ps2x::iop::RpcAbiRequest &request)
    {
        return runtime
                   ? runtime->selectIopRpcAbi(request)
                   : ps2x::iop::RpcAbi::RuntimeDefault;
    }

    [[nodiscard]] static ps2x::iop::RpcResult handleRpc(
        PS2Runtime *runtime,
        uint8_t *rdram,
        R5900Context *context,
        ps2x::iop::RpcRequest request)
    {
        return runtime
                   ? runtime->handleIopRpc(rdram, context, std::move(request))
                   : ps2x::iop::RpcResult{};
    }

    [[nodiscard]] static bool hasEmulatedRpcServer(const PS2Runtime *runtime, uint32_t sid)
    {
        return runtime && runtime->m_iopSubsystem->hasEmulatedRpcServer(sid);
    }

    [[nodiscard]] static ps2x::iop::RpcResult handleRpcFromIopBuffer(
        PS2Runtime *runtime, uint8_t *rdram, R5900Context *context,
        ps2x::iop::RpcRequest request, uint32_t source)
    {
        if (!runtime) return {};
        auto scope=runtime->m_iopHost->enterCall(context,rdram);
        request.callToken=scope.token();
        return runtime->m_iopSubsystem->handleRpcFromIopBuffer(request,source);
    }

    // Started here, answered later: IopSubsystem::startRpcFromIopBuffer.
    [[nodiscard]] static bool startRpcFromIopBuffer(PS2Runtime *runtime, const ps2x::iop::RpcRequest &request, uint32_t source,
                                                    const ps2x::iop::CallEndPacket &end)
    {
        return runtime && runtime->m_iopSubsystem->startRpcFromIopBuffer(request, source, end);
    }

    [[nodiscard]] static bool startIopBuffer(PS2Runtime *runtime, uint32_t address, const void *arguments, uint32_t bytes,
                                             ps2x::iop::GuestBuffer receive, const ps2x::iop::CallEndPacket &end)
    {
        return runtime && runtime->m_iopSubsystem->startModuleIopBuffer(address, arguments, bytes, receive, end);
    }

    [[nodiscard]] static bool canBindRpc(const PS2Runtime *runtime, uint32_t sid)
    {
        return !runtime || runtime->canBindIopRpc(sid);
    }

    static void notifyTransfer(
        PS2Runtime *runtime,
        uint8_t *rdram,
        const ps2x::iop::SifTransfer &transfer)
    {
        if (runtime)
        {
            runtime->notifyIopSifTransfer(rdram, transfer);
        }
    }

    static void reset(PS2Runtime *runtime)
    {
        if (runtime)
        {
            runtime->resetIop();
        }
    }
};
