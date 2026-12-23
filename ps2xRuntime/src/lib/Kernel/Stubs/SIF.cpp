#include "runtime/ps2_health.h"
#include "Common.h"
#include "SIF.h"
#include "../Syscalls/RPC.h"
#include "../../ps2_iop_transport.h"
#include "runtime/ps2_address.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <vector>

namespace ps2_stubs
{
    void sceSifCmdIntrHdlr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSifCmdIntrHdlr", rdram, ctx, runtime);
    }

    void sceSifLoadModule(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifLoadModule(rdram, ctx, runtime);
    }

    void sceSifSendCmd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t srcAddr = getRegU32(ctx, 7); // $a3
        const uint32_t dstAddr = readStackU32(rdram, ctx, 16);
        const uint32_t size = readStackU32(rdram, ctx, 20);
        if (size != 0u && srcAddr != 0u && dstAddr != 0u)
        {
            std::vector<uint8_t> payload(size);
            bool valid = runtime != nullptr;
            for (uint32_t i = 0; i < size; ++i)
            {
                const uint8_t *src = getConstMemPtr(rdram, srcAddr + i);
                if (!src)
                {
                    valid = false;
                    break;
                }
                payload[i] = *src;
            }
            if (!valid || !runtime->writeIopMemory(dstAddr, payload.data(), payload.size()))
            {
                setReturnS32(ctx, 0);
                return;
            }
        }

        setReturnS32(ctx, 1);
    }

    namespace
    {
        struct Ps2SifDmaTransfer
        {
            uint32_t src = 0;
            uint32_t dest = 0;
            int32_t size = 0;
            int32_t attr = 0;
        };
        static_assert(sizeof(Ps2SifDmaTransfer) == 16u, "Unexpected SIF DMA descriptor size");

        std::mutex g_sifDmaTransferMutex;
        uint32_t g_nextSifDmaTransferId = 1u;
        std::mutex g_sifCmdStateMutex;
        std::unordered_map<uint32_t, uint32_t> g_sifRegs;
        std::unordered_map<uint32_t, uint32_t> g_sifSregs;
        struct SifCmdHandler
        {
            uint32_t function = 0u;
            uint32_t argument = 0u;
        };

        std::unordered_map<uint32_t, SifCmdHandler> g_sifCmdHandlers;
        uint32_t g_sifCmdBuffer = 0u;
        uint32_t g_sifSysCmdBuffer = 0u;
        bool g_sifCmdInitialized = false;
        uint32_t g_sifGetRegLogCount = 0u;
        uint32_t g_sifSetRegLogCount = 0u;
        std::deque<std::vector<uint8_t>> g_sifInboundPackets;
        bool g_sifPacketStaged = false;
        std::atomic<bool> g_sifCommandWaits{false}; // a packet has come since the last pumpRawSifCommands()
        uint32_t g_sifRawReceiveBuffer = 0u;
        bool g_sifRawRpcInitAnswered = false;
        PS2Runtime *g_sifRawOwner = nullptr;
        uint32_t g_sifWireLogCount = 0u;
        struct RawRpcServer { uint32_t sid=0u, handle=0u, buffer=0u, size=0u; };
        std::unordered_map<uint32_t, RawRpcServer> g_sifRawRpcServers;
        // FILEIO answers through two EE buffers that the client registers, used in turn.
        std::array<uint32_t, 2> g_sifFileIoBuffers{};
        uint32_t g_sifFileIoBufferIndex = 0u;

        constexpr uint32_t kFileIoSid = 0x80000001u;
        constexpr uint32_t kFileIoCapacity = 2048u;
        constexpr uint32_t kSifRegBootStatus = 0x4u;
        constexpr uint32_t kSifRegMainAddr = 0x80000000u;
        constexpr uint32_t kSifRegSubAddr = 0x80000001u;
        constexpr uint32_t kSifRegMsCom = 0x80000002u;
        constexpr uint32_t kSifBootReadyMask = 0x00020000u;

        void resetRawTransportLocked()
        {
            g_sifInboundPackets.clear();
            g_sifPacketStaged = false;
            g_sifCommandWaits.store(false, std::memory_order_release);
            g_sifRawReceiveBuffer = 0u;
            g_sifRawRpcInitAnswered = false;
            g_sifRawOwner = nullptr;
            g_sifWireLogCount = 0u;
            g_sifRawRpcServers.clear();
            g_sifFileIoBuffers = {};
            g_sifFileIoBufferIndex = 0u;
        }

        void seedDefaultSifRegsLocked()
        {
            g_sifRegs.clear();
            g_sifSregs.clear();
            g_sifCmdHandlers.clear();
            g_sifCmdBuffer = 0u;
            g_sifSysCmdBuffer = 0u;
            g_sifCmdInitialized = false;
            g_sifGetRegLogCount = 0u;
            g_sifSetRegLogCount = 0u;
            resetRawTransportLocked();

            g_sifRegs[kSifRegBootStatus] = kSifBootReadyMask;
            g_sifRegs[kSifRegMainAddr] = 0u;
            g_sifRegs[kSifRegSubAddr] = 0u;
            g_sifRegs[kSifRegMsCom] = 0u;
        }

        bool shouldTraceSifReg(uint32_t reg)
        {
            switch (reg)
            {
            case 0x2u:
            case 0x4u:
            case 0x80000000u:
            case 0x80000001u:
            case 0x80000002u:
                return true;
            default:
                return false;
            }
        }

        struct SifStateInitializer
        {
            SifStateInitializer()
            {
                std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
                seedDefaultSifRegsLocked();
            }
        } g_sifStateInitializer;

        uint32_t allocateSifDmaTransferId()
        {
            std::lock_guard<std::mutex> lock(g_sifDmaTransferMutex);
            uint32_t id = g_nextSifDmaTransferId++;
            if (id == 0u)
            {
                id = g_nextSifDmaTransferId++;
            }
            return id;
        }

        bool isCopyableGuestAddress(uint32_t addr)
        {
            if (Ps2AddressInRange(addr, PS2_SCRATCHPAD_BASE, PS2_SCRATCHPAD_SIZE))
            {
                return true;
            }

            if (addr < PS2_EE_UNCACHED_RAM_MIRROR_BASE)
            {
                return true;
            }

            if (Ps2IsUncachedRamMirrorAddress(addr))
            {
                return true;
            }

            if (Ps2IsKseg01Address(addr))
            {
                return true;
            }

            return false;
        }

        // Whole range in one piece of main memory, in the low 32 MiB of KUSEG or in the uncached mirror (0x20000000 to
        // 0x3FFFFFFF): isCopyableGuestAddress() is true for every byte and getMemPtr() is rdram + (address & PS2_RAM_MASK).
        // The byte loops below then equal one memcpy (buffers apart).
        bool isPlainRamRange(uint32_t address, uint32_t sizeBytes)
        {
            static_assert(PS2_RAM_SIZE <= PS2_EE_UNCACHED_RAM_MIRROR_BASE && PS2_RAM_SIZE <= PS2_SCRATCHPAD_BASE);
            return (address < PS2_RAM_SIZE || Ps2IsUncachedRamMirrorAddress(address)) &&
                   sizeBytes <= PS2_RAM_SIZE - (address & PS2_RAM_MASK);
        }

        bool hostBuffersApart(const uint8_t *a, const uint8_t *b, uint32_t sizeBytes)
        {
            const auto x = reinterpret_cast<uintptr_t>(a), y = reinterpret_cast<uintptr_t>(b);
            return x + sizeBytes <= y || y + sizeBytes <= x;
        }

        bool canAccessEeRange(const uint8_t *rdram, uint32_t address, uint32_t sizeBytes)
        {
            if (!rdram)
            {
                return false;
            }
            if (sizeBytes == 0u)
            {
                return true;
            }
            if (sizeBytes - 1u > std::numeric_limits<uint32_t>::max() - address)
            {
                return false;
            }
            if (isPlainRamRange(address, sizeBytes))
            {
                return true; // every byte is copyable and maps to rdram + (address & PS2_RAM_MASK)
            }
            for (uint32_t i = 0u; i < sizeBytes; ++i)
            {
                const uint32_t byteAddress = address + i;
                if (!isCopyableGuestAddress(byteAddress) || getConstMemPtr(rdram, byteAddress) == nullptr)
                {
                    return false;
                }
            }
            return true;
        }

        bool readEeRange(const uint8_t *rdram, uint32_t address, void *destination, uint32_t sizeBytes)
        {
            if ((!destination && sizeBytes != 0u) || !canAccessEeRange(rdram, address, sizeBytes))
                return false;
            auto *bytes = static_cast<uint8_t *>(destination);
            if (sizeBytes != 0u && isPlainRamRange(address, sizeBytes) &&
                hostBuffersApart(bytes, rdram + (address & PS2_RAM_MASK), sizeBytes))
            {
                std::memcpy(bytes, rdram + (address & PS2_RAM_MASK), sizeBytes);
                return true;
            }
            for (uint32_t i = 0u; i < sizeBytes; ++i)
            {
                const uint8_t *source = getConstMemPtr(rdram, address + i);
                if (!source)
                    return false;
                bytes[i] = *source;
            }
            return true;
        }

        bool writeEeRange(uint8_t *rdram, uint32_t address, const void *source, uint32_t sizeBytes)
        {
            if ((!source && sizeBytes != 0u) || !canAccessEeRange(rdram, address, sizeBytes))
                return false;
            ps2TraceGuestRangeWrite(rdram, address, sizeBytes, "SIF IOP-to-EE DMA", nullptr);
            const auto *bytes = static_cast<const uint8_t *>(source);
            if (sizeBytes != 0u && isPlainRamRange(address, sizeBytes) &&
                hostBuffersApart(bytes, rdram + (address & PS2_RAM_MASK), sizeBytes))
            {
                std::memcpy(rdram + (address & PS2_RAM_MASK), bytes, sizeBytes);
                return true;
            }
            for (uint32_t i = 0u; i < sizeBytes; ++i)
            {
                uint8_t *destination = getMemPtr(rdram, address + i);
                if (!destination)
                    return false;
                *destination = bytes[i];
            }
            return true;
        }

        // The retail SIF ABI publishes cmd_data in SYSREG 0x80000001. Only the
        // receive-buffer pointer is interpreted here; the guest ISR still owns
        // the handler-table layout, gp switching and all sreg/result writes.
        uint32_t retailReceiveBufferLocked(uint8_t *rdram)
        {
            const auto found = g_sifRegs.find(kSifRegSubAddr);
            if (found == g_sifRegs.end() || found->second == 0u)
                return 0u;
            std::array<uint32_t, 8> data{};
            if (!readEeRange(rdram, found->second, data.data(), sizeof(data)) ||
                data[0] == 0u || data[3] == 0u || data[4] == 0u || data[4] > 256u ||
                data[7] == 0u || !canAccessEeRange(rdram, data[0], 112u))
                return 0u;
            return data[0];
        }

        // Opt-in diagnostic (PS2X_SIF_DMA_TRACE=1): IOP heap requests made by the EE and their results.
        void traceIopHeap(const char *what, uint32_t argument, uint32_t result)
        {
            static const bool trace = std::getenv("PS2X_SIF_DMA_TRACE") != nullptr;
            if (trace)
                std::fprintf(stderr, "[sif-heap] %s arg=0x%x -> 0x%x\n", what, argument, result);
        }

        RawRpcServer bindRawRpcServer(PS2Runtime *runtime, uint32_t sid)
        {
            // ROM iopheap/loadfile/fileio have direct runtime APIs already. Other SIDs
            // bind only after the real backend has registered a service.
            if (sid != kFileIoSid && sid != 0x80000003u && sid != 0x80000006u && !PS2IopTransport::canBindRpc(runtime,sid))
                return {};
            {
                std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
                for (const auto &[handle, server] : g_sifRawRpcServers)
                    if (server.sid == sid) return server;
                if (g_sifRawRpcServers.size() >= 16u) return {};
            }
            // ROM requests are small fixed-layout messages. Reserving 64 KiB
            // each starves real modules of the contiguous IOP asset-ring block.
            const uint32_t capacity = sid==0x80000003u ? 64u : sid==0x80000006u ? 512u : sid==kFileIoSid ? kFileIoCapacity : kRawRpcCapacity;
            const uint32_t allocation = runtime->allocateIopMemory(capacity + 64u, 64u);
            if (allocation == 0u) return {};
            RawRpcServer server{sid, allocation, allocation+64u, capacity};
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            g_sifRawRpcServers.emplace(allocation, server);
            return server;
        }

        ps2x::iop::CallEndPacket callEndPacket(const uint32_t *request, uint32_t kind, const RawRpcServer &server)
        {
            ps2x::iop::CallEndPacket reply{};
            reply[0]=sizeof(reply); reply[2]=0x80000008u;
            reply[5]=request[5]; reply[6]=request[6]; reply[7]=request[7];
            reply[8]=kind; reply[9]=server.handle; reply[10]=server.buffer;
            return reply;
        }

        void replyRawRpc(uint8_t *rdram, PS2Runtime *runtime, const uint32_t *request,
                         uint32_t kind, const RawRpcServer &server)
        {
            const auto reply = callEndPacket(request, kind, server);
            (void)dispatchSifCommand(rdram,runtime,reply[2],reply.data(),sizeof(reply));
        }

        // FILEIO: the RPC reply only says that the request was accepted. The result follows as command
        // 0x80000011, whose handler copies it to the caller and signals the caller's semaphore.
        // Layout: semaphore, function, result address, result size, result. A read adds the sizes and
        // destinations of the unaligned head and tail, then their bytes. The aligned middle is sent directly.
        void executeFileIo(uint8_t *rdram, PS2Runtime *runtime, const uint32_t *words, const RawRpcServer &server,
                           const std::vector<uint8_t> &arguments)
        {
            const uint32_t function = words[8], receive = words[10], receiveSize = words[11];
            const auto argument = [&](size_t index) {
                uint32_t value = 0u;
                if (index * 4u + 4u <= arguments.size()) std::memcpy(&value, arguments.data() + index * 4u, 4u);
                return value;
            };
            std::array<uint32_t, 2> accepted{};
            std::array<uint32_t, 41> response{};
            uint32_t responseSize = 0u;
            if (function == 0xFFu && (arguments.size() == 8u || arguments.size() == 4u))
            {
                std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
                g_sifFileIoBuffers = {argument(0), argument(arguments.size() == 8u ? 1u : 0u)};
                g_sifFileIoBufferIndex = 0u;
                accepted = {0x30303033u, 2u}; // Version "3000" and the number of buffers.
            }
            else if (function <= 4u && function != 3u)
            {
                int32_t result = -9; // EBADF
                const int32_t descriptor = static_cast<int32_t>(argument(3));
                if (function == 0u && arguments.size() > 20u)
                {
                    const char *path = reinterpret_cast<const char *>(arguments.data() + 20u);
                    const void *terminator = std::memchr(path, 0, std::min<size_t>(arguments.size() - 20u, 1024u));
                    const auto device = terminator ? ps2x::iop::parsePs2Path(path).device : ps2x::iop::Ps2PathDevice::Invalid;
                    const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
                    if (device != ps2x::iop::Ps2PathDevice::Rom0 && device != ps2x::iop::Ps2PathDevice::Cdrom)
                        result = -19; // ENODEV
                    else if ((argument(3) & 3u) != 1u)
                        result = -13; // EACCES: both devices are read only.
                    else
                    {
                        result = runtime->vfs().open(path, argument(3), {paths.hostRoot, paths.cdRoot, paths.mcRoot},
                                                     runtime->romDevice());
                        if (result < 0)
                            result = -2; // ENOENT
                    }
                    std::cerr << "[SIF:fileio] open " << (terminator ? path : "?") << " -> " << result << '\n';
                }
                else if (function == 1u)
                    result = runtime->vfs().close(descriptor) < 0 ? -9 : 0;
                else if (function == 4u)
                {
                    const int64_t position = runtime->vfs().seek(descriptor, static_cast<int32_t>(argument(4)),
                                                                 static_cast<int>(argument(5)));
                    result = position < 0 ? -9 : static_cast<int32_t>(position);
                }
                else if (function == 2u)
                {
                    const uint32_t destination = argument(4), size = argument(5);
                    if (size > PS2_RAM_SIZE || !canAccessEeRange(rdram, destination, size))
                        result = -14; // EFAULT
                    else
                    {
                        std::vector<uint8_t> data(size);
                        const int64_t count = size ? runtime->vfs().read(descriptor, data.data(), size) : 0;
                        if (count >= 0)
                        {
                            const uint32_t bytes = static_cast<uint32_t>(count);
                            const uint32_t head = size < 64u ? bytes : std::min(bytes, (0u - destination) & 63u);
                            const uint32_t tail = size < 64u ? 0u : (bytes - head) & 63u;
                            response[5] = head;
                            response[6] = tail;
                            response[7] = destination;
                            response[8] = destination + bytes - tail;
                            if (head) std::memcpy(&response[9], data.data(), head);
                            if (tail) std::memcpy(&response[25], data.data() + bytes - tail, tail);
                            (void)writeEeRange(rdram, destination + head, data.data() + head, bytes - head - tail);
                            result = static_cast<int32_t>(bytes);
                        }
                    }
                }
                if (result < 0)
                    ps2x::health::hit("fileio.error", function);
                response[0] = argument(0);
                response[1] = function;
                response[2] = argument(1);
                response[3] = argument(2);
                response[4] = static_cast<uint32_t>(result);
                responseSize = function == 2u ? 164u : 32u;
                accepted[0] = 1u;
            }
            else
            {
                ps2x::health::hit("fileio.unimplemented", function);
                std::cerr << "[SIF:fileio] function 0x" << std::hex << function << std::dec << " is not implemented\n";
            }

            uint32_t buffer = 0u, index = 0u;
            if (responseSize != 0u)
            {
                std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
                index = g_sifFileIoBufferIndex;
                buffer = g_sifFileIoBuffers[index];
                g_sifFileIoBufferIndex ^= 1u;
            }
            if (responseSize != 0u && (buffer == 0u || !writeEeRange(rdram, buffer, response.data(), responseSize)))
            {
                ps2x::health::hit("fileio.reply_failed", function);
                accepted[0] = responseSize = 0u;
            }
            (void)writeEeRange(rdram, receive, accepted.data(), std::min<uint32_t>(receiveSize, sizeof(accepted)));
            replyRawRpc(rdram, runtime, words, 0x8000000Au, server);
            if (responseSize != 0u)
            {
                const std::array<uint32_t, 4> command{16u, 0u, 0x80000011u, index};
                (void)dispatchSifCommand(rdram, runtime, command[2], command.data(), sizeof(command));
            }
        }

        void executeRawRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const uint32_t *words)
        {
            RawRpcServer server{};
            {
                std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
                const auto found=g_sifRawRpcServers.find(words[13]);
                if (found!=g_sifRawRpcServers.end()) server=found->second;
            }
            const uint32_t function=words[8], sendSize=words[9], receive=words[10], receiveSize=words[11];
            if (server.handle==0u || sendSize>server.size || receiveSize>0x100000u ||
                !canAccessEeRange(rdram,receive,receiveSize))
            {
                ps2x::health::hit("rpc.invalid", server.sid);
                return;
            }
            std::vector<uint8_t> arguments(sendSize);
            if (sendSize && !runtime->readIopMemory(server.buffer,arguments.data(),arguments.size())) return;
            if (server.sid == kFileIoSid)
            {
                executeFileIo(rdram, runtime, words, server, arguments);
                return;
            }
            auto argumentWord=[&](size_t offset) {
                uint32_t value=0u;
                if (offset+4u<=arguments.size()) std::memcpy(&value,arguments.data()+offset,4u);
                return value;
            };
            std::array<int32_t,2> result{-1,-1};
            bool handled=false;
            if (server.sid==0x80000003u && sendSize>=4u)
            {
                if (function==1u) { result[0]=static_cast<int32_t>(runtime->allocateIopMemory(argumentWord(0),64u)); handled=true; traceIopHeap("rpc-alloc", argumentWord(0), static_cast<uint32_t>(result[0])); }
                else if (function==2u) { result[0]=runtime->freeIopMemory(argumentWord(0)) ? 0 : -1; handled=true; traceIopHeap("rpc-free", argumentWord(0), static_cast<uint32_t>(result[0])); }
                else if (function==4u && sendSize>=12u)
                {
                    // The original retail sender at 0x43DE88 carries
                    // {size,mode,address}, unlike an ordinary sysmem import.
                    const uint32_t size=argumentWord(0), mode=argumentWord(4);
                    uint32_t allocation=0u;
                    if (argumentWord(8)==0u && mode==0u) allocation=runtime->allocateIopMemory(size,64u);
                    else if (argumentWord(8)==0u && mode==1u) allocation=PS2IopTransport::allocateHigh(runtime,size,64u);
                    result[0]=static_cast<int32_t>(allocation);
                    handled=true;
                    traceIopHeap(mode==1u ? "rpc-alloc-high" : "rpc-alloc-sys", size, allocation);
                }
            }
            else if (server.sid==0x80000006u && function==0xFFu && sendSize==0u)
            {
                // Version of the implemented retail LOADFILE wire contract,
                // not a claim that a physical LOADFILE module was booted.
                result[0]=0x30303033; // ASCII "3000", matching the retail ABI.
                handled=true;
            }
            else if (server.sid==0x80000006u && function==6u && sendSize>=260u)
            {
                const uint32_t argumentSize=argumentWord(4u);
                // The module's start function runs on the IOP while the EE goes on; the caller sleeps until the reply comes.
                if (argumentSize<=252u && argumentSize<=sendSize-260u &&
                    PS2IopTransport::startIopBuffer(runtime,argumentWord(0u),argumentSize ? arguments.data()+260u : nullptr,argumentSize,
                                                    {receive,receiveSize},callEndPacket(words,0x8000000Au,server)))
                {
                    if (g_sifWireLogCount++<64u)
                        std::cerr << "[SIF:wire:call] sid=0x" << std::hex << server.sid << " fn=0x" << function
                                  << " module at 0x" << argumentWord(0u) << std::dec << " starts\n";
                    return;
                }
            }
            else if (server.sid==0x80000006u && function==0u && sendSize>=260u)
            {
                const char *path=reinterpret_cast<const char*>(arguments.data()+8u);
                const void *terminator=std::memchr(path,0,252u);
                const uint32_t argumentSize=argumentWord(0);
                if (terminator && argumentSize<=252u && argumentSize<=sendSize-260u)
                {
                    const auto loaded=runtime->loadIopModule(path,argumentSize ? arguments.data()+260u : nullptr,argumentSize);
                    result[0]=loaded.handled ? loaded.moduleId : -1;
                    result[1]=loaded.startResult;
                    handled=true;
                }
            }
            else if (PS2IopTransport::hasEmulatedRpcServer(runtime,server.sid))
            {
                ps2x::iop::RpcRequest request{};
                request.sid=server.sid; request.function=function; request.clientAddress=words[7];
                request.send={0u,sendSize}; request.receive={receive,receiveSize};
                // As on the console, the server works while the EE goes on. The reply comes when it is through.
                if (PS2IopTransport::startRpcFromIopBuffer(runtime, request, server.buffer, callEndPacket(words, 0x8000000Au, server)))
                    return;
            }
            else if (server.sid!=0x80000003u && server.sid!=0x80000006u)
            {
                // The DMA completed before CALL. The sender may already have reused
                // its source. Stage only in the reserved window, never in the heap.
                if (sendSize != 0u)
                {
                    if (sendSize > kRawRpcCapacity ||
                        (runtime->guestHeapBase() < kRawRpcScratch + sendSize && runtime->guestHeapLimit() > kRawRpcScratch) ||
                        !writeEeRange(rdram, kRawRpcScratch, arguments.data(), sendSize))
                        return;
                }
                ps2x::iop::RpcRequest request{};
                request.sid = server.sid;
                request.function = function;
                request.clientAddress = words[7];
                request.send = {sendSize ? kRawRpcScratch : 0u, sendSize};
                request.receive = {receive, receiveSize};
                const auto response = PS2IopTransport::handleRpc(runtime, rdram, ctx, request);
                if (PS2IopTransport::aborted(response))
                {
                    ps2x::health::hit("rpc.aborted", server.sid);
                    return;
                }
                handled = response.handled;
                if (handled)
                {
                    replyRawRpc(rdram, runtime, words, 0x8000000Au, server);
                    return;
                }
            }
            if (!handled)
                ps2x::health::hit("rpc.unhandled", server.sid);
            if (receiveSize!=0u)
                (void)writeEeRange(rdram,receive,result.data(),std::min<uint32_t>(receiveSize,sizeof(result)));
            if (g_sifWireLogCount++<64u)
                std::cerr << "[SIF:wire:call] sid=0x" << std::hex << server.sid << " fn=0x" << function
                          << " send=0x" << sendSize << " recv=0x" << receiveSize
                          << " result=0x" << static_cast<uint32_t>(result[0]) << std::dec
                          << (handled ? " handled\n" : " unsupported/error\n");
            replyRawRpc(rdram,runtime,words,0x8000000Au,server);
        }

        void observeRawSifControl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                  const std::vector<uint8_t> &packet, uint32_t attr)
        {
            // ERT/INT_O identifies command DMA, not an arbitrary data transfer.
            if (!runtime || (attr & 0x40u) == 0u || packet.size() < 16u || packet.size() > 112u)
                return;
            std::array<uint32_t, 28> words{};
            std::memcpy(words.data(), packet.data(), std::min(packet.size(), sizeof(words)));
            if ((words[0] & 0xFFu) != packet.size())
                return;
            if (words[2]==0x80000001u && packet.size()==24u)
            {
                const bool accepted=PS2IopTransport::receiveCommand(runtime,packet.data(),packet.size());
                if (!accepted)
                    ps2x::health::hit("sif.rejected", words[2]);
                if (g_sifWireLogCount++<64u)
                    std::cerr << "[SIF:wire:iop-sreg] index=" << words[4] << " value=0x" << std::hex
                              << words[5] << std::dec << " accepted=" << accepted << '\n';
                return;
            }
            if (words[2]==0x80000009u && packet.size()==64u)
            {
                if (!canAccessEeRange(rdram,words[7],40u)) return;
                const auto server=bindRawRpcServer(runtime,words[8]);
                if (!server.handle)
                    ps2x::health::hit("rpc.bind_miss", words[8]);
                if (g_sifWireLogCount++<64u)
                    std::cerr << "[SIF:wire:bind] sid=0x" << std::hex << words[8] << " handle=0x" << server.handle << std::dec << '\n';
                replyRawRpc(rdram,runtime,words.data(),words[2],server);
                return;
            }
            if (words[2]==0x8000000Au && packet.size()==64u)
            {
                if (canAccessEeRange(rdram,words[7],40u)) executeRawRpc(rdram,ctx,runtime,words.data());
                return;
            }
            if (words[2]==0x8000000Cu && packet.size()==64u)
            {
                const uint32_t source=words[8], destination=words[9], bytes=words[10];
                if (bytes>0x100000u || !canAccessEeRange(rdram,words[7],16u) ||
                    !canAccessEeRange(rdram,destination,bytes) || !runtime->isIopMemoryRange(source,bytes)) return;
                std::vector<uint8_t> data(bytes);
                if (!runtime->readIopMemory(source,data.data(),data.size()) ||
                    !writeEeRange(rdram,destination,data.data(),bytes)) return;
                if (g_sifWireLogCount++<64u)
                    std::cerr << "[SIF:wire:rdata] IOP=0x" << std::hex << source << " EE=0x" << destination
                              << " bytes=0x" << bytes << std::dec << '\n';
                replyRawRpc(rdram,runtime,words.data(),words[2],{});
                return;
            }
            if (words[2]!=0x80000002u)
            {
                const bool accepted=PS2IopTransport::receiveCommand(runtime,packet.data(),packet.size());
                if (!accepted)
                    ps2x::health::hit("sif.rejected", words[2]);
                if (g_sifWireLogCount++<64u)
                    std::cerr << "[SIF:wire:iop-command] cid=0x" << std::hex << words[2] << std::dec
                              << " bytes=" << packet.size() << " accepted=" << accepted << '\n';
                return;
            }
            if (words[1]!=0u || (words[0]>>8u)!=0u) return;
            bool answer = false;
            {
                std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
                const uint32_t receive = retailReceiveBufferLocked(rdram);
                if (g_sifWireLogCount++ < 16u)
                    std::cerr << "[SIF:wire:init] bytes=" << packet.size() << " opt=" << words[3]
                              << " published=0x" << std::hex << g_sifRegs[kSifRegSubAddr]
                              << " receive=0x" << receive << " packetReceive=0x" << words[4] << std::dec << '\n';
                if (packet.size() == 20u && words[3] == 0u && receive != 0u &&
                    canAccessEeRange(rdram, words[4], 112u) &&
                    (words[4] & 0x1FFFFFFFu) == (receive & 0x1FFFFFFFu))
                {
                    g_sifRawReceiveBuffer = receive;
                    g_sifRawOwner = runtime;
                    g_sifRawRpcInitAnswered = false;
                }
                else if (packet.size() == 16u && words[3] == 1u && receive != 0u &&
                         receive == g_sifRawReceiveBuffer && g_sifRawOwner == runtime && !g_sifRawRpcInitAnswered)
                {
                    answer = true;
                }
            }
            if (!answer)
                return;
            const std::array<uint32_t, 6> reply = {24u, 0u, 0x80000001u, 0u, 0u, 1u};
            if (dispatchSifCommand(rdram, runtime, reply[2], reply.data(), sizeof(reply)))
            {
                std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
                g_sifRawRpcInitAnswered = true;
                if (g_sifWireLogCount++ < 32u)
                    std::cerr << "[SIF:wire] INIT_RPC -> queued SET_SREG(0,1) for retail ISR\n";
            }
        }
    }

    void resetRawSifTransport()
    {
        std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
        resetRawTransportLocked();
    }

    void resetSifState()
    {
        std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
        seedDefaultSifRegsLocked();
    }

    bool dispatchSifCommand(uint8_t *rdram,
                            PS2Runtime *runtime,
                            uint32_t commandId,
                            const void *packet,
                            size_t packetSize) noexcept
    {
        if (!rdram || !runtime || !packet || packetSize < 16u || packetSize > 112u)
            return false;

        SifCmdHandler registered{};
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            const auto handler = g_sifCmdHandlers.find(commandId);
            if (handler == g_sifCmdHandlers.end() || handler->second.function == 0u)
            {
                std::array<uint32_t, 4> header{};
                std::memcpy(header.data(), packet, sizeof(header));
                if ((header[0] & 0xFFu) != packetSize || header[2] != commandId ||
                    retailReceiveBufferLocked(rdram) == 0u || g_sifInboundPackets.size() >= 64u)
                {
                    ps2x::health::hit("sif.rejected", commandId);
                    return false;
                }
                if (commandId==0x80000001u && packetSize==24u && g_sifWireLogCount++<64u)
                {
                    std::array<uint32_t,6> reply{};
                    std::memcpy(reply.data(),packet,sizeof(reply));
                    std::cerr << "[SIF:wire:ee-sreg] index=" << reply[4] << " value=0x" << std::hex << reply[5] << std::dec << '\n';
                }
                try
                {
                    const auto *bytes = static_cast<const uint8_t *>(packet);
                    g_sifInboundPackets.emplace_back(bytes, bytes + packetSize);
                    g_sifCommandWaits.store(true, std::memory_order_release);
                    runtime->eeScheduler().requestCheckpoint(); // the interrupt comes now, not when the running thread stops by itself
                    return true;
                }
                catch (...)
                {
                    return false;
                }
            }
            registered = handler->second;
        }

        if (!runtime->hasFunction(registered.function))
        {
            ps2x::health::hit("ee.missing_callback", registered.function);
            return false;
        }

        const uint32_t packetAddress = runtime->guestMalloc(static_cast<uint32_t>(packetSize), 16u);
        if (packetAddress == 0u)
            return false;

        uint8_t *const first = getMemPtr(rdram, packetAddress);
        uint8_t *const last = getMemPtr(rdram, packetAddress + static_cast<uint32_t>(packetSize - 1u));
        if (!first || !last || last < first || static_cast<size_t>(last - first) != packetSize - 1u)
        {
            runtime->guestFree(packetAddress);
            return false;
        }

        ps2TraceGuestRangeWrite(rdram, packetAddress, static_cast<uint32_t>(packetSize), "SIF command packet", nullptr);
        std::memcpy(first, packet, packetSize);

        try
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::SifCommand;
            invocation.tag = commandId;
            invocation.context = runtime->eeScheduler().captureInvocationContext(runtime->cpu());
            invocation.context.pc = registered.function;
            SET_GPR_U32(&invocation.context, 4, packetAddress);
            SET_GPR_U32(&invocation.context, 5, registered.argument);
            SET_GPR_U32(&invocation.context, 6, 0u);
            SET_GPR_U32(&invocation.context, 7, 0u);
            SET_GPR_U32(&invocation.context, 29, 0u);
            SET_GPR_U32(&invocation.context, 31, 0u);
            invocation.onComplete = [runtime, packetAddress](const R5900Context &, R5900Context &)
            {
                runtime->guestFree(packetAddress);
            };
            runtime->eeScheduler().queueInvocation(std::move(invocation));
            return true;
        }
        catch (...)
        {
            runtime->guestFree(packetAddress);
            return false;
        }
    }

    bool rawSifCommandWaits() noexcept
    {
        return g_sifCommandWaits.load(std::memory_order_acquire);
    }

    void pumpRawSifCommands(uint8_t *rdram, PS2Runtime *runtime)
    {
        // Looked at in any case: what cannot be delivered now is tried again when the scheduler comes by next, after the handler
        // that is in the way.
        g_sifCommandWaits.store(false, std::memory_order_release);
        if (!rdram || !runtime || runtime->eeScheduler().hasInvocation(GuestInvocationKind::Interrupt, 0u) ||
            runtime->eeScheduler().irqQueued(true, 5u)) // one packet, one interrupt
            return;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            const uint32_t receive = retailReceiveBufferLocked(rdram);
            uint8_t sizeByte = 0u;
            if (receive == 0u || !readEeRange(rdram, receive, &sizeByte, 1u))
                return;
            if (sizeByte == 0u)
            {
                g_sifPacketStaged = false;
                if (g_sifInboundPackets.empty()) return;
                const auto &packet = g_sifInboundPackets.front();
                if (!writeEeRange(rdram, receive, packet.data(), static_cast<uint32_t>(packet.size()))) return;
                g_sifInboundPackets.pop_front();
                g_sifPacketStaged = true;
            }
            else if (!g_sifPacketStaged) return;
        }
        // The real ISR copies/consumes the buffer and calls its own handlers.
        // Keep asserting an unconsumed packet if IRQ5 was masked when staged.
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, runtime, 5u);
    }

    void sceSifAddCmdHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cid = getRegU32(ctx, 4);
        const uint32_t handler = getRegU32(ctx, 5);
        const uint32_t argument = getRegU32(ctx, 6);
        std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
        g_sifCmdHandlers[cid] = SifCmdHandler{handler, argument};
        setReturnS32(ctx, 0);
    }

    void sceSifAllocIopHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        const uint32_t reqSize = getRegU32(ctx, 4);
        const uint32_t allocation = runtime ? runtime->allocateIopMemory(reqSize, 64u) : 0u;
        traceIopHeap("sceSifAllocIopHeap", reqSize, allocation);
        setReturnU32(ctx, allocation);
    }

    void sceSifAllocSysMemory(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        const uint32_t size = getRegU32(ctx, 5);
        setReturnU32(ctx, runtime ? runtime->allocateIopMemory(size, 64u) : 0u);
    }

    void sceSifBindRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifBindRpc(rdram, ctx, runtime);
    }

    void sceSifCheckStatRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifCheckStatRpc(rdram, ctx, runtime);
    }

    void sceSifDmaStat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        (void)getRegU32(ctx, 4); // trid

        // Transfers are applied immediately by sceSifSetDma in this runtime.
        setReturnS32(ctx, -1);
    }

    void sceSifExecRequest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSifExitCmd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
        seedDefaultSifRegsLocked();
        setReturnS32(ctx, 0);
    }

    void sceSifExitRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSifFreeIopHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        const uint32_t addr = getRegU32(ctx, 4);
        setReturnS32(ctx, runtime && runtime->freeIopMemory(addr) ? 0 : -1);
    }

    void sceSifFreeSysMemory(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        const uint32_t addr = getRegU32(ctx, 4);
        setReturnS32(ctx, runtime && runtime->freeIopMemory(addr) ? 0 : -1);
    }

    void sceSifGetDataTable(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
        setReturnU32(ctx, g_sifCmdBuffer);
    }

    void sceSifGetIopAddr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnU32(ctx, getRegU32(ctx, 4));
    }

    void sceSifGetNextRequest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSifGetOtherData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t rdAddr = getRegU32(ctx, 4);
        const uint32_t srcAddr = getRegU32(ctx, 5);
        const uint32_t dstAddr = getRegU32(ctx, 6);
        const int32_t sizeSigned = static_cast<int32_t>(getRegU32(ctx, 7));

        if (sizeSigned <= 0)
        {
            setReturnS32(ctx, 0);
            return;
        }

        const uint32_t size = static_cast<uint32_t>(sizeSigned);
        if (size > PS2_RAM_SIZE)
        {
            static uint32_t warnCount = 0;
            if (warnCount < 32u)
            {
                std::cerr << "sceSifGetOtherData rejected oversized transfer size=0x"
                          << std::hex << size << std::dec << std::endl;
                ++warnCount;
            }
            setReturnS32(ctx, -1);
            return;
        }

        if (runtime)
        {
            PS2IopTransport::notifyTransfer(runtime, rdram, {
                                                                ps2x::iop::SifTransferKind::GetOtherData,
                                                                ps2x::iop::SifTransferPhase::BeforeCopy,
                                                                srcAddr,
                                                                dstAddr,
                                                                size,
                                                            });
        }

        std::vector<uint8_t> payload(size);
        if (!runtime || !runtime->isIopMemoryRange(srcAddr, size) ||
            !canAccessEeRange(rdram, dstAddr, size) ||
            !runtime->readIopMemory(srcAddr, payload.data(), payload.size()) ||
            !writeEeRange(rdram, dstAddr, payload.data(), size))
        {
            static uint32_t warnCount = 0;
            if (warnCount < 32u)
            {
                PS2_IF_AGRESSIVE_LOGS({
                    std::cerr << "sceSifGetOtherData copy failed src=0x" << std::hex << srcAddr
                              << " dst=0x" << dstAddr
                              << " size=0x" << size
                              << std::dec << std::endl;
                });
                ++warnCount;
            }
            setReturnS32(ctx, -1);
            return;
        }

        // SifRpcReceiveData_t keeps src/dest/size at offsets 0x10/0x14/0x18.
        if (uint8_t *rd = getMemPtr(rdram, rdAddr))
        {
            std::memcpy(rd + 0x10u, &srcAddr, sizeof(srcAddr));
            std::memcpy(rd + 0x14u, &dstAddr, sizeof(dstAddr));
            std::memcpy(rd + 0x18u, &size, sizeof(size));
        }

        if (runtime)
        {
            PS2IopTransport::notifyTransfer(runtime, rdram, {
                                                                ps2x::iop::SifTransferKind::GetOtherData,
                                                                ps2x::iop::SifTransferPhase::AfterCopy,
                                                                srcAddr,
                                                                dstAddr,
                                                                size,
                                                            });
        }

        setReturnS32(ctx, 0);
    }

    void sceSifGetReg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t reg = getRegU32(ctx, 4);
        uint32_t value = 0u;
        bool shouldLog = false;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            auto it = g_sifRegs.find(reg);
            if (it != g_sifRegs.end())
            {
                value = it->second;
            }
            shouldLog = shouldTraceSifReg(reg) && g_sifGetRegLogCount < 128u;
            if (shouldLog)
            {
                ++g_sifGetRegLogCount;
            }
        }
        if (shouldLog)
        {
            PS2_IF_AGRESSIVE_LOGS({
                auto flags = std::cerr.flags();
                std::cerr << "[sceSifGetReg] reg=0x" << std::hex << reg
                          << " value=0x" << value
                          << " pc=0x" << (ctx ? ctx->pc : 0u)
                          << " ra=0x" << (ctx ? getRegU32(ctx, 31) : 0u)
                          << std::dec << std::endl;
                std::cerr.flags(flags);
            });
        }
        setReturnU32(ctx, value);
    }

    void sceSifGetSreg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t reg = getRegU32(ctx, 4);
        uint32_t value = 0u;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            auto it = g_sifSregs.find(reg);
            if (it != g_sifSregs.end())
            {
                value = it->second;
            }
        }
        setReturnU32(ctx, value);
    }

    void sceSifInitCmd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
        g_sifCmdInitialized = true;
        setReturnS32(ctx, 0);
    }

    void sceSifInitIopHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // The physical IOP allocator is initialized by IopSubsystem::reset().
        setReturnS32(ctx, 0);
    }

    void sceSifInitRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifInitRpc(rdram, ctx, runtime);
    }

    void sceSifIsAliveIop(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void sceSifLoadElf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::sceSifLoadElf(rdram, ctx, runtime);
    }

    void sceSifLoadElfPart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::sceSifLoadElfPart(rdram, ctx, runtime);
    }

    void sceSifLoadFileReset(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSifLoadIopHeap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSifLoadModuleBuffer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::sceSifLoadModuleBuffer(rdram, ctx, runtime);
    }

    void sceSifRebootIop(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        PS2IopTransport::reset(runtime);
        setReturnS32(ctx, 1);
    }

    void sceSifRegisterRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifRegisterRpc(rdram, ctx, runtime);
    }

    void sceSifRemoveCmdHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cid = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
        g_sifCmdHandlers.erase(cid);
        setReturnS32(ctx, 0);
    }

    void sceSifRemoveRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifRemoveRpc(rdram, ctx, runtime);
    }

    void sceSifRemoveRpcQueue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifRemoveRpcQueue(rdram, ctx, runtime);
    }

    void sceSifResetIop(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        PS2IopTransport::reset(runtime);
        setReturnS32(ctx, 1);
    }

    void sceSifRpcLoop(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSifSetCmdBuffer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t newBuffer = getRegU32(ctx, 4);
        uint32_t prev = 0u;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            prev = g_sifCmdBuffer;
            g_sifCmdBuffer = newBuffer;
        }
        setReturnU32(ctx, prev);
    }

    void isceSifSetDChain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        sceSifSetDChain(rdram, ctx, runtime);
    }

    void isceSifSetDma(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        sceSifSetDma(rdram, ctx, runtime);
    }

    void sceSifSetDChain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void sceSifSetDma(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t dmatAddr = getRegU32(ctx, 4);
        const uint32_t count = getRegU32(ctx, 5);

        const uint32_t listAddr = getRegU32(ctx, 4);
        PS2_IF_AGRESSIVE_LOGS({
            std::cerr << "[sceSifSetDma:CALL] pc=0x" << std::hex << ctx->pc
                      << " ra=0x" << getRegU32(ctx, 31)
                      << " list=0x" << listAddr
                      << " count=" << std::dec << count
                      << std::endl;

            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t desc = listAddr + i * 16;
                const uint32_t src = READ32(desc + 0);
                const uint32_t dst = READ32(desc + 4);
                const uint32_t size = READ32(desc + 8);
                const uint32_t attr = READ32(desc + 12);

                std::cerr << "[sceSifSetDma:DESC] i=" << i
                          << " src=0x" << std::hex << src
                          << " dst=0x" << dst
                          << " size=0x" << size
                          << " attr=0x" << attr
                          << " pc=0x" << ctx->pc
                          << " ra=0x" << getRegU32(ctx, 31)
                          << std::dec << std::endl;
            }
        });

        if (!dmatAddr || count == 0u || count > 32u)
        {
            setReturnS32(ctx, 0);
            return;
        }

        std::array<Ps2SifDmaTransfer, 32u> pending{};
        uint32_t pendingCount = 0u;
        bool ok = true;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t entryAddr = dmatAddr + (i * static_cast<uint32_t>(sizeof(Ps2SifDmaTransfer)));
            const uint8_t *entry = getConstMemPtr(rdram, entryAddr);
            if (!entry)
            {
                ok = false;
                break;
            }

            Ps2SifDmaTransfer xfer{};
            std::memcpy(&xfer, entry, sizeof(xfer));
            if (xfer.size <= 0)
            {
                continue;
            }

            const uint32_t sizeBytes = static_cast<uint32_t>(xfer.size);
            if (sizeBytes > PS2_RAM_SIZE)
            {
                ok = false;
                break;
            }
            if (!runtime || !canAccessEeRange(rdram, xfer.src, sizeBytes) || !runtime->isIopMemoryRange(xfer.dest, sizeBytes))
            {
                ok = false;
                break;
            }

            pending[pendingCount++] = xfer;
        }

        if (ok)
        {
            for (uint32_t i = 0; i < pendingCount; ++i)
            {
                const Ps2SifDmaTransfer &xfer = pending[i];
                if (runtime)
                {
                    PS2IopTransport::notifyTransfer(runtime, rdram, {
                                                                        ps2x::iop::SifTransferKind::SetDma,
                                                                        ps2x::iop::SifTransferPhase::BeforeCopy,
                                                                        xfer.src,
                                                                        xfer.dest,
                                                                        static_cast<uint32_t>(xfer.size),
                                                                    });
                }
                const uint32_t sizeBytes = static_cast<uint32_t>(xfer.size);
                std::vector<uint8_t> payload(sizeBytes);
                {
                    // Opt-in diagnostic: PS2X_SIF_DMA_TRACE=1 lists EE -> IOP transfers (capped).
                    static const bool trace = std::getenv("PS2X_SIF_DMA_TRACE") != nullptr;
                    static uint32_t lines = 0u;
                    if (trace && lines < 600u)
                    {
                        ++lines;
                        uint32_t head[3] = {};
                        (void)readEeRange(rdram, xfer.src, head, std::min<uint32_t>(sizeBytes, sizeof(head)));
                        std::fprintf(stderr, "[sif-dma] src=0x%x dest=0x%x size=0x%x attr=0x%x head=%08x %08x %08x\n", xfer.src,
                                     xfer.dest, sizeBytes, static_cast<uint32_t>(xfer.attr), head[0], head[1], head[2]);
                    }
                }
                if (!readEeRange(rdram, xfer.src, payload.data(), sizeBytes) || !runtime->writeIopMemory(xfer.dest, payload.data(), payload.size()))
                {
                    ok = false;
                    break;
                }
                observeRawSifControl(rdram, ctx, runtime, payload, static_cast<uint32_t>(xfer.attr));
                if (runtime)
                {
                    PS2IopTransport::notifyTransfer(runtime, rdram, {
                                                                        ps2x::iop::SifTransferKind::SetDma,
                                                                        ps2x::iop::SifTransferPhase::AfterCopy,
                                                                        xfer.src,
                                                                        xfer.dest,
                                                                        static_cast<uint32_t>(xfer.size),
                                                                    });
                }
            }
        }

        if (!ok)
        {
            static uint32_t warnCount = 0;
            if (warnCount < 32u)
            {
                PS2_IF_AGRESSIVE_LOGS({
                    std::cerr << "sceSifSetDma failed dmat=0x" << std::hex << dmatAddr
                              << " count=0x" << count
                              << std::dec << std::endl;
                });
                ++warnCount;
            }
            setReturnS32(ctx, 0);
            return;
        }

        // Channel 5 brings packets from the IOP. A game with a SIF library of its own gets this interrupt with every packet
        // (pumpRawSifCommands) and not for what it sends itself.
        bool ownLibrary = false;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            ownLibrary = retailReceiveBufferLocked(rdram) != 0u;
        }
        if (!ownLibrary)
            ps2_syscalls::dispatchDmacHandlersForCause(rdram, runtime, 5u);

        setReturnS32(ctx, static_cast<int32_t>(allocateSifDmaTransferId()));
    }

    void sceSifSetIopAddr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnU32(ctx, getRegU32(ctx, 5));
    }

    void sceSifSetReg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t reg = getRegU32(ctx, 4);
        const uint32_t value = getRegU32(ctx, 5);
        uint32_t prev = 0u;
        bool shouldLog = false;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            auto it = g_sifRegs.find(reg);
            if (it != g_sifRegs.end())
            {
                prev = it->second;
            }
            g_sifRegs[reg] = value;
            shouldLog = shouldTraceSifReg(reg) && g_sifSetRegLogCount < 128u;
            if (shouldLog)
            {
                ++g_sifSetRegLogCount;
            }
        }
        if (shouldLog)
        {
            PS2_IF_AGRESSIVE_LOGS({
                auto flags = std::cerr.flags();
                std::cerr << "[sceSifSetReg] reg=0x" << std::hex << reg
                          << " prev=0x" << prev
                          << " value=0x" << value
                          << " pc=0x" << (ctx ? ctx->pc : 0u)
                          << " ra=0x" << (ctx ? getRegU32(ctx, 31) : 0u)
                          << std::dec << std::endl;
                std::cerr.flags(flags);
            });
        }
        setReturnU32(ctx, prev);
    }

    void sceSifSetRpcQueue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::SifSetRpcQueue(rdram, ctx, runtime);
    }

    void sceSifSetSreg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t reg = getRegU32(ctx, 4);
        const uint32_t value = getRegU32(ctx, 5);
        uint32_t prev = 0u;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            auto it = g_sifSregs.find(reg);
            if (it != g_sifSregs.end())
            {
                prev = it->second;
            }
            g_sifSregs[reg] = value;
        }
        setReturnU32(ctx, prev);
    }

    void sceSifSetSysCmdBuffer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t newBuffer = getRegU32(ctx, 4);
        uint32_t prev = 0u;
        {
            std::lock_guard<std::mutex> lock(g_sifCmdStateMutex);
            prev = g_sifSysCmdBuffer;
            g_sifSysCmdBuffer = newBuffer;
        }
        setReturnU32(ctx, prev);
    }

    void sceSifStopDma(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSifSyncIop(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void sceSifWriteBackDCache(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }
}
