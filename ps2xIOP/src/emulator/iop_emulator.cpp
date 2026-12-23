#include "iop_emulator.h"
#include "devices/iop_sio2.h"
#include "devices/iop_spu2.h"
#include "imports/iop_cdvd.h"
#include "core/iop_cpu.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "services/iop_module_loader.h"
#include "services/card_resident_link.h"
#include "services/iop_rpc.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <utility>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }

        bool iequals(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

    }

    class IopEmulator::Impl final : public IopGuestExecutor
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
        };

        struct ThreadAlarm
        {
            ScheduledGuestCallback callback;
            uint64_t sequence = 0u;
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sio2(host, memory),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            reset();
        }

        void reset()
        {
            memory.reset();
            sio2.reset();
            memory.attachSio2(&sio2);
            spu2.attachClock(&totalCycles);
            spu2.reset();
            memory.attachSpu2(&spu2);
            spu2.setTraceContext([](void *user) -> uint64_t {
                const Impl &self = *static_cast<const Impl *>(user);
                const uint64_t thread = static_cast<uint32_t>(self.kernel.currentThreadId());
                return (thread << 32u) | (self.activeCpu ? self.activeCpu->pc : 0u);
            }, this);
            kernel.reset();
            modules.clear();
            imports.reset();
            rpc.reset();
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            ioman.reset();
            pendingDmaInterrupts.clear();
            pendingGuestCallbacks.clear();
            pendingSifDmaCompletions.clear();
            pendingThreadAlarms.clear();
            startedThreads.clear();
            activeThreadAlarm.reset();
            activeThreadAlarmCancelled = false;
            nextThreadAlarmSequence = 1u;
            servicingThreadAlarms = false;
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            totalCycles = 0;
            eeCycles = 0;
            vblank.reset();
            totalInstructions = 0;
            threadTraceCount = 0u;
            sifDmaTraceCount = 0u;
            iopPcTraceCount = 0u;
            nextThreadTrace = 1000000u;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            callDepth = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};
            secrBootHandlers = {};
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            memory.write8(address, value);
            schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            memory.write16(address, value);
            schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            memory.write32(address, value);
            schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (const auto dma = memory.takeDmaStart())
                pendingDmaInterrupts.emplace(totalCycles + dma->delayCycles, *dma);
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            Missing,
        };

        ImportDisposition dispatchImport(const IopImportCall &call, CpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "cdvdman") && cdvd.dispatchImport(call.ordinal, cpu))
            {
                if (const auto callback = cdvd.takeCompletionCallback())
                {
                    pendingGuestCallbacks.emplace(
                        totalCycles + kCdvdCompletionCycles,
                        ScheduledGuestCallback{
                            callback->address,
                            callback->gp,
                            callback->reason,
                        });
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "loadcore") && loadcore.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "thbase") || iequals(call.library, "threadman"))
            {
                if (call.ordinal >= 35u && call.ordinal <= 38u)
                {
                    constexpr uint64_t minWait = kIopClockHz / 10000u; // SDK: 100 microseconds.
                    if (call.ordinal <= 36u)
                    {
                        std::array<uint32_t, 2> clock{};
                        if (!memory.ownsRamRange(a0, sizeof(clock)) ||
                            !memory.readRam(a0, clock.data(), sizeof(clock)) ||
                            !memory.ownsRamRange(cpu.gpr[5], 8u))
                        {
                            setV0(static_cast<uint32_t>(-402));
                            return ImportDisposition::Handled;
                        }
                        for (const auto &[due, alarm] : pendingThreadAlarms)
                            if (alarm.callback.function == cpu.gpr[5] && alarm.callback.argument == cpu.gpr[6])
                            {
                                setV0(static_cast<uint32_t>(-104));
                                return ImportDisposition::Handled;
                            }
                        if (pendingThreadAlarms.size() >= 256u)
                        {
                            setV0(static_cast<uint32_t>(-400));
                            return ImportDisposition::Handled;
                        }
                        const uint64_t ticks = std::max(minWait, uint64_t{clock[0]} | (uint64_t{clock[1]} << 32u));
                        if (clock[1] == 0u && clock[0] < minWait)
                            memory.write32(a0, static_cast<uint32_t>(minWait));
                        const uint64_t due = totalCycles + std::min(ticks, UINT64_MAX - totalCycles);
                        pendingThreadAlarms.emplace(due, ThreadAlarm{
                            {cpu.gpr[5], cpu.gpr[28], cpu.gpr[6]}, nextThreadAlarmSequence++});
                        setV0(0u);
                    }
                    else
                    {
                        bool removed = false;
                        for (auto alarm = pendingThreadAlarms.begin(); alarm != pendingThreadAlarms.end();)
                            if (alarm->second.callback.function == a0 && alarm->second.callback.argument == cpu.gpr[5])
                            {
                                alarm = pendingThreadAlarms.erase(alarm);
                                removed = true;
                            }
                            else ++alarm;
                        setV0(removed ? 0u : static_cast<uint32_t>(-105));
                    }
                    return ImportDisposition::Handled;
                }
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thsemap"))
            {
                return kernel.dispatchSemaphoreImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thevent"))
            {
                return kernel.dispatchEventImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "sifcmd"))
            {
                return rpc.dispatchSifCmdImport(call.ordinal, cpu, this)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "intrman") && intrman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "secrman"))
            {
                if (const auto target = imports.resolve(call.library, call.ordinal, call.version))
                {
                    cpu.pc = target;
                    cpu.branchPending = false;
                    return ImportDisposition::JumpToGuest;
                }
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                default:
                    break;
                }
            }
            if (iequals(call.library, "modload") && call.ordinal == 12u)
            {
                // SetSecrmanCallbacks registers three module-owned function pointers.
                for (size_t i = 0; i < secrBootHandlers.size(); ++i)
                    secrBootHandlers[i] = {cpu.gpr[4+i], cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "modload") && call.ordinal == 13u)
            {
                checkKelfPathCallback = {a0, cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "ioman") && ioman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sifman"))
            {
                const bool handled = rpc.dispatchSifManImport(call.ordinal, cpu);
                if (handled && call.ordinal == 32u)
                {
                    // The bridge has already validated and committed the actual DMA.
                    // Defer the native completion callback, preserving its module GP
                    // and userdata. Rejected transfers must not signal completion.
                    if (cpu.gpr[2] != 0u && cpu.gpr[6] != 0u)
                        pendingSifDmaCompletions.emplace(totalCycles + 1u,
                            ScheduledGuestCallback{cpu.gpr[6], cpu.gpr[28], cpu.gpr[7]});
                    static const bool trace = [] {
                        const char *value = std::getenv("PS2X_INPUT_TRACE");
                        return value && *value == '1';
                    }();
                    if (trace && sifDmaTraceCount++ < 16u)
                    {
                        std::ostringstream out;
                        out << "[SIF:dma-completion] pc=0x" << std::hex << cpu.pc
                            << " descriptors=0x" << cpu.gpr[4] << " count=" << std::dec << cpu.gpr[5]
                            << " callback=0x" << std::hex << cpu.gpr[6]
                            << " userdata=0x" << cpu.gpr[7] << " gp=0x" << cpu.gpr[28]
                            << " dmaId=" << std::dec << cpu.gpr[2];
                        log(LogLevel::Debug, out.str());
                    }
                }
                return handled
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman"))
            {
                if (call.ordinal == 28u && (a0 == IopSio2::kDmaIn || a0 == IopSio2::kDmaOut))
                {
                    setV0(sio2.dmaRequest(a0, cpu.gpr[5], cpu.gpr[6], cpu.gpr[7], memory.read32(cpu.gpr[29] + 16u)) ? 1u : 0u);
                    return ImportDisposition::Handled;
                }
                if (call.ordinal == 32u && (a0 == IopSio2::kDmaIn || a0 == IopSio2::kDmaOut))
                    (void)sio2.dmaTransfer(a0);
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "stdio") && stdio.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sysclib"))
            {
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "heaplib") && heaplib.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            std::ostringstream out;
            out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc;
            log(LogLevel::Warning, out.str());
            setV0(0);
            return ImportDisposition::Missing;
        }

        bool step(CpuState &cpu)
        {
            if (cpu.stopped)
                return false;
            // Optional bounded native-IOP observation; reads RAM without MMIO.
            static const uint32_t tracePc = [] {
                const char *value = std::getenv("PS2X_IOP_TRACE_PC");
                return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
            }();
            static const bool negativeOnly = [] {
                const char *value = std::getenv("PS2X_IOP_TRACE_NEGATIVE");
                return value && *value == '1';
            }();
            if (tracePc != 0u && physicalAddress(cpu.pc) == tracePc &&
                (!negativeOnly || (cpu.gpr[2] & 0x80000000u) != 0u) && iopPcTraceCount < 64u)
            {
                ++iopPcTraceCount;
                std::ostringstream out;
                out << "[IOP:pc-observe] pc=0x" << std::hex << cpu.pc
                    << " thread=" << std::dec << kernel.currentThreadId();
                for (uint32_t r = 0u; r < 32u; ++r)
                    out << " r" << std::dec << r << "=0x" << std::hex << cpu.gpr[r];
                for (const uint32_t r : {4u, 16u, 29u})
                {
                    std::array<uint32_t, 40> words{};
                    if (memory.readRam(cpu.gpr[r], words.data(), sizeof(words)))
                    {
                        out << " ram-r" << std::dec << r << '=' << std::hex;
                        for (const uint32_t word : words) out << ' ' << word;
                    }
                }
                log(LogLevel::Debug, out.str());
            }
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            if (physicalAddress(cpu.pc) >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
                return true;

            if (const auto import = imports.decode(cpu.pc))
            {
                const ImportDisposition disposition = dispatchImport(*import, cpu);
                ++totalInstructions;
                ++totalCycles;
                if (disposition == ImportDisposition::Missing)
                {
                    cpu.stopped = true;
                    return false;
                }
                if (disposition == ImportDisposition::JumpToGuest)
                    return true;
                cpu.pc = cpu.gpr[31];
                cpu.branchPending = false;
                return !cpu.stopped;
            }

            const bool running = cpuCore.executeInstruction(cpu);
            schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            if (cpu.exception && (cpu.cop0[13] & 0x7Cu) == (9u << 2))
            {
                // A guest BREAK at a registered unsupported entry must not
                // fall through an empty exception vector into ordinary RAM.
                const auto pc = cpu.cop0[14];
                const auto ordinal = static_cast<uint16_t>(memory.read32(pc) >> 16);
                const auto target = ordinal < 14 ? imports.resolve("secrman", ordinal, 0x0103)
                    : ordinal < 17 ? secrBootHandlers[ordinal - 14].function : 0u;
                if (target && pc == target)
                {
                    log(LogLevel::Error, "[IOP] unsupported secrman ordinal " + std::to_string(ordinal));
                    cpu.stopped = true;
                    return false;
                }
            }
            return running;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            CpuState *previous = activeCpu;
            activeCpu = &cpu;
            const uint64_t start = totalInstructions;
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                if (!step(cpu))
                    break;
                if (!servicingDmaInterrupts && (!pendingDmaInterrupts.empty() || memory.interruptStatus()))
                    servicePendingDmaInterrupts();
                if (!servicingGuestCallbacks && !pendingGuestCallbacks.empty())
                    servicePendingGuestCallbacks();
                if (!servicingGuestCallbacks && !pendingSifDmaCompletions.empty())
                    servicePendingSifDmaCompletions();
                if (!pendingThreadAlarms.empty())
                    servicePendingThreadAlarms();
            }
            activeCpu = previous;
            return static_cast<uint32_t>(totalInstructions - start);
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions,
                              bool *returnedNormally = nullptr)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            if (depth < kCallStackCapacity)
            {
                const uint32_t stackTop = kCallStackLimit - depth * kCallStackSize;
                cpu.gpr[29] = stackTop - 32u;
            }
            else if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
            {
                // Extremely deep re-entrancy borrows unused space below the
                // suspended caller's live frame. Stack growth remains away
                // from the caller, so its saved registers stay intact.
                cpu.gpr[29] = (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            }
            else
            {
                cpu.gpr[29] = kCallStackBase - 32u;
            }
            cpu.gpr[31] = kCallReturnSentinel;
            runCpu(cpu, budget);
            if (returnedNormally) *returnedNormally = cpu.pc == kCallReturnSentinel;
            return cpu.gpr[2];
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget);
        }

        // A thread whose end somebody waits for: a call from the EE that runs beside it.
        struct StartedThread
        {
            int id = 0;
            const char *what = "";
            std::function<void(std::optional<uint32_t>)> ended;
        };

        bool startRpcFunction(uint32_t address, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t gp,
                              uint32_t borrowedStackTop, std::function<void(std::optional<uint32_t>)> ended) override
        {
            return watchThread(kernel.createRpcCallThread(address, gp, a0, a1, a2, a3, borrowedStackTop), "rpc-call", address, std::move(ended));
        }

        bool watchThread(int id, const char *what, uint32_t entry, std::function<void(std::optional<uint32_t>)> ended)
        {
            if (id == 0)
            {
                logDropped(what, entry);
                return false;
            }
            startedThreads.push_back({id, what, std::move(ended)});
            return true;
        }

        void logDropped(const char *what, uint32_t entry)
        {
            std::ostringstream out;
            out << "[IOP:" << what << "-dropped] entry=0x" << std::hex << entry << " reason=no-stack maxFree=0x" << memory.maxFreeMemory();
            log(LogLevel::Error, out.str());
        }

        // After every time slice: a thread that has returned gives its result to whoever started it.
        void finishStartedThreads()
        {
            for (size_t i = 0u; i < startedThreads.size();)
            {
                const IopThread *thread = kernel.findThread(startedThreads[i].id);
                if (thread && thread->state != IopThreadState::Dormant && thread->state != IopThreadState::Dead)
                {
                    ++i;
                    continue;
                }
                const StartedThread started = std::move(startedThreads[i]);
                startedThreads.erase(startedThreads.begin() + static_cast<std::ptrdiff_t>(i));
                std::optional<uint32_t> result;
                if (thread && !thread->exitedExplicitly && thread->cpu.pc == kThreadReturnSentinel)
                {
                    result = thread->cpu.gpr[2];
                    kernel.releaseModuleStartThread(started.id);
                }
                else // a fault, ExitThread or the end of its module is not a returned value; its storage stays until reset
                {
                    std::ostringstream out;
                    out << "[IOP:" << started.what << "-failed] thread=" << started.id << " ended without returning";
                    if (thread)
                        out << " entry=0x" << std::hex << thread->entry << " pc=0x" << thread->cpu.pc << " ra=0x" << thread->cpu.gpr[31];
                    log(LogLevel::Error, out.str());
                    kernel.suspendModuleStartThread(started.id);
                }
                started.ended(result); // may start the next one
                i = 0u;
            }
        }

        std::optional<uint32_t> executeRpcFunction(uint32_t address,
            uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t gp, uint32_t borrowedStackTop) override
        {
            return runThreadedFunction(address, a0, a1, a2, a3, gp, true, borrowedStackTop);
        }

        // Not that good to use exception handling for control flow but will do for now
        void servicePendingDmaInterrupts()
        {
            if (servicingDmaInterrupts)
                return;
            servicingDmaInterrupts = true;
            try
            {
                while (!pendingDmaInterrupts.empty() && pendingDmaInterrupts.begin()->first <= totalCycles)
                {
                    const auto event = pendingDmaInterrupts.begin()->second;
                    pendingDmaInterrupts.erase(pendingDmaInterrupts.begin());
                    if (event.irq == IopSio2::kIrq)
                        memory.completeSio2(event.generation);
                    else
                        (void)intrman.dispatchInterrupt(event.irq, *this);
                }
                for (const int irq : {3, IopSio2::kIrq})
                {
                    const auto mask = 1u << irq;
                    if (memory.interruptControl() && (memory.interruptStatus() & memory.interruptMask() & mask) &&
                        intrman.dispatchInterrupt(irq, *this))
                        memory.setInterruptStatus(memory.interruptStatus() & ~mask);
                }
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }

        void servicePendingGuestCallbacks()
        {
            if (servicingGuestCallbacks || pendingGuestCallbacks.empty())
                return;

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                    break;
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            try
            {
                for (const ScheduledGuestCallback &callback : callbacks)
                {
                    if (callback.function != 0u)
                    {
                        (void)callFunction(callback.function,
                                           callback.argument,
                                           0u,
                                           0u,
                                           0u,
                                           callback.gp,
                                           100000u);
                    }
                }
            }
            catch (...)
            {
                servicingGuestCallbacks = false;
                throw;
            }
            servicingGuestCallbacks = false;
        }

        void servicePendingSifDmaCompletions()
        {
            if (servicingGuestCallbacks || memory.interruptControl() == 0u)
                return;
            servicingGuestCallbacks = true;
            struct CallbackGuard
            {
                bool &active;
                ~CallbackGuard() { active = false; }
            } guard{servicingGuestCallbacks};

            // Bound this pump to the entry queue size. A callback may submit
            // another transfer, but may not make one service call run forever.
            // Remove only the callback about to execute: stopModule can still
            // cancel every other queued target without a stale local snapshot.
            for (size_t remaining = pendingSifDmaCompletions.size(); remaining != 0u; --remaining)
            {
                if (memory.interruptControl() == 0u || pendingSifDmaCompletions.empty())
                    break;
                const auto next = pendingSifDmaCompletions.begin();
                if (next->first > totalCycles)
                    break;
                const ScheduledGuestCallback callback = next->second;
                pendingSifDmaCompletions.erase(next);
                if (callback.function != 0u)
                    (void)callFunction(callback.function, callback.argument,
                        0u, 0u, 0u, callback.gp, 100000u);
            }
        }

        void servicePendingThreadAlarms()
        {
            if (servicingThreadAlarms || servicingDmaInterrupts || servicingGuestCallbacks ||
                memory.interruptControl() == 0u || pendingThreadAlarms.empty()) return;
            servicingThreadAlarms = true;
            const int previousThread = kernel.currentThreadId();
            struct AlarmScope
            {
                Impl &owner;
                int previous;
                ~AlarmScope()
                {
                    owner.kernel.restoreCurrentThread(previous);
                    owner.activeThreadAlarm.reset();
                    owner.servicingThreadAlarms = false;
                }
            } guard{*this, previousThread};
            const uint64_t sequenceLimit = nextThreadAlarmSequence;
            for (size_t remaining = pendingThreadAlarms.size(); remaining != 0u; --remaining)
            {
                if (memory.interruptControl() == 0u || pendingThreadAlarms.empty()) break;
                const auto next = pendingThreadAlarms.begin();
                if (next->first > totalCycles || next->second.sequence >= sequenceLimit) break;
                const uint64_t previousDue = next->first;
                const ScheduledGuestCallback callback = next->second.callback;
                pendingThreadAlarms.erase(next);
                activeThreadAlarm = callback;
                activeThreadAlarmCancelled = false;
                kernel.restoreCurrentThread(0); // Native alarm callbacks are interrupt work, not a waiting thread.
                bool normalReturn = false;
                const uint32_t repeat = callFunction(callback.function, callback.argument,
                    0u, 0u, 0u, callback.gp, 100000u, &normalReturn);
                kernel.restoreCurrentThread(previousThread);
                if (normalReturn && repeat != 0u && !activeThreadAlarmCancelled)
                {
                    const bool replaced = std::any_of(pendingThreadAlarms.begin(), pendingThreadAlarms.end(),
                        [&](const auto &entry) { return entry.second.callback.function == callback.function &&
                            entry.second.callback.argument == callback.argument; });
                    if (!replaced && pendingThreadAlarms.size() < 256u)
                    {
                        const uint64_t delay = std::max<uint64_t>(repeat, kIopClockHz / 10000u);
                        pendingThreadAlarms.emplace(previousDue + std::min(delay, UINT64_MAX - previousDue),
                            ThreadAlarm{callback, nextThreadAlarmSequence++});
                    }
                }
                activeThreadAlarm.reset();
            }
        }

        // Only the thread and timer minima are cached. Read queue heads and
        // interrupt enables live, including after guest callbacks and EE transfers.
        uint64_t nextIdleEvent() const noexcept
        {
            uint64_t next = timrman.nextEventCycle(kernel.idleUntil());
            if (!pendingDmaInterrupts.empty())
                next = std::min(next, pendingDmaInterrupts.begin()->first);
            if (!pendingGuestCallbacks.empty())
                next = std::min(next, pendingGuestCallbacks.begin()->first);
            if (memory.interruptControl() != 0u)
            {
                if (!pendingSifDmaCompletions.empty())
                    next = std::min(next, pendingSifDmaCompletions.begin()->first);
                if (!pendingThreadAlarms.empty())
                    next = std::min(next, pendingThreadAlarms.begin()->first);
            }
            return next;
        }

        // Commands and latched IRQs have no queue deadline and must enter the normal pump.
        bool pumpDue() const noexcept
        {
            constexpr uint32_t irqMask = (1u << 3) | (1u << IopSio2::kIrq);
            return rpc.hasPendingCommands() ||
                (memory.interruptControl() && (memory.interruptStatus() & memory.interruptMask() & irqMask));
        }

        bool runCycles(uint64_t cycles) noexcept
        {
            const uint64_t target = totalCycles + cycles;
            // The loop services [totalCycles, target). An event exactly at
            // target belongs to the next slice.
            if (target > totalCycles && target <= nextIdleEvent() && !pumpDue())
            {
                totalCycles = target;
                return true;
            }
            runUntil(target);
            return cycles == 0u;
        }

        // Runs the IOP up to a moment of the EE's clock. True: only its clock moved. Nothing happens when it is there already, is
        // ahead of it after a call that ran to its end at once, or when it is the IOP itself that asks.
        bool followEe(uint64_t eeCycle) noexcept
        {
            const uint64_t target = eeCycle / kEeCyclesPerIopCycle;
            if (followingEe || target <= totalCycles)
                return true;
            followingEe = true;
            const bool quiet = runCycles(target - totalCycles);
            followingEe = false;
            return quiet;
        }

        void runUntil(uint64_t target) noexcept
        {
            try
            {
                while (totalCycles < target)
                {
                    rpc.dispatchPendingCommands(*this);
                    servicePendingDmaInterrupts();
                    servicePendingGuestCallbacks();
                    servicePendingSifDmaCompletions();
                    servicePendingThreadAlarms();
                    timrman.serviceDue(totalCycles, *this);
                    IopThread *next = kernel.beginNextReady(totalCycles);
                    if (!next)
                    {
                        const uint64_t nextWake = nextIdleEvent();
                        totalCycles = std::max(totalCycles + 1u, std::min(target, nextWake));
                        continue;
                    }
                    const uint64_t before = totalCycles;
                    const uint64_t instructionsBefore = totalInstructions;
                    runCpu(next->cpu, static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles)));
                    next->instructionsRun += totalInstructions - instructionsBefore;
                    const bool traceLongRun=totalInstructions>=nextThreadTrace && nextThreadTrace<=8000000u;
                    if (traceLongRun) nextThreadTrace+=1000000u;
                    if (threadTraceCount++ < 16u || traceLongRun)
                    {
                        std::ostringstream out;
                        out << "[IOP:thread] id=" << next->id << " entry=0x" << std::hex << next->entry
                            << " pc=0x" << next->cpu.pc << " ra=0x" << next->cpu.gpr[31]
                            << " op=0x" << memory.read32(next->cpu.pc) << " a0=0x" << next->cpu.gpr[4]
                            << " a1=0x" << next->cpu.gpr[5] << std::dec
                            << " instructions=" << (totalCycles-before) << " state=" << static_cast<int>(next->state)
                            << " stopped=" << next->cpu.stopped << " yielded=" << next->cpu.yielded;
                        log(LogLevel::Debug,out.str());
                    }
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (!startedThreads.empty())
                        finishStartedThreads();
                    if (totalCycles == before)
                        ++totalCycles;
                }
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
        }

        std::optional<uint32_t> runModuleStart(uint32_t entry, uint32_t argc,
            uint32_t argv, uint32_t gp)
        {
            return runThreadedFunction(entry, argc, argv, 0u, 0u, gp, false);
        }

        std::optional<uint32_t> runThreadedFunction(uint32_t entry, uint32_t a0,
            uint32_t a1, uint32_t a2, uint32_t a3, uint32_t gp, bool rpcCall, uint32_t borrowedStackTop = 0u)
        {
            const int previousThread = kernel.currentThreadId();
            const int loader = rpcCall ? kernel.createRpcCallThread(entry, gp, a0, a1, a2, a3, borrowedStackTop) :
                kernel.createModuleStartThread(entry, gp, a0, a1);
            if (loader == 0)
            {
                // Never fall back to a non-blocking CPU, but never drop a call silently either.
                logDropped(rpcCall ? "rpc-call" : "module-start", entry);
                return std::nullopt;
            }
            struct LoaderScope
            {
                IopKernel &kernel;
                int loader, previous;
                CpuState *&active;
                CpuState *previousCpu;
                bool completed = false;
                ~LoaderScope()
                {
                    active = previousCpu;
                    if (completed)
                        kernel.releaseModuleStartThread(loader);
                    else
                        kernel.suspendModuleStartThread(loader);
                    kernel.restoreCurrentThread(previous);
                }
            } scope{kernel, loader, previousThread, activeCpu, activeCpu};
            const uint64_t firstInstruction = totalInstructions;
            constexpr uint64_t window = 2u * kIopClockHz;
            uint64_t deadline = totalCycles + window;
            uint64_t instructionLimit = firstInstruction + kMaxCallInstructions;
            uint64_t completed = sio2.stats().completedPageOperations;
            // A measured 8 MiB guest format takes 27 two-second windows at
            // current bus timing. Leave headroom for retries and dirty media.
            unsigned windowsRemaining = 64;
            for (;;)
            {
                const IopThread *thread = kernel.findThread(loader);
                if (!thread)
                    break;
                if (thread->state == IopThreadState::Dormant)
                {
                    if (!thread->exitedExplicitly && thread->cpu.pc == kThreadReturnSentinel)
                    {
                        scope.completed = true;
                        return thread->cpu.gpr[2];
                    }
                    break; // A fault/ExitThread is not a returned start value.
                }
                if (totalCycles >= deadline || totalInstructions >= instructionLimit)
                {
                    // Probes, failed requests and pad polls cannot renew the budget.
                    if (!rpcCall || completed == sio2.stats().completedPageOperations || --windowsRemaining == 0)
                        break;
                    completed = sio2.stats().completedPageOperations;
                    deadline = totalCycles + window;
                    instructionLimit = totalInstructions + kMaxCallInstructions;
                }
                runCycles(std::min<uint64_t>(kDefaultSlice, deadline - totalCycles));
            }
            std::ostringstream out;
            out << (rpcCall ? "[IOP:rpc-call-failed] entry=0x" : "[IOP:module-start-failed] entry=0x") << std::hex << entry
                << " no normal return within the bounded loader context; storage quarantined until reset";
            if (const IopThread *thread = kernel.findThread(loader))
            {
                out << " pc=0x" << std::hex << thread->cpu.pc << " ra=0x" << thread->cpu.gpr[31]
                    << " sp=0x" << thread->cpu.gpr[29] << " state=" << std::dec << static_cast<int>(thread->state)
                    << " waitId=" << thread->waitId << " waitBits=0x" << std::hex << thread->waitBits
                    << " waitMode=0x" << thread->waitMode << " instructions=" << std::dec
                    << (totalInstructions - firstInstruction);
            }
            log(LogLevel::Error, out.str());
            return std::nullopt;
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            uint32_t args = 0u;
            const auto module = placeImage(std::move(path), image, arguments, argumentSize, args);
            return module ? imageStarted(*module, runModuleStart(module->entry, argumentSize, args, module->gp)) : ModuleLoadResult{true, -1, -1};
        }

        // The same without waiting for the module's start function: `ended` gets the result when it has returned.
        void startImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize,
                        std::function<void(const ModuleLoadResult &)> ended)
        {
            uint32_t args = 0u;
            const auto module = placeImage(std::move(path), image, arguments, argumentSize, args);
            if (!module || !watchThread(kernel.createModuleStartThread(module->entry, module->gp, argumentSize, args), "module-start", module->entry,
                                        [this, module = *module, ended](std::optional<uint32_t> returned) { ended(imageStarted(module, returned)); }))
                ended({true, -1, -1});
        }

        std::optional<Module> placeImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize, uint32_t &args)
        {
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            // PS2X_IOP_HEAP_GAP=0 (diagnostic): keep the heap out of the space above the modules, as before.
            static const bool heapGap = []() { const char *e = std::getenv("PS2X_IOP_HEAP_GAP"); return !(e && e[0] == '0'); }();
            if (heapGap)
                memory.setModuleEnd(moduleCursor);
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return std::nullopt;
            }
            if (!loaded.relocationsComplete)
            {
                log(LogLevel::Error, "[IOP] rejected incomplete IRX relocation");
                return std::nullopt;
            }

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;

            args = 0u;
            if (arguments && argumentSize)
            {
                args = allocate(argumentSize + 1u, 16u);
                if (args)
                {
                    writeRam(args, arguments, argumentSize);
                    write8(args + argumentSize, 0u);
                }
            }
            // argv stays allocated: resident modules may keep pointers into it, and with heap hole reuse a
            // freed argv block would be handed to the next allocation. It is a few bytes per module load.
            return module;
        }

        ModuleLoadResult imageStarted(Module module, std::optional<uint32_t> returned)
        {
            ModuleLoadResult result{true, -1, -1};
            if (!returned)
                return result;
            const uint32_t startResult = *returned;
            module.resident = startResult == 0u || startResult == 2u;
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readElfFromGuest(host, guestAddress, image))
                return {true, -1, -1};
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            CardResidentLink(memory, imports).unloading(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            const auto ownsCallback = [&](uint32_t function) {
                const uint32_t target = physicalAddress(function);
                return target >= it->second.base && target - it->second.base < it->second.size;
            };
            for (auto &handler : secrBootHandlers)
                if (ownsCallback(handler.function)) handler = {};
            for (auto *handler : {&secrMcCommandHandler, &secrMcDevIdHandler, &checkKelfPathCallback})
                if (ownsCallback(handler->function)) *handler = {};
            for (auto alarm = pendingThreadAlarms.begin(); alarm != pendingThreadAlarms.end();)
                if (ownsCallback(alarm->second.callback.function)) alarm = pendingThreadAlarms.erase(alarm);
                else ++alarm;
            if (activeThreadAlarm && ownsCallback(activeThreadAlarm->function)) activeThreadAlarmCancelled = true;
            for (auto completion = pendingSifDmaCompletions.begin(); completion != pendingSifDmaCompletions.end();)
            {
                const uint32_t target = physicalAddress(completion->second.function);
                if (target >= it->second.base && target - it->second.base < it->second.size)
                    completion = pendingSifDmaCompletions.erase(completion);
                else
                    ++completion;
            }
            modules.erase(it);
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        IopHost &host;
        IopMemory memory;
        IopSio2 sio2;
        IopSpu2 spu2;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        IopRpcBridge rpc;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::multimap<uint64_t, IopMemory::DmaStart> pendingDmaInterrupts;
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        std::multimap<uint64_t, ScheduledGuestCallback> pendingSifDmaCompletions;
        std::multimap<uint64_t, ThreadAlarm> pendingThreadAlarms;
        std::vector<StartedThread> startedThreads;
        std::optional<ScheduledGuestCallback> activeThreadAlarm;
        uint64_t nextThreadAlarmSequence = 1u;
        bool activeThreadAlarmCancelled = false;
        bool servicingThreadAlarms = false;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        uint64_t totalCycles = 0;
        uint64_t eeCycles = 0;      // where the EE's clock stands
        bool followingEe = false;   // inside followEe()
        uint64_t lastAudioFlush = 0;
        uint64_t totalInstructions = 0;
        uint32_t threadTraceCount = 0u;
        uint32_t sifDmaTraceCount = 0u;
        uint32_t iopPcTraceCount = 0u;
        uint64_t nextThreadTrace = 1000000u;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        uint32_t callDepth = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
        std::array<GuestCallback, 3> secrBootHandlers{};
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::mountCard(unsigned slot, CardStore *store) noexcept
    {
        CardResidentLink(m_impl->memory, m_impl->imports).mediaChanged(slot);
        m_impl->sio2.mount(slot, store);
    }

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->stopModule(moduleId, result);
    }

    uint64_t IopEmulator::quietEeCycles() const noexcept
    {
        // Something can only happen at a step. The first one comes after the last whole step that ends before the next thing is
        // due: a thread, a timer, an interrupt, or the sound that is handed over.
        const uint64_t now = m_impl->eeCycles;
        uint64_t last = now / kEeCyclesPerStep;
        if (!m_impl->pumpDue() && m_impl->totalCycles >= m_impl->lastAudioFlush)
        {
            const uint64_t free = std::min(m_impl->nextIdleEvent(), m_impl->lastAudioFlush + kAudioFlushCycles - 1u);
            last = std::max(last, free * kEeCyclesPerIopCycle / kEeCyclesPerStep);
        }
        return (last + 1u) * kEeCyclesPerStep - now - 1u;
    }

    bool IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        // A call that the EE makes the old way runs to its end at once (handleRpc, loadModule; the calls of a game's own SIF library
        // are started and run beside it). The IOP's clock is then ahead by what the call took, and it waits until the EE has caught
        // up, but for no more than one field, because the pad and the sound have to go on.
        const uint64_t ahead = (m_impl->totalCycles - std::min(m_impl->totalCycles, kVblankPeriodCycles)) * kEeCyclesPerIopCycle;
        if (ahead > m_impl->eeCycles)
            m_impl->eeCycles = ahead + m_impl->eeCycles % kEeCyclesPerIopCycle;
        const uint64_t step = m_impl->eeCycles / kEeCyclesPerStep;
        m_impl->eeCycles += eeCycles;
        if (m_impl->eeCycles / kEeCyclesPerStep == step)
            return true;
        bool quiet = m_impl->followEe(m_impl->eeCycles / kEeCyclesPerStep * kEeCyclesPerStep);
        // Hand the SPU2 output to the host about every 5 ms of emulated time (256 samples).
        if (m_impl->totalCycles - m_impl->lastAudioFlush >= kAudioFlushCycles || m_impl->totalCycles < m_impl->lastAudioFlush)
        {
            m_impl->lastAudioFlush = m_impl->totalCycles;
            m_impl->spu2.flush();
            quiet = false;
        }
        return quiet;
    }

    void IopEmulator::vblankStarted(uint64_t eePeriodCycles, uint64_t eeCyclesAgo) noexcept
    {
        m_impl->vblank.fieldStarted(m_impl->eeCycles - std::min(m_impl->eeCycles, eeCyclesAgo), eePeriodCycles);
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    RpcResult IopEmulator::handleRpcFromIopBuffer(const RpcRequest &request, uint32_t source)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->rpc.handleRpcFromIopBuffer(request, source, *m_impl);
    }

    bool IopEmulator::startRpcFromIopBuffer(const RpcRequest &request, uint32_t source, const CallEndPacket &end)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->rpc.startRpc(request, source, end, *m_impl);
    }

    bool IopEmulator::startModuleIopBuffer(uint32_t address, const void *arguments, uint32_t argumentSize, GuestBuffer receive,
                                           const CallEndPacket &end)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        std::vector<uint8_t> image;
        const bool read = IopModuleLoader::readElfFromIop(m_impl->memory, address, image);
        const auto ended = [impl = m_impl.get(), receive, end](const ModuleLoadResult &loaded)
        {
            const std::array<int32_t, 2> result{loaded.moduleId, loaded.startResult};
            if (receive.size != 0u)
                (void)impl->host.writeGuest(receive.address, result.data(), std::min<uint32_t>(receive.size, sizeof(result)));
            impl->rpc.sendEnd(end);
        };
        if (!read)
        {
            ended({true, -1, -1});
            return true;
        }
        std::ostringstream tag;
        tag << "iop-buffer@0x" << std::hex << address;
        m_impl->startImage(tag.str(), image, arguments, argumentSize, ended);
        return true;
    }

    bool IopEmulator::rpcRunning(uint32_t sid) const noexcept
    {
        return m_impl->rpc.callRunning(sid);
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer);
    }

    bool IopEmulator::receiveSifCommand(const void *packet, size_t size)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->rpc.receiveCommand(packet, size);
    }

    uint32_t IopEmulator::allocateMemoryHigh(uint32_t size, uint32_t alignment)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->memory.allocateHigh(size,alignment);
    }

    ModuleLoadResult IopEmulator::loadModuleIopBuffer(uint32_t address, const void *arguments, uint32_t argumentSize)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        std::vector<uint8_t> image;
        if (!IopModuleLoader::readElfFromIop(m_impl->memory,address,image)) return {true,-1,-1};
        std::ostringstream tag;
        tag << "iop-buffer@0x" << std::hex << address;
        return m_impl->loadImage(tag.str(),image,arguments,argumentSize);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        const uint32_t address = m_impl->memory.allocate(size, alignment);
        if (address == 0u && std::getenv("PS2X_SIF_DMA_TRACE") != nullptr)
        {
            // Diagnostic: the memory map at a failed host-side allocation.
            std::vector<IopMemory::Allocation> blocks = m_impl->memory.allocations();
            std::sort(blocks.begin(), blocks.end(), [](const auto &a, const auto &b) { return a.address < b.address; });
            std::fprintf(stderr, "[iop-heap] allocation of 0x%x failed; modules end at 0x%x, %u blocks, largest free 0x%x:",
                         size, m_impl->moduleCursor, static_cast<unsigned>(blocks.size()), m_impl->memory.maxFreeMemory());
            for (const auto &block : blocks)
                std::fprintf(stderr, " %x+%x", block.address, block.size);
            std::fputc(10, stderr);
        }
        return address;
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return isMemoryRange(address, size) &&
               m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        (void)m_impl->followEe(m_impl->eeCycles);
        return isMemoryRange(address, size) &&
               m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    std::vector<std::string> IopEmulator::threadReport() const
    {
        std::vector<std::string> lines;
        for (const auto &[id, thread] : m_impl->kernel.threads())
        {
            std::ostringstream out;
            out << "iop-thread id=" << id << " entry=0x" << std::hex << thread.entry << " pc=0x" << thread.cpu.pc
                << " ra=0x" << thread.cpu.gpr[31] << " sp=0x" << thread.cpu.gpr[29] << std::dec
                << " state=" << static_cast<int>(thread.state) << " prio=0x" << std::hex << thread.priority
                << " waitId=" << std::dec << thread.waitId << " waitBits=0x" << std::hex << thread.waitBits
                << std::dec << " instructions=" << thread.instructionsRun;
            lines.push_back(out.str());
        }
        return lines;
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

}
