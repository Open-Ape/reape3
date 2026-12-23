#include "iop_rpc.h"
#include <cstdio>

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "../../iop_record.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <vector>

namespace ps2x::iop::detail
{
    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept
        : m_host(host), m_memory(memory), m_kernel(kernel)
    {
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_loopStacks.clear();
        m_calls.clear();
        m_sregs.fill(0u);
        m_cmdHandlers.clear();
        m_pendingCommands.clear();
        m_commandPacket=0u;
        m_userTable=m_systemTable=0u;
        m_userCount=m_systemCount=32u;
        m_nextDmaId = 1u;
        m_dmaTraceLines.fill(0u);
        m_sifInitialized = false;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 7: // sceSifSetDma
        case 32: // sceSifSetDmaIntr: completion is scheduled by the IOP executor.
        {
            constexpr uint32_t kDescriptorSize = 16u;
            constexpr uint32_t kMaxDescriptors = 32u;
            const uint32_t descriptorAddress = cpu.gpr[4];
            const uint32_t descriptorCount = cpu.gpr[5];
            if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            {
                setV0(0u);
                return true;
            }

            struct PendingTransfer
            {
                uint32_t source = 0u;
                uint32_t destination = 0u;
                uint32_t size = 0u;
            };

            std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
            const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
            if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            {
                setV0(0u);
                return true;
            }

            static const bool trace = [] {
                const char *value = std::getenv("PS2X_INPUT_TRACE");
                return value && *value == '1';
            }();
            // Keep rare global/status publications visible after frequent pad samples.
            if (trace && m_dmaTraceLines[ordinal == 7u ? 0u : 1u]++ < 64u)
            {
                std::ostringstream out;
                out << "[SIF:iop-dma-descriptors] ordinal=" << ordinal << " pc=0x" << std::hex << cpu.pc
                    << " table=0x" << descriptorAddress << " count=" << std::dec << descriptorCount;
                if (ordinal == 7u)
                {
                    uint32_t parent = 0u;
                    if (m_memory.readRam(cpu.gpr[29] + 0x9Cu, &parent, sizeof(parent)))
                        out << " stackParent=0x" << std::hex << parent;
                }
                for (uint32_t i = 0u; i < descriptorCount; ++i)
                {
                    out << " [src=0x" << std::hex << descriptorWords[i * 4u]
                        << " dst=0x" << descriptorWords[i * 4u + 1u]
                        << " size=0x" << descriptorWords[i * 4u + 2u]
                        << " attr=0x" << descriptorWords[i * 4u + 3u];
                    if (ordinal == 7u && static_cast<int32_t>(descriptorWords[i * 4u + 2u]) >= 16)
                    {
                        std::array<uint32_t, 4> words{};
                        if (m_memory.readRam(descriptorWords[i * 4u], words.data(), sizeof(words)))
                        {
                            out << " firstWords=";
                            for (const uint32_t word : words) out << ' ' << word;
                        }
                    }
                    out << ']';
                }
                m_host.log(LogLevel::Debug, out.str());
            }

            std::array<PendingTransfer, kMaxDescriptors> pending{};
            uint32_t pendingCount = 0u;
            uint32_t largestTransfer = 0u;
            for (uint32_t i = 0u; i < descriptorCount; ++i)
            {
                const uint32_t source = descriptorWords[i * 4u + 0u];
                const uint32_t destination = descriptorWords[i * 4u + 1u];
                const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
                if (signedSize <= 0)
                    continue;

                const uint32_t size = static_cast<uint32_t>(signedSize);
                if (!IopMemory::isRamRange(source, size))
                {
                    setV0(0u);
                    return true;
                }
                pending[pendingCount++] = {source, destination, size};
                largestTransfer = std::max(largestTransfer, size);
            }

            // IOP-side sceSifSetDma sends IOP RAM to the EE. Validate all EE
            // destinations before committing any write so a bad chain cannot
            // partially update guest memory, but maybe we could skip this check if we trust the EE-side SIF driver to validate the chain ?!
            // TODO check later
            std::vector<uint8_t> scratch(largestTransfer);
            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                IopRecorder::probing = true; // asks only whether the range exists
                const bool exists = m_host.readGuest(transfer.destination, scratch.data(), transfer.size);
                IopRecorder::probing = false;
                if (!exists)
                {
                    setV0(0u);
                    return true;
                }
            }

            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) || !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            {
                m_nextDmaId = 1u;
            }
            setV0(dmaId);
            return true;
        }
        case 8: // sceSifDmaStat
            setV0(0xFFFFFFFFu);
            return true;
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        default:
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor *executor)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // InitCmd
        case 5:
        case 14: // InitRpc
        case 15:
        case 16:
            setV0(0);
            return true;
        case 6: // SifGetSreg: IOP-local software register bank.
            setV0(cpu.gpr[4] < m_sregs.size() ? m_sregs[cpu.gpr[4]] : 0u);
            return true;
        case 7: // SifSetSreg does not implicitly write the EE register bank.
            if (cpu.gpr[4] < m_sregs.size())
                m_sregs[cpu.gpr[4]] = cpu.gpr[5];
            setV0(0u);
            return true;
        case 8: // SetCmdBuffer
        case 9: // SetSysCmdBuffer
        {
            const uint32_t count=cpu.gpr[5];
            if (count>256u || !m_memory.ownsRamRange(cpu.gpr[4],count*8u)) { setV0(0u); return true; }
            uint32_t &table=ordinal==8u ? m_userTable : m_systemTable;
            uint32_t &capacity=ordinal==8u ? m_userCount : m_systemCount;
            const uint32_t previous=table;
            table=cpu.gpr[4]; capacity=count;
            setV0(previous);
            return true;
        }
        case 10: // AddCmdHandler: retain the installing module's gp.
        {
            const uint32_t command=cpu.gpr[4], index=command&0x7FFFFFFFu;
            const uint32_t count=(command&0x80000000u) ? m_systemCount : m_userCount;
            if (index>=count || !m_memory.ownsRamRange(cpu.gpr[5],8u)) {setV0(0xFFFFFFFFu);return true;}
            m_cmdHandlers[command] = {cpu.gpr[5], cpu.gpr[6], cpu.gpr[28], cpu.pc, ++m_registration};
            setV0(0u);
            return true;
        }
        case 11: // RemoveCmdHandler
            m_cmdHandlers.erase(cpu.gpr[4]);
            setV0(0u);
            return true;
        case 12: // sceSifSendCmd
        case 13: // isceSifSendCmd
        case 28: // sceSifSendCmdIntr
        case 29: // isceSifSendCmdIntr
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));
            const uint32_t callback=(ordinal==28u || ordinal==29u) ? m_memory.read32(stackPointer+24u) : 0u;
            const uint32_t callbackArgument=callback ? m_memory.read32(stackPointer+28u) : 0u;
            // Diagnostics: a SendCmd that returns 0 makes callers like AE3 file3.irx retry forever.
            const auto reportSendFailure = [&](const char *reason)
            {
                static uint64_t failures = 0u;
                ++failures;
                if (failures <= 20u || (failures % 100000u) == 0u)
                {
                    std::fprintf(stderr,
                        "[IOP:sendcmd-fail] reason=%s ordinal=%u cmd=0x%08x packet=0x%x size=0x%x src=0x%x dst=0x%x "
                        "extra=%d cb=0x%x ra=0x%x count=%llu\n",
                        reason, static_cast<unsigned>(ordinal), commandId, packetAddress, packetSize, extraSource,
                        extraDestination, signedExtraSize, callback, cpu.gpr[31],
                        static_cast<unsigned long long>(failures));
                }
            };

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !m_memory.ownsRamRange(packetAddress, packetSize))
            {
                reportSendFailure("packet");
                setV0(0u);
                return true;
            }
            if (callback && (!executor || !m_memory.ownsRamRange(callback,8u)))
            {
                reportSendFailure(executor ? "callback-range" : "no-executor");
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                reportSendFailure("packet-read");
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                // Real SIF DMA accepts any physical IOP RAM source and any EE address; address 0 is not special.
                // Rejecting it made AE3's file3.irx retry sceSifSendCmdIntr forever and starve the IOP.
                if (!IopMemory::isRamRange(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    reportSendFailure(!IopMemory::isRamRange(extraSource, extraSize) ? "extra-src-range" : "extra-dst-write");
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
            if (callback)
                (void)executor->executeGuestFunctionWithBudget(callback,callbackArgument,0u,0u,0u,cpu.gpr[28],100000u);
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            m_servers[server.sid] = server;
            if (server.serverData != 0u)
            {
                m_memory.write32(server.serverData + 0x20u, server.sid);
                m_memory.write32(server.serverData + 0x28u, server.function);
                m_memory.write32(server.serverData + 0x2Cu, server.buffer);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            setV0(cpu.gpr[4]);
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
        {
            // Remember the free stack below the parked server thread for its RPC handlers.
            constexpr uint32_t kLoopStackGap = 0x40u;
            const uint32_t sp = cpu.gpr[29] & ~15u;
            if (sp > kLoopStackGap + 0x400u && cpu.gpr[4] != 0u)
                m_loopStacks[cpu.gpr[4]] = LoopStack{sp - kLoopStackGap, false, m_kernel.currentThreadId()};
            m_kernel.sleepCurrent(cpu);
        }
            setV0(0);
            return true;
        case 23: // Blocking sceSifGetOtherData(rd, eeSource, iopDestination, bytes, mode)
        {
            const uint32_t size = cpu.gpr[7];
            const uint32_t destination = cpu.gpr[6];
            const uint32_t sp = cpu.gpr[29];
            if (!IopMemory::isRamRange(sp, 20) || (m_memory.read32(sp + 16) & 1u) ||
                !IopMemory::isRamRange(destination, size))
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            // Stage the complete EE read before exposing any bytes to the IOP.
            std::vector<uint8_t> data(size);
            const bool ok = m_host.readGuest(cpu.gpr[5], data.data(), size) &&
                            m_memory.writeRam(destination, data.data(), size);
            setV0(ok ? 0u : 0xFFFFFFFEu);
            return true;
        }
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        return handleRpcImpl(request, executor, nullptr);
    }

    RpcResult IopRpcBridge::handleRpcFromIopBuffer(const RpcRequest &request, uint32_t source, IopGuestExecutor &executor)
    {
        return handleRpcImpl(request, executor, &source);
    }

    RpcResult IopRpcBridge::handleRpcImpl(const RpcRequest &request, IopGuestExecutor &executor, const uint32_t *iopSource)
    {
        RpcResult result{};
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        // Threaded dispatch may run workers that alter the server registry.
        const RpcServer server = serverIt->second;
        if (iopSource && request.send.size != 0u)
        {
            if (!takeArguments(server, *iopSource, request.send.size))
                return result;
        }
        else if (!iopSource && request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        uint32_t serverPriority = 0u;
        const uint32_t borrowedStackTop = borrowLoopStack(server, serverPriority);
        m_kernel.setRpcCallPriority(serverPriority);
        const auto returned = executor.executeRpcFunction(server.function,
                                                               request.function,
                                                               server.buffer,
                                                               request.send.size,
                                                               0u,
                                                               server.gp,
                                                               borrowedStackTop);
        m_kernel.setRpcCallPriority(0u);
        if (borrowedStackTop != 0u && returned)
            returnLoopStack(server);
        if (!returned)
        {
            // The native request was accepted but did not finish. Do not fall
            // through to HLE, copy a partial reply, or fabricate completion.
            result.handled = true;
            result.callbackPolicy = CallbackPolicy::Suppress;
            result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
            return result;
        }
        sendResult(*returned != 0u ? *returned : server.buffer, request.receive);

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    bool IopRpcBridge::takeArguments(const RpcServer &server, uint32_t source, uint32_t size)
    {
        source = IopMemory::physicalAddress(source);
        const uint32_t destination = IopMemory::physicalAddress(server.buffer);
        if (server.buffer == 0u || source >= IopMemory::RamSize || destination >= IopMemory::RamSize ||
            size > IopMemory::RamSize - source || size > IopMemory::RamSize - destination)
            return false;
        // Snapshot first: proxy and registered buffers may overlap. No EE
        // allocation or write is needed for data already on the IOP side.
        std::vector<uint8_t> payload(size);
        return m_memory.readRam(source, payload.data(), payload.size()) &&
               m_memory.writeRam(destination, payload.data(), payload.size());
    }

    // The handler runs as the server thread would: with its stack and its priority. Gives the top of that stack, or 0.
    uint32_t IopRpcBridge::borrowLoopStack(const RpcServer &server, uint32_t &priority)
    {
        priority = 0u;
        auto found = server.queue != 0u ? m_loopStacks.find(server.queue) : m_loopStacks.end();
        if (found == m_loopStacks.end() || found->second.busy)
            return 0u;
        // Borrow only while the owner still sleeps in its loop on the stack the top points into.
        // A deleted/restarted owner's stack may have been freed and reused by the heap.
        const IopThread *owner = m_kernel.findThread(found->second.owner);
        const auto block = m_memory.allocationContaining(found->second.top - 1u);
        if (!owner || owner->state != IopThreadState::Sleep || owner->stackBase == 0u ||
            !block || block->address != owner->stackBase)
        {
            m_loopStacks.erase(found);
            return 0u;
        }
        found->second.busy = true;
        // PS2X_IOP_RPC_PRIORITY=0 (diagnostic): the old fixed call priority instead of the server thread's.
        static const bool serverPriorityEnabled = []() { const char *e = std::getenv("PS2X_IOP_RPC_PRIORITY"); return !(e && e[0] == '0'); }();
        if (serverPriorityEnabled)
            priority = owner->priority;
        return found->second.top;
    }

    void IopRpcBridge::returnLoopStack(const RpcServer &server)
    {
        // Found again by its key: the handler may have registered servers, which moves the entries.
        if (const auto found = m_loopStacks.find(server.queue); found != m_loopStacks.end())
            found->second.busy = false;
    }

    void IopRpcBridge::sendResult(uint32_t source, GuestBuffer receive)
    {
        const uint32_t physical = IopMemory::physicalAddress(source);
        if (receive.address == 0u || receive.size == 0u || source == 0u || physical >= IopMemory::RamSize)
            return;
        const uint32_t copySize = std::min<uint32_t>(receive.size, IopMemory::RamSize - physical);
        (void)m_host.writeGuest(receive.address, m_memory.ram().data() + physical, copySize);
        if (copySize < receive.size)
            (void)m_host.zeroGuest(receive.address + copySize, receive.size - copySize);
    }

    void IopRpcBridge::sendEnd(const CallEndPacket &end)
    {
        (void)m_host.sendSifCommand(end[2], end.data(), sizeof(end));
    }

    bool IopRpcBridge::startRpc(const RpcRequest &request, uint32_t source, const CallEndPacket &end, IopGuestExecutor &executor)
    {
        const auto found = m_servers.find(request.sid);
        if (found == m_servers.end() || found->second.function == 0u ||
            (request.send.size != 0u && !takeArguments(found->second, source, request.send.size)))
            return false;
        m_calls.push_back({++m_nextCall, found->second, request, end, false});
        startNextCalls(executor);
        return true;
    }

    void IopRpcBridge::startNextCalls(IopGuestExecutor &executor)
    {
        for (size_t i = 0u; i < m_calls.size(); ++i)
        {
            StartedCall &call = m_calls[i];
            const auto sameThread = [&call](const StartedCall &other)
            {
                return call.server.queue != 0u ? other.server.queue == call.server.queue : other.server.sid == call.server.sid;
            };
            if (call.running || std::any_of(m_calls.begin(), m_calls.begin() + static_cast<std::ptrdiff_t>(i), sameThread))
                continue;
            call.running = true;
            uint32_t priority = 0u;
            const uint32_t stack = borrowLoopStack(call.server, priority);
            m_kernel.setRpcCallPriority(priority);
            const bool started = executor.startRpcFunction(call.server.function, call.request.function, call.server.buffer,
                                                           call.request.send.size, 0u, call.server.gp, stack,
                                                           [this, id = call.id, &executor](std::optional<uint32_t> returned)
                                                           { callEnded(id, returned, executor); });
            m_kernel.setRpcCallPriority(0u);
            if (started)
                continue;
            // No memory for a stack, and that is logged. The console would have no answer either.
            if (stack != 0u)
                returnLoopStack(call.server);
            m_calls.erase(m_calls.begin() + static_cast<std::ptrdiff_t>(i));
            i = static_cast<size_t>(-1); // the next one of this queue may have been passed already
        }
    }

    void IopRpcBridge::callEnded(uint64_t id, std::optional<uint32_t> returned, IopGuestExecutor &executor)
    {
        const auto found = std::find_if(m_calls.begin(), m_calls.end(), [id](const StartedCall &call) { return call.id == id; });
        if (found == m_calls.end())
            return; // the IOP was reset meanwhile
        const StartedCall call = std::move(*found);
        m_calls.erase(found);
        // A handler that did not return keeps its stack, and the EE gets neither a result nor an end.
        if (returned)
        {
            returnLoopStack(call.server);
            sendResult(*returned != 0u ? *returned : call.server.buffer, call.request.receive);
            sendEnd(call.end);
        }
        startNextCalls(executor);
    }

    bool IopRpcBridge::receiveCommand(const void *packet, size_t size)
    {
        if (!packet || size < 16u || size > 112u) return false;
        std::array<uint32_t, 28> words{};
        std::memcpy(words.data(), packet, size);
        if ((words[0] & 0xFFu) != size) return false;
        if (words[2] == 0x80000001u && size == 24u && words[4] < m_sregs.size())
        {
            m_sregs[words[4]] = words[5];
            return true;
        }
        const auto handler = m_cmdHandlers.find(words[2]);
        if (handler == m_cmdHandlers.end() || m_pendingCommands.size() >= 64u)
            return false;
        const auto *bytes = static_cast<const uint8_t *>(packet);
        m_pendingCommands.push_back({words[2], handler->second.registration, {bytes, bytes + size}});
        return true;
    }

    void IopRpcBridge::dispatchPendingCommands(IopGuestExecutor &executor)
    {
        // A command number can be rebound even to the same entry and GP.
        // Discard retired packets without delaying the next live command.
        while (!m_pendingCommands.empty())
        {
            auto &pending = m_pendingCommands.front();
            const auto found = m_cmdHandlers.find(pending.command);
            if (found == m_cmdHandlers.end() || found->second.registration != pending.registration)
            {
                m_pendingCommands.pop_front();
                continue;
            }
            if (m_commandPacket == 0u)
                m_commandPacket = m_memory.allocate(112u, 16u);
            if (m_commandPacket == 0u)
                return;
            const auto handler = found->second;
            const bool copied = m_memory.writeRam(m_commandPacket, pending.packet.data(), pending.packet.size());
            m_pendingCommands.pop_front();
            if (copied)
                (void)executor.executeGuestFunctionWithBudget(handler.function, m_commandPacket, handler.argument,
                                                              0u, 0u, handler.gp, 100000u);
            return;
        }
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer)
    {
        // The EE SIF transport owns the actual directional memory movement.
        // Services still receive both phases through IopSubsystem, but mirroring
        // IOP bytes through an equal-numbered EE address would alias two distinct
        // PS2 address spaces and can overwrite live game data.
        (void)transfer;
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        const auto owned = [base, size](uint32_t address) {
            const uint32_t physical = IopMemory::physicalAddress(address);
            return physical >= base && physical - base < size;
        };
        std::erase_if(m_cmdHandlers, [&](const auto &entry) {
            return owned(entry.second.function) || owned(entry.second.installer);
        });
        std::erase_if(m_pendingCommands, [&](const PendingCommand &pending) {
            const auto handler = m_cmdHandlers.find(pending.command);
            return handler == m_cmdHandlers.end() || handler->second.registration != pending.registration;
        });
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            if (owned(server->second.function))
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    bool IopRpcBridge::callRunning(uint32_t sid) const noexcept
    {
        return std::any_of(m_calls.begin(), m_calls.end(), [sid](const StartedCall &call) { return call.server.sid == sid; });
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.function != 0u;
    }
}
