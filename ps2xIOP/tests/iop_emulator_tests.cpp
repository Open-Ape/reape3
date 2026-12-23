#include "ps2x/iop/iop_subsystem.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    using namespace ps2x::iop;

    class TestHost final : public IopHost
    {
    public:
        explicit TestHost(size_t guestBytes = 4096u)
            : guest(guestBytes, 0u)
        {
        }

        bool readGuest(uint32_t address, void *destination, size_t size) const override
        {
            if ((!destination && size != 0u) || address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(destination, guest.data() + address, size);
            return true;
        }

        bool writeGuest(uint32_t address, const void *source, size_t size) override
        {
            if ((!source && size != 0u) || address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memcpy(guest.data() + address, source, size);
            return true;
        }

        bool zeroGuest(uint32_t address, size_t size) override
        {
            if (address > guest.size() || size > guest.size() - address)
                return false;
            if (size != 0u)
                std::memset(guest.data() + address, 0, size);
            return true;
        }

        bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const override
        {
            normalized = address;
            return address <= guest.size();
        }

        uint32_t allocateIopHandle(IopHandleKind) override { return 1u; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0u; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, GuestBuffer, GuestBuffer) override {}
        std::string hostPath(HostPathKind kind) const override
        {
            return kind == HostPathKind::CdRoot ? cdRoot : std::string{};
        }
        std::string translateGuestPath(std::string_view path) const override { return std::string(path); }
        uint64_t openHostFile(std::string_view) override { return 0u; }
        bool hostFileSize(uint64_t, uint64_t &) const override { return false; }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &) override { return false; }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const MemoryCardRequest &) override { return 0; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override { return false; }
        bool sendSifCommand(uint32_t, const void *packet, size_t packetSize) override
        {
            auto &words = sent.emplace_back();
            std::memcpy(words.data(), packet, std::min(packetSize, sizeof(words)));
            return true;
        }
        void log(LogLevel, std::string_view message) override
        {
            logs.emplace_back(message);
            if (dmaCompletionWatchSize != 0u && message.find("sif-dma-completion-test") != std::string_view::npos)
            {
                auto &payload = dmaCompletionObservedPayloads.emplace_back(dmaCompletionWatchSize, 0u);
                dmaCompletionWatchValid &= readGuest(dmaCompletionWatchAddress, payload.data(), payload.size());
            }
        }

        std::vector<uint8_t> guest;
        std::vector<std::string> logs;
        std::vector<CallEndPacket> sent;
        std::string cdRoot;
        uint32_t dmaCompletionWatchAddress = 0u;
        size_t dmaCompletionWatchSize = 0u;
        bool dmaCompletionWatchValid = true;
        std::vector<std::vector<uint8_t>> dmaCompletionObservedPayloads;
    };

#pragma pack(push, 1)
    struct ElfHeader
    {
        uint8_t ident[16];
        uint16_t type;
        uint16_t machine;
        uint32_t version;
        uint32_t entry;
        uint32_t phoff;
        uint32_t shoff;
        uint32_t flags;
        uint16_t ehsize;
        uint16_t phentsize;
        uint16_t phnum;
        uint16_t shentsize;
        uint16_t shnum;
        uint16_t shstrndx;
    };

    struct ProgramHeader
    {
        uint32_t type;
        uint32_t offset;
        uint32_t vaddr;
        uint32_t paddr;
        uint32_t filesz;
        uint32_t memsz;
        uint32_t flags;
        uint32_t align;
    };

    struct SectionHeader
    {
        uint32_t name;
        uint32_t type;
        uint32_t flags;
        uint32_t address;
        uint32_t offset;
        uint32_t size;
        uint32_t link;
        uint32_t info;
        uint32_t alignment;
        uint32_t entrySize;
    };

    struct Relocation
    {
        uint32_t offset;
        uint32_t info;
    };
#pragma pack(pop)

    static_assert(sizeof(ElfHeader) == 52u);
    static_assert(sizeof(ProgramHeader) == 32u);
    static_assert(sizeof(SectionHeader) == 40u);
    static_assert(sizeof(Relocation) == 8u);

    void writeMinimalIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu;
        header.ident[1] = 'E';
        header.ident[2] = 'L';
        header.ident[3] = 'F';
        header.ident[4] = 1u;
        header.ident[5] = 1u;
        header.ident[6] = 1u;
        header.type = 2u;
        header.machine = 8u;
        header.version = 1u;
        header.entry = loadAddress;
        header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader);
        header.phentsize = sizeof(ProgramHeader);
        header.phnum = 1u;

        // Branch is deliberately included so the test checks that its delay slot runs.
        const uint32_t code[] = {
            0x24080001u, // addiu t0, zero, 1
            0x11080002u, // beq   t0, t0, +2
            0x24020007u, // addiu v0, zero, 7   (delay slot)
            0x24020063u, // addiu v0, zero, 99  (must be skipped)
            0x03E00008u, // jr    ra
            0x00000000u, // nop
        };

        ProgramHeader program{};
        program.type = 1u;
        program.offset = codeOffset;
        program.vaddr = loadAddress;
        program.paddr = loadAddress;
        program.filesz = sizeof(code);
        program.memsz = sizeof(code);
        program.flags = 5u;
        program.align = 4u;

        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
    }

    void writeTailExitInitializerIrx(TestHost &host, uint32_t address, uint16_t exitOrdinal)
    {
        writeMinimalIrx(host, address);
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableOffset = 0x20u;
        constexpr uint32_t exitStubAddress = loadAddress + importTableOffset + 20u;
        const uint32_t code[] = {
            0x08000000u | ((exitStubAddress >> 2u) & 0x03FFFFFFu), // j Exit[Delete]Thread, NOT jal: preserve original ra.
            0x00000000u, // nop (delay slot)
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x61626874u, 0x00006573u, // "thbase"
            0x03E00008u, 0x24000000u | exitOrdinal,
            0u, 0u,
        };
        static_assert(sizeof(code) <= importTableOffset);

        ProgramHeader program{};
        std::memcpy(&program, host.guest.data() + address + sizeof(ElfHeader), sizeof(program));
        program.filesz = importTableOffset + sizeof(imports);
        program.memsz = program.filesz;
        std::memset(host.guest.data() + address + codeOffset, 0, program.filesz);
        std::memcpy(host.guest.data() + address + sizeof(ElfHeader), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + importTableOffset, imports, sizeof(imports));
    }

    void writeRpcServerIrx(TestHost &host,
                           uint32_t address,
                           uint32_t sid = 0xF00DCAFEu)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableOffset = 0x60u;
        constexpr uint32_t importStubAddress = loadAddress + importTableOffset + 20u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu;
        header.ident[1] = 'E';
        header.ident[2] = 'L';
        header.ident[3] = 'F';
        header.ident[4] = 1u;
        header.ident[5] = 1u;
        header.ident[6] = 1u;
        header.type = 2u;
        header.machine = 8u;
        header.version = 1u;
        header.entry = loadAddress;
        header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader);
        header.phentsize = sizeof(ProgramHeader);
        header.phnum = 1u;

        const uint32_t code[] = {
            0x27BDFFE0u, // addiu sp, sp, -0x20
            0xAFBF001Cu, // sw    ra, 0x1c(sp)
            0x3C040001u, // lui   a0, 1
            0x34840200u, // ori   a0, a0, 0x200 (server data)
            0x3C050000u | ((sid >> 16u) & 0xFFFFu), // lui a1, SID upper
            0x34A50000u | (sid & 0xFFFFu),          // ori a1, a1, SID lower
            0x3C060001u, // lui   a2, 1
            0x34C60300u, // ori   a2, a2, 0x300 (server function)
            0x3C070001u, // lui   a3, 1
            0x34E70400u, // ori   a3, a3, 0x400 (server buffer)
            0xAFA00010u, // sw    zero, 0x10(sp)
            0xAFA00014u, // sw    zero, 0x14(sp)
            0xAFA00018u, // sw    zero, 0x18(sp)
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), // jal sceSifRegisterRpc
            0x00000000u, // nop
            0x8FBF001Cu, // lw    ra, 0x1c(sp)
            0x00001021u, // addu  v0, zero, zero
            0x27BD0020u, // addiu sp, sp, 0x20
            0x03E00008u, // jr    ra
            0x00000000u, // nop
        };
        const uint32_t importTable[] = {
            0x41E00000u, // IRX import magic
            0x00000000u,
            0x00000101u,
            0x63666973u, // "sifc"
            0x0000646Du, // "md"
            0x03E00008u, // jr ra
            0x24000011u, // addiu zero, zero, 17 (sceSifRegisterRpc)
            0x00000000u,
            0x00000000u,
        };

        ProgramHeader program{};
        program.type = 1u;
        program.offset = codeOffset;
        program.vaddr = loadAddress;
        program.paddr = loadAddress;
        program.filesz = 0xA0u;
        program.memsz = 0x500u;
        program.flags = 7u;
        program.align = 4u;

        std::fill(host.guest.begin() + address, host.guest.end(), 0u);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + importTableOffset,
                    importTable, sizeof(importTable));
    }

    struct BlockingRpcProbe
    {
        uint32_t startEvent = 0u, releaseEvent = 0u, semaphore = 0u, workerId = 0u;
        uint32_t startResult = 0xFFFFFFFFu, registerResult = 0u;
        uint32_t entered = 0u, waitEntered = 0u, waitResult = 0xFFFFFFFFu, eventBits = 0u;
        uint32_t workerRan = 0u, reply = 0u, cachedReply = 0u, completed = 0u;
        uint32_t beforeWaitWorkerRan = 0u, workerSawWait = 0u;
        uint32_t startSignalResult = 0xFFFFFFFFu, workerWaitResult = 0xFFFFFFFFu;
        uint32_t delayResult = 0xFFFFFFFFu, signalResult = 0xFFFFFFFFu;
        uint32_t handlerThreadId = 0u, workerThreadId = 0u;
        uint32_t entryGp = 0u, returnedGp = 0u, workerGp = 0u;
        std::array<uint32_t, 4> argumentsBefore{}, argumentsAfter{};
        uint32_t inputBefore = 0u, inputAfter = 0u;
        uint32_t spBefore = 0u, spAfter = 0u, workerSp = 0u;
        uint32_t lowCanary = 0u, highCanary = 0u;
    };

    constexpr uint32_t blockingRpcSid = 0xB10C0001u;
    constexpr uint32_t blockingRpcGp = 0x13579BDFu;
    constexpr uint32_t blockingRpcProbeAddress = 0x00010A00u;
    constexpr uint32_t blockingRpcBufferAddress = 0x00010980u;

    void writeBlockingRpcIrx(TestHost &host, uint32_t address, bool waitOnEvent,
                             bool releaseWait, uint16_t exitOrdinal = 0u)
    {
        // Reuse the existing flat ELF/RPC fixture layout, replacing only its private segment.
        writeRpcServerIrx(host, address, blockingRpcSid);
        constexpr uint32_t codeOffset = 0x100u, loadAddress = 0x00010000u;
        constexpr uint32_t handlerAddress = loadAddress + 0x200u;
        constexpr uint32_t workerAddress = loadAddress + 0x400u;
        constexpr uint32_t thbaseTable = loadAddress + 0x700u;
        constexpr uint32_t createThreadStub = thbaseTable + 20u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u;
        constexpr uint32_t delayThreadStub = startThreadStub + 8u;
        constexpr uint32_t getThreadIdStub = delayThreadStub + 8u;
        constexpr uint32_t exitThreadStub = getThreadIdStub + 8u;
        constexpr uint32_t eventTable = loadAddress + 0x750u;
        constexpr uint32_t createEventStub = eventTable + 20u;
        constexpr uint32_t setEventStub = createEventStub + 8u;
        constexpr uint32_t waitEventStub = setEventStub + 8u;
        constexpr uint32_t semaphoreTable = loadAddress + 0x790u;
        constexpr uint32_t createSemaphoreStub = semaphoreTable + 20u;
        constexpr uint32_t signalSemaphoreStub = createSemaphoreStub + 8u;
        constexpr uint32_t waitSemaphoreStub = signalSemaphoreStub + 8u;
        constexpr uint32_t sifcmdTable = loadAddress + 0x7D0u;
        constexpr uint32_t registerRpcStub = sifcmdTable + 20u;
        constexpr uint32_t eventDescriptor = loadAddress + 0x800u;
        constexpr uint32_t semaphoreDescriptor = loadAddress + 0x810u;
        constexpr uint32_t workerDescriptor = loadAddress + 0x840u;
        constexpr uint32_t serverData = loadAddress + 0x900u;
        constexpr uint32_t zero = 0u, v0 = 2u, a0 = 4u, a1 = 5u, a2 = 6u, a3 = 7u;
        constexpr uint32_t t0 = 8u, s0 = 16u, s1 = 17u, s2 = 18u, s3 = 19u, s4 = 20u;
        constexpr uint32_t gp = 28u, sp = 29u, ra = 31u;
        const auto imm = [](uint32_t opcode, uint32_t target, uint32_t base, uint32_t value)
        { return (opcode << 26u) | (base << 21u) | (target << 16u) | (value & 0xFFFFu); };
        const auto move = [](uint32_t target, uint32_t source)
        { return (source << 21u) | (target << 11u) | 0x21u; };
        const auto jal = [](uint32_t target)
        { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto swProbe = [&](uint32_t source, size_t offset)
        { return imm(0x2Bu, source, s0, static_cast<uint32_t>(offset)); };
        const auto lwProbe = [&](uint32_t target, size_t offset)
        { return imm(0x23u, target, s0, static_cast<uint32_t>(offset)); };
        const size_t waitIdOffset = waitOnEvent ? offsetof(BlockingRpcProbe, releaseEvent)
                                              : offsetof(BlockingRpcProbe, semaphore);

        const uint32_t entry[] = {
            imm(9u, sp, sp, 0xFFC0u), imm(0x2Bu, ra, sp, 0x3Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, blockingRpcProbeAddress),
            imm(15u, gp, zero, blockingRpcGp >> 16u), imm(13u, gp, gp, blockingRpcGp),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, eventDescriptor),
            jal(createEventStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, startEvent)),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, eventDescriptor),
            jal(createEventStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, releaseEvent)),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, semaphoreDescriptor),
            jal(createSemaphoreStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, semaphore)),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, workerDescriptor),
            jal(createThreadStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, workerId)),
            move(a0, v0), move(a1, zero), jal(startThreadStub), 0u,
            swProbe(v0, offsetof(BlockingRpcProbe, startResult)),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, serverData),
            imm(15u, a1, zero, blockingRpcSid >> 16u), imm(13u, a1, a1, blockingRpcSid),
            imm(15u, a2, zero, 1u), imm(13u, a2, a2, handlerAddress),
            imm(15u, a3, zero, 1u), imm(13u, a3, a3, blockingRpcBufferAddress),
            imm(0x2Bu, zero, sp, 0x10u), imm(0x2Bu, zero, sp, 0x14u), imm(0x2Bu, zero, sp, 0x18u),
            jal(registerRpcStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, registerResult)),
            imm(0x23u, ra, sp, 0x3Cu), 0u, imm(9u, sp, sp, 0x40u),
            0x03E00008u, imm(9u, v0, zero, 2u),
        };
        const uint32_t handler[] = {
            imm(9u, sp, sp, 0xFFC0u), imm(0x2Bu, ra, sp, 0x3Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, blockingRpcProbeAddress),
            move(s1, a0), move(s2, a1), move(s3, a2), move(s4, a3),
            swProbe(a0, offsetof(BlockingRpcProbe, argumentsBefore)),
            swProbe(a1, offsetof(BlockingRpcProbe, argumentsBefore) + 4u),
            swProbe(a2, offsetof(BlockingRpcProbe, argumentsBefore) + 8u),
            swProbe(a3, offsetof(BlockingRpcProbe, argumentsBefore) + 12u),
            swProbe(gp, offsetof(BlockingRpcProbe, entryGp)), swProbe(sp, offsetof(BlockingRpcProbe, spBefore)),
            imm(15u, t0, zero, 0x1122u), imm(13u, t0, t0, 0x3344u), imm(0x2Bu, t0, sp, 0x20u),
            imm(15u, t0, zero, 0x89ABu), imm(13u, t0, t0, 0xCDEFu), imm(0x2Bu, t0, sp, 0x24u),
            imm(0x2Bu, zero, sp, 0x18u),
            imm(0x23u, t0, s2, 0u), 0u, swProbe(t0, offsetof(BlockingRpcProbe, inputBefore)),
            jal(getThreadIdStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, handlerThreadId)),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(BlockingRpcProbe, entered)),
            lwProbe(a0, offsetof(BlockingRpcProbe, startEvent)), 0u, imm(9u, a1, zero, 1u),
            jal(setEventStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, startSignalResult)),
            lwProbe(t0, offsetof(BlockingRpcProbe, workerRan)), 0u,
            swProbe(t0, offsetof(BlockingRpcProbe, beforeWaitWorkerRan)),
            lwProbe(a0, waitIdOffset), 0u, imm(9u, a1, zero, 1u), move(a2, zero),
            imm(9u, a3, sp, 0x18u), imm(9u, v0, zero, 0x6BADu),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(BlockingRpcProbe, waitEntered)),
            // Like the native SIO2 caller, deliberately do not branch around a failed wait.
            jal(waitOnEvent ? waitEventStub : waitSemaphoreStub), 0u,
            swProbe(v0, offsetof(BlockingRpcProbe, waitResult)),
            lwProbe(t0, offsetof(BlockingRpcProbe, reply)), 0u,
            swProbe(t0, offsetof(BlockingRpcProbe, cachedReply)),
            swProbe(s1, offsetof(BlockingRpcProbe, argumentsAfter)),
            swProbe(s2, offsetof(BlockingRpcProbe, argumentsAfter) + 4u),
            swProbe(s3, offsetof(BlockingRpcProbe, argumentsAfter) + 8u),
            swProbe(s4, offsetof(BlockingRpcProbe, argumentsAfter) + 12u),
            swProbe(gp, offsetof(BlockingRpcProbe, returnedGp)), swProbe(sp, offsetof(BlockingRpcProbe, spAfter)),
            imm(0x23u, t0, sp, 0x20u), 0u, swProbe(t0, offsetof(BlockingRpcProbe, lowCanary)),
            imm(0x23u, t0, sp, 0x24u), 0u, swProbe(t0, offsetof(BlockingRpcProbe, highCanary)),
            imm(0x23u, t0, sp, 0x18u), 0u, swProbe(t0, offsetof(BlockingRpcProbe, eventBits)),
            imm(0x23u, t0, s2, 0u), 0u, swProbe(t0, offsetof(BlockingRpcProbe, inputAfter)),
            lwProbe(t0, offsetof(BlockingRpcProbe, reply)), 0u, imm(0x2Bu, t0, s2, 0u),
            lwProbe(t0, offsetof(BlockingRpcProbe, completed)), 0u, imm(9u, t0, t0, 1u),
            swProbe(t0, offsetof(BlockingRpcProbe, completed)),
            move(v0, s2), imm(0x23u, ra, sp, 0x3Cu), 0u, imm(9u, sp, sp, 0x40u), 0x03E00008u, 0u,
        };
        const uint32_t tailExitHandler[] = {
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, blockingRpcProbeAddress),
            swProbe(a0, offsetof(BlockingRpcProbe, argumentsBefore)),
            swProbe(a1, offsetof(BlockingRpcProbe, argumentsBefore) + 4u),
            swProbe(a2, offsetof(BlockingRpcProbe, argumentsBefore) + 8u),
            swProbe(a3, offsetof(BlockingRpcProbe, argumentsBefore) + 12u),
            swProbe(gp, offsetof(BlockingRpcProbe, entryGp)),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(BlockingRpcProbe, entered)),
            0x08000000u | ((exitThreadStub >> 2u) & 0x03FFFFFFu), 0u, // Preserve the original sentinel ra.
        };
        const uint32_t worker[] = {
            imm(9u, sp, sp, 0xFFC0u), imm(0x2Bu, ra, sp, 0x3Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, blockingRpcProbeAddress),
            swProbe(sp, offsetof(BlockingRpcProbe, workerSp)), swProbe(gp, offsetof(BlockingRpcProbe, workerGp)),
            jal(getThreadIdStub), 0u, swProbe(v0, offsetof(BlockingRpcProbe, workerThreadId)),
            lwProbe(a0, offsetof(BlockingRpcProbe, startEvent)), 0u, imm(9u, a1, zero, 1u),
            move(a2, zero), move(a3, zero), jal(waitEventStub), 0u,
            swProbe(v0, offsetof(BlockingRpcProbe, workerWaitResult)),
            imm(15u, s1, zero, 0xAAAAu), imm(13u, s1, s1, 0x5555u), move(s2, zero),
            move(s3, zero), move(s4, zero), imm(0x2Bu, s1, sp, 0x20u), imm(0x2Bu, s1, sp, 0x24u),
            imm(15u, gp, zero, 0xDECAu), imm(13u, gp, gp, 0xFBADu),
            imm(9u, a0, zero, 100u), jal(delayThreadStub), 0u,
            swProbe(v0, offsetof(BlockingRpcProbe, delayResult)),
            lwProbe(t0, offsetof(BlockingRpcProbe, waitEntered)), 0u,
            swProbe(t0, offsetof(BlockingRpcProbe, workerSawWait)),
            imm(9u, t0, zero, 0x41u), swProbe(t0, offsetof(BlockingRpcProbe, reply)),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(BlockingRpcProbe, workerRan)),
            lwProbe(a0, waitIdOffset), 0u, imm(9u, a1, zero, 1u),
            releaseWait ? jal(waitOnEvent ? setEventStub : signalSemaphoreStub) : move(v0, zero), 0u,
            swProbe(v0, offsetof(BlockingRpcProbe, signalResult)),
            imm(0x23u, ra, sp, 0x3Cu), 0u, imm(9u, sp, sp, 0x40u), 0x03E00008u, move(v0, zero),
        };
        const uint32_t thbaseImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x61626874u, 0x00006573u,
            0x03E00008u, 0x24000004u, // CreateThread
            0x03E00008u, 0x24000006u, // StartThread
            0x03E00008u, 0x24000021u, // DelayThread
            0x03E00008u, 0x24000014u, // GetThreadId
            0x03E00008u, 0x24000000u | (exitOrdinal != 0u ? exitOrdinal : 8u),
            0u, 0u,
        };
        const uint32_t eventImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x76656874u, 0x00746E65u,
            0x03E00008u, 0x24000004u, // CreateEventFlag
            0x03E00008u, 0x24000006u, // SetEventFlag
            0x03E00008u, 0x2400000Au, // WaitEventFlag
            0u, 0u,
        };
        const uint32_t semaphoreImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x65736874u, 0x0070616Du, // "thsemap"
            0x03E00008u, 0x24000004u, // CreateSema
            0x03E00008u, 0x24000006u, // SignalSema
            0x03E00008u, 0x24000008u, // WaitSema
            0u, 0u,
        };
        const uint32_t sifcmdImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x63666973u, 0x0000646Du,
            0x03E00008u, 0x24000011u, 0u, 0u,
        };
        const uint32_t eventDescriptorWords[] = {0u, 0u, 0u};
        const uint32_t semaphoreDescriptorWords[] = {0u, 0u, 0u, 1u};
        const uint32_t workerDescriptorWords[] = {0u, 0u, workerAddress, 0x400u, 0x60u};
        const BlockingRpcProbe probe{};
        static_assert(sizeof(entry) <= handlerAddress - loadAddress);
        static_assert(sizeof(handler) <= workerAddress - handlerAddress);
        static_assert(sizeof(worker) <= thbaseTable - workerAddress);
        static_assert(sizeof(thbaseImports) <= eventTable - thbaseTable);
        static_assert(sizeof(eventImports) <= semaphoreTable - eventTable);
        static_assert(sizeof(semaphoreImports) <= sifcmdTable - semaphoreTable);
        static_assert(sizeof(sifcmdImports) <= eventDescriptor - sifcmdTable);
        static_assert(sizeof(probe) <= 0x100u);

        ProgramHeader program{};
        std::memcpy(&program, host.guest.data() + address + sizeof(ElfHeader), sizeof(program));
        program.filesz = 0xB00u; program.memsz = program.filesz;
        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t target, const void *data, size_t size)
        { std::memcpy(segment.data() + target - loadAddress, data, size); };
        put(loadAddress, entry, sizeof(entry));
        if (exitOrdinal != 0u) put(handlerAddress, tailExitHandler, sizeof(tailExitHandler));
        else put(handlerAddress, handler, sizeof(handler));
        put(workerAddress, worker, sizeof(worker));
        put(thbaseTable, thbaseImports, sizeof(thbaseImports));
        put(eventTable, eventImports, sizeof(eventImports));
        put(semaphoreTable, semaphoreImports, sizeof(semaphoreImports));
        put(sifcmdTable, sifcmdImports, sizeof(sifcmdImports));
        put(eventDescriptor, eventDescriptorWords, sizeof(eventDescriptorWords));
        put(semaphoreDescriptor, semaphoreDescriptorWords, sizeof(semaphoreDescriptorWords));
        put(workerDescriptor, workerDescriptorWords, sizeof(workerDescriptorWords));
        put(blockingRpcProbeAddress, &probe, sizeof(probe));
        std::memcpy(host.guest.data() + address + sizeof(ElfHeader), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeRelocatableRpcServerIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t entryAddress = 0x20u;
        constexpr uint32_t importTableAddress = 0x80u;
        constexpr uint32_t importStubAddress = importTableAddress + 20u;
        constexpr uint32_t handlerAddress = 0xC0u;
        constexpr uint32_t gpAddress = 0xD0u;
        constexpr uint32_t iopModFileOffset = 0xE0u;
        constexpr uint32_t relocationFileOffset = 0x200u;
        constexpr uint32_t sectionTableOffset = 0x240u;
        constexpr uint32_t rpcSid = 0xA11CE001u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu;
        header.ident[1] = 'E';
        header.ident[2] = 'L';
        header.ident[3] = 'F';
        header.ident[4] = 1u;
        header.ident[5] = 1u;
        header.ident[6] = 1u;
        header.type = 0xFF80u; // ET_SCE_IOPRELEXEC
        header.machine = 8u;
        header.version = 1u;
        header.entry = entryAddress;
        header.phoff = sizeof(ElfHeader);
        header.shoff = sectionTableOffset;
        header.ehsize = sizeof(ElfHeader);
        header.phentsize = sizeof(ProgramHeader);
        header.phnum = 2u;
        header.shentsize = sizeof(SectionHeader);
        header.shnum = 3u;

        const uint32_t code[] = {
            0x27BDFFE0u, // addiu sp, sp, -0x20
            0xAFBF001Cu, // sw    ra, 0x1c(sp)
            0x00002021u, // addu  a0, zero, zero
            0x3C05A11Cu, // lui   a1, 0xa11c
            0x34A5E001u, // ori   a1, a1, 0xe001
            0x3C060000u, // lui   a2, 0 (HI16 handler address)
            0x24C600C0u, // addiu a2, a2, 0xc0 (LO16 handler address)
            0x00003821u, // addu  a3, zero, zero
            0xAFA00010u, // sw    zero, 0x10(sp)
            0xAFA00014u, // sw    zero, 0x14(sp)
            0xAFA00018u, // sw    zero, 0x18(sp)
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), // jal sceSifRegisterRpc
            0x00000000u, // nop
            0x8FBF001Cu, // lw    ra, 0x1c(sp)
            0x00001021u, // addu  v0, zero, zero
            0x27BD0020u, // addiu sp, sp, 0x20
            0x03E00008u, // jr    ra
            0x00000000u, // nop
        };
        const uint32_t importTable[] = {
            0x41E00000u,
            0x00000000u,
            0x00000101u,
            0x63666973u, // "sifc"
            0x0000646Du, // "md"
            0x03E00008u,
            0x24000011u, // sceSifRegisterRpc
            0x00000000u,
        };
        const uint32_t handler[] = {
            0x03E00008u, // jr ra
            0x03801021u, // addu v0, gp, zero
        };
        constexpr uint32_t gpData = 0x47505250u; // "GPRP"
        const uint32_t iopModuleHeader[] = {
            0u,
            entryAddress,
            gpAddress,
        };

        ProgramHeader iopModule{};
        iopModule.type = 0x70000080u; // PT_SCE_IOPMOD
        iopModule.offset = iopModFileOffset;
        iopModule.filesz = sizeof(iopModuleHeader);
        iopModule.memsz = sizeof(iopModuleHeader);
        iopModule.align = 4u;

        ProgramHeader program{};
        program.type = 1u;
        program.offset = codeOffset;
        program.vaddr = 0u;
        program.paddr = 0u;
        program.filesz = gpAddress + sizeof(gpData);
        program.memsz = 0x500u;
        program.flags = 7u;
        program.align = 4u;

        SectionHeader text{};
        text.type = 1u; // SHT_PROGBITS
        text.flags = 0x6u; // SHF_ALLOC | SHF_EXECINSTR
        text.address = entryAddress;
        text.offset = codeOffset + entryAddress;
        text.size = 0xB0u;
        text.alignment = 4u;

        SectionHeader relocations{};
        relocations.type = 9u; // SHT_REL
        relocations.offset = relocationFileOffset;
        relocations.size = 3u * sizeof(Relocation);
        relocations.info = 1u; // target .text
        relocations.alignment = 4u;
        relocations.entrySize = sizeof(Relocation);

        const Relocation relocationData[] = {
            {entryAddress + 5u * sizeof(uint32_t), 5u},  // symbol 0, R_MIPS_HI16
            {entryAddress + 6u * sizeof(uint32_t), 6u},  // symbol 0, R_MIPS_LO16
            {entryAddress + 11u * sizeof(uint32_t), 4u}, // symbol 0, R_MIPS_26
        };

        std::fill(host.guest.begin() + address, host.guest.end(), 0u);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &iopModule, sizeof(iopModule));
        std::memcpy(host.guest.data() + address + sizeof(header) + sizeof(iopModule), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + iopModFileOffset,
                    iopModuleHeader, sizeof(iopModuleHeader));
        std::memcpy(host.guest.data() + address + codeOffset + entryAddress, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + importTableAddress,
                    importTable, sizeof(importTable));
        std::memcpy(host.guest.data() + address + codeOffset + handlerAddress,
                    handler, sizeof(handler));
        std::memcpy(host.guest.data() + address + codeOffset + gpAddress,
                    &gpData, sizeof(gpData));
        std::memcpy(host.guest.data() + address + relocationFileOffset,
                    relocationData, sizeof(relocationData));
        std::memcpy(host.guest.data() + address + sectionTableOffset + sizeof(SectionHeader),
                    &text, sizeof(text));
        std::memcpy(host.guest.data() + address + sectionTableOffset + 2u * sizeof(SectionHeader),
                    &relocations, sizeof(relocations));
    }

    void writeExportProviderIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t targetAddress = loadAddress + 0x60u;
        constexpr uint32_t exportTableAddress = loadAddress + 0x80u;
        constexpr uint32_t importTableAddress = loadAddress + 0xC0u;
        constexpr uint32_t importStubAddress = importTableAddress + 20u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0xF0u; program.memsz = 0xF0u; program.flags = 7u; program.align = 4u;

        const uint32_t code[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840080u,
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), 0x00000000u,
            0x8FBF001Cu, 0x00001021u,
            0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t target[] = {0x03E00008u, 0x24020042u};
        const uint32_t exportTable[] = {
            0x41C00000u, 0u, 0x00000101u,
            0x6C747374u, 0x00006269u, // "tstlib"
            loadAddress, loadAddress, loadAddress, targetAddress, 0u,
        };
        const uint32_t importTable[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64616F6Cu, 0x65726F63u, // "loadcore"
            0x03E00008u, 0x24000006u, 0u, 0u,
        };

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + 0x60u, target, sizeof(target));
        std::memcpy(host.guest.data() + address + codeOffset + 0x80u, exportTable, sizeof(exportTable));
        std::memcpy(host.guest.data() + address + codeOffset + 0xC0u, importTable, sizeof(importTable));
    }

    void writeExportConsumerIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00011000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x40u;
        constexpr uint32_t importStubAddress = importTableAddress + 20u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x80u; program.memsz = 0x80u; program.flags = 7u; program.align = 4u;

        const uint32_t code[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x0C000000u | ((importStubAddress >> 2u) & 0x03FFFFFFu), 0x00000000u,
            0x8FBF000Cu, 0x27BD0010u,
            0x03E00008u, 0x00000000u,
        };
        const uint32_t importTable[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x6C747374u, 0x00006269u, // "tstlib"
            0x03E00008u, 0x24000003u, 0u, 0u,
        };

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, code, sizeof(code));
        std::memcpy(host.guest.data() + address + codeOffset + 0x40u, importTable, sizeof(importTable));
    }

    // A module with a thread that counts vertical blanks (at 0x10404) and a server that takes as many fields as the number of
    // its function says, like a driver for a memory card.
    constexpr uint32_t slowServerSid = 0x5107C0DEu;
    constexpr uint32_t slowServerBuffer = 0x00010600u;
    constexpr uint32_t secondServerSid = 0x5107C0DFu; // with a queue and a buffer of its own
    void writeSlowServerIrx(TestHost &host, uint32_t address, bool second = false)
    {
        constexpr uint32_t codeOffset = 0x100u, base = 0x00010000u;
        constexpr uint32_t thbase = base + 0x180u, vblank = base + 0x1C0u, sifcmd = base + 0x200u;
        const auto imm = [](uint32_t opcode, uint32_t target, uint32_t from, uint32_t value)
        { return (opcode << 26u) | (from << 21u) | (target << 16u) | (value & 0xFFFFu); };
        const auto move = [](uint32_t target, uint32_t source) { return (source << 21u) | (target << 11u) | 0x21u; };
        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        constexpr uint32_t zero = 0u, v0 = 2u, a0 = 4u, a1 = 5u, a2 = 6u, a3 = 7u, t0 = 8u, t1 = 9u, s0 = 16u, s1 = 17u, sp = 29u, ra = 31u;
        const uint32_t entry[] = {
            imm(9u, sp, sp, 0xFFE0u), imm(0x2Bu, ra, sp, 0x1Cu),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x300u), jal(thbase + 20u), 0u, // CreateThread
            move(a0, v0), move(a1, zero), jal(thbase + 28u), 0u,                     // StartThread
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x500u),
            imm(15u, a1, zero, slowServerSid >> 16u), imm(13u, a1, a1, slowServerSid),
            imm(15u, a2, zero, 1u), imm(13u, a2, a2, 0x140u), imm(15u, a3, zero, 1u), imm(13u, a3, a3, slowServerBuffer),
            imm(0x2Bu, zero, sp, 0x10u), imm(0x2Bu, zero, sp, 0x14u), imm(0x2Bu, a0, sp, 0x18u), // a queue
            jal(sifcmd + 20u), 0u,                                                               // sceSifRegisterRpc
            imm(0x23u, ra, sp, 0x1Cu), 0u, imm(9u, sp, sp, 0x20u), 0x03E00008u, imm(9u, v0, zero, 2u),
        };
        const uint32_t counter[] = {
            jal(vblank + 20u), 0u, imm(15u, t0, zero, 1u), imm(0x23u, t1, t0, 0x404u), 0u, imm(9u, t1, t1, 1u),
            imm(0x2Bu, t1, t0, 0x404u), 0x08000000u | ((base + 0x100u) >> 2u), 0u,
        };
        const uint32_t handler[] = {
            move(s0, a0), move(s1, a1), move(17u + 1u, ra),
            imm(4u, zero, s0, 5u), 0u, jal(vblank + 20u), 0u, imm(4u, zero, zero, 0xFFFBu), imm(9u, s0, s0, 0xFFFFu), // while (s0 != 0) wait, s0--
            imm(15u, t0, zero, 1u), imm(0x23u, t1, t0, 0x404u), 0u, imm(0x2Bu, t1, s1, 4u), // the count when it was through
            move(v0, s1), (18u << 21u) | 8u, 0u,
        };
        const auto table = [](const char *name, std::initializer_list<uint32_t> ordinals)
        {
            std::vector<uint32_t> words{0x41E00000u, 0u, 0x101u, 0u, 0u};
            std::memcpy(words.data() + 3, name, std::min<size_t>(std::strlen(name), 8u));
            for (const uint32_t ordinal : ordinals)
                words.insert(words.end(), {0x03E00008u, 0x24000000u | ordinal});
            words.insert(words.end(), {0u, 0u});
            return words;
        };
        std::array<uint8_t, 0x700u> segment{};
        const auto put = [&segment](uint32_t offset, const void *data, size_t size) { std::memcpy(segment.data() + offset, data, size); };
        static_assert(sizeof(entry) <= 0x100u && sizeof(counter) <= 0x40u && sizeof(handler) <= 0x40u);
        put(0u, entry, sizeof(entry)); put(0x100u, counter, sizeof(counter)); put(0x140u, handler, sizeof(handler));
        if (second)
        {
            const uint32_t registration[] = {
                imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x540u), imm(15u, a1, zero, secondServerSid >> 16u), imm(13u, a1, a1, secondServerSid),
                imm(15u, a2, zero, 1u), imm(13u, a2, a2, 0x140u), imm(15u, a3, zero, 1u), imm(13u, a3, a3, slowServerBuffer + 0x40u),
                imm(0x2Bu, a0, sp, 0x18u), jal(sifcmd + 20u), 0u,
            };
            constexpr size_t tail = 5u; // the way out of the start function
            put(sizeof(entry) - tail * 4u, registration, sizeof(registration));
            put(sizeof(entry) - tail * 4u + sizeof(registration), std::end(entry) - tail, tail * 4u);
        }
        for (const auto &[at, words] : {std::pair{0x180u, table("thbase", {4u, 6u})}, std::pair{0x1C0u, table("vblank", {4u})},
                                        std::pair{0x200u, table("sifcmd", {17u})}})
            put(at, words.data(), words.size() * 4u);
        const uint32_t descriptor[] = {0u, 0u, base + 0x100u, 0x400u, 10u};
        put(0x300u, descriptor, sizeof(descriptor));

        ElfHeader elf{};
        elf.ident[0] = 0x7Fu; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
        elf.ident[4] = 1u; elf.ident[5] = 1u; elf.ident[6] = 1u;
        elf.type = 2u; elf.machine = 8u; elf.version = 1u; elf.entry = base;
        elf.phoff = sizeof(ElfHeader); elf.ehsize = sizeof(ElfHeader); elf.phentsize = sizeof(ProgramHeader); elf.phnum = 1u;
        const ProgramHeader program{1u, codeOffset, base, base, static_cast<uint32_t>(segment.size()), static_cast<uint32_t>(segment.size()), 5u, 4u};
        std::memcpy(host.guest.data() + address, &elf, sizeof(elf));
        std::memcpy(host.guest.data() + address + elf.phoff, &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    // Two threads: one waits for the vertical blank again and again and counts, the other runs once in between.
    // slowStart: the module's start function itself waits for the vertical blank three times.
    void writeVblankSchedulingIrx(TestHost &host, uint32_t address, uint16_t vblankOrdinal = 5u, bool slowStart = false)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t highThreadAddress = loadAddress + 0x100u;
        constexpr uint32_t lowThreadAddress = loadAddress + 0x140u;
        constexpr uint32_t thbaseTableAddress = loadAddress + 0x180u;
        constexpr uint32_t createThreadStub = thbaseTableAddress + 20u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u;
        constexpr uint32_t vblankTableAddress = loadAddress + 0x1C0u;
        constexpr uint32_t waitVblankStub = vblankTableAddress + 20u;
        constexpr uint32_t highThreadDescriptor = loadAddress + 0x300u;
        constexpr uint32_t lowThreadDescriptor = loadAddress + 0x320u;
        constexpr uint32_t lowThreadMarker = loadAddress + 0x400u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x500u; program.memsz = 0x500u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840300u, jal(createThreadStub), 0x00000000u,
            0x00408021u, // move s0, v0
            0x3C040001u, 0x34840320u, jal(createThreadStub), 0x00000000u,
            0x00408821u, // move s1, v0
            0x02002021u, 0x00002821u, jal(startThreadStub), 0x00000000u,
            0x02202021u, 0x00002821u, jal(startThreadStub), 0x00000000u,
            0x8FBF001Cu, 0x00001021u, 0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t slowEntry[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            jal(waitVblankStub), 0x00000000u, jal(waitVblankStub), 0x00000000u, jal(waitVblankStub), 0x00000000u,
            0x8FBF001Cu, 0x00001021u, 0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t highThread[] = {
            jal(waitVblankStub), 0x00000000u,
            0x3C080001u, 0x35080404u, // counter at 0x10404
            0x8D090000u, 0x00000000u, 0x25290001u, 0xAD090000u,
            jump(highThreadAddress), 0x00000000u,
        };
        const uint32_t lowThread[] = {
            0x3C080001u, 0x35080400u,
            0x24090001u, 0xAD090000u,
            0x03E00008u, 0x00000000u,
        };
        const uint32_t thbaseImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x61626874u, 0x00006573u, // "thbase"
            0x03E00008u, 0x24000004u, // CreateThread
            0x03E00008u, 0x24000006u, // StartThread
            0u, 0u,
        };
        const uint32_t vblankImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x616C6276u, 0x00006B6Eu, // "vblank"
            0x03E00008u, 0x24000000u | vblankOrdinal,
            0u, 0u,
        };
        const uint32_t highDescriptor[] = {0u, 0u, highThreadAddress, 0x400u, 10u};
        const uint32_t lowDescriptor[] = {0u, 0u, lowThreadAddress, 0x400u, 20u};

        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t offset, const void *data, size_t size)
        {
            std::memcpy(segment.data() + offset, data, size);
        };
        if (slowStart)
            put(0u, slowEntry, sizeof(slowEntry));
        else
            put(0u, entry, sizeof(entry));
        put(0x100u, highThread, sizeof(highThread));
        put(0x140u, lowThread, sizeof(lowThread));
        put(0x180u, thbaseImports, sizeof(thbaseImports));
        put(0x1C0u, vblankImports, sizeof(vblankImports));
        put(0x300u, highDescriptor, sizeof(highDescriptor));
        put(0x320u, lowDescriptor, sizeof(lowDescriptor));

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    struct InitializerWaitProbe
    {
        uint32_t reply = 0u;
        uint32_t cachedId = 0u;
        uint32_t eventId = 0u;
        uint32_t workerId = 0u;
        uint32_t startResult = 0xFFFFFFFFu;
        uint32_t waitEntered = 0u;
        uint32_t waitResult = 0xFFFFFFFFu;
        uint32_t eventBits = 0u;
        uint32_t savedS1 = 0u;
        uint32_t savedS2 = 0u;
        uint32_t spBefore = 0u;
        uint32_t spAfter = 0u;
        uint32_t savedSp = 0u;
        uint32_t savedGp = 0u;
        uint32_t lowCanary = 0u;
        uint32_t highCanary = 0u;
        uint32_t completed = 0u;
        uint32_t workerRan = 0u;
        uint32_t delayResult = 0xFFFFFFFFu;
        uint32_t signalResult = 0xFFFFFFFFu;
        uint32_t workerSp = 0u;
        uint32_t argc = 0u;
        uint32_t argumentBefore = 0u;
        uint32_t argumentAfter = 0u;
        uint32_t workerGp = 0u;
        uint32_t argumentPointer = 0u;
        uint32_t stackPointer = 0u;
        uint32_t workerArgumentPointer = 0u;
        uint32_t workerStackPointer = 0u;
        uint32_t workerArgument = 0u;
        uint32_t workerStackBefore = 0u;
        uint32_t workerStackAfter = 0u;
        uint32_t pointerAccessDone = 0u;
    };

    constexpr uint32_t initializerWaitProbeAddress = 0x00010700u;

    void writeInitializerWaitIrx(TestHost &host, uint32_t address,
                                uint32_t delayMicroseconds, bool signalEvent,
                                bool writeRetainedStack = false)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t workerAddress = loadAddress + 0x300u;
        constexpr uint32_t thbaseTableAddress = loadAddress + 0x400u;
        constexpr uint32_t createThreadStub = thbaseTableAddress + 20u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u;
        constexpr uint32_t delayThreadStub = startThreadStub + 8u;
        constexpr uint32_t eventTableAddress = loadAddress + 0x440u;
        constexpr uint32_t createEventStub = eventTableAddress + 20u;
        constexpr uint32_t setEventStub = createEventStub + 8u;
        constexpr uint32_t waitEventStub = setEventStub + 8u;
        constexpr uint32_t eventDescriptorAddress = loadAddress + 0x600u;
        constexpr uint32_t workerDescriptorAddress = loadAddress + 0x620u;
        constexpr uint32_t zero = 0u, v0 = 2u, a0 = 4u, a1 = 5u, a2 = 6u, a3 = 7u;
        constexpr uint32_t t0 = 8u, s0 = 16u, s1 = 17u, s2 = 18u, s3 = 19u;
        constexpr uint32_t s4 = 20u, s5 = 21u, s6 = 22u, gp = 28u, sp = 29u, ra = 31u;
        const auto imm = [](uint32_t opcode, uint32_t target, uint32_t base, uint32_t value)
        { return (opcode << 26u) | (base << 21u) | (target << 16u) | (value & 0xFFFFu); };
        const auto move = [](uint32_t target, uint32_t source)
        { return (source << 21u) | (target << 11u) | 0x21u; }; // addu target, source, zero
        const auto jal = [](uint32_t target)
        { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto swProbe = [&](uint32_t source, size_t offset)
        { return imm(0x2Bu, source, s0, static_cast<uint32_t>(offset)); };

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x800u; program.memsz = 0x800u; program.flags = 7u; program.align = 4u;

        const uint32_t entry[] = {
            imm(9u, sp, sp, 0xFFC0u), imm(0x2Bu, ra, sp, 0x3Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, 0x700u),
            swProbe(a0, offsetof(InitializerWaitProbe, argc)), move(s5, a1),
            swProbe(s5, offsetof(InitializerWaitProbe, argumentPointer)),
            imm(9u, t0, sp, 0x20u), swProbe(t0, offsetof(InitializerWaitProbe, stackPointer)),
            imm(0x23u, t0, s5, 0u), 0u,
            swProbe(t0, offsetof(InitializerWaitProbe, argumentBefore)),
            imm(15u, s1, zero, 0x1357u), imm(13u, s1, s1, 0x9BDFu),
            imm(15u, s2, zero, 0x2468u), imm(13u, s2, s2, 0xACE0u),
            move(s3, sp), move(gp, s0), swProbe(sp, offsetof(InitializerWaitProbe, spBefore)),
            imm(15u, t0, zero, 0x1122u), imm(13u, t0, t0, 0x3344u), imm(0x2Bu, t0, sp, 0x20u),
            imm(15u, t0, zero, 0x89ABu), imm(13u, t0, t0, 0xCDEFu), imm(0x2Bu, t0, sp, 0x24u),
            imm(0x2Bu, zero, sp, 0x18u),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, eventDescriptorAddress & 0xFFFFu),
            jal(createEventStub), 0u, move(s4, v0), swProbe(v0, offsetof(InitializerWaitProbe, eventId)),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, workerDescriptorAddress & 0xFFFFu),
            jal(createThreadStub), 0u, swProbe(v0, offsetof(InitializerWaitProbe, workerId)),
            move(a0, v0), move(a1, s4), jal(startThreadStub), 0u,
            swProbe(v0, offsetof(InitializerWaitProbe, startResult)),
            move(a0, s4), imm(9u, a1, zero, 1u), move(a2, zero), imm(9u, a3, sp, 0x18u),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(InitializerWaitProbe, waitEntered)),
            jal(waitEventStub), 0u,
            swProbe(v0, offsetof(InitializerWaitProbe, waitResult)),
            imm(0x23u, t0, s0, offsetof(InitializerWaitProbe, reply)), 0u,
            swProbe(t0, offsetof(InitializerWaitProbe, cachedId)), // Must not execute before the worker signals.
            imm(0x23u, t0, sp, 0x18u), 0u, swProbe(t0, offsetof(InitializerWaitProbe, eventBits)),
            swProbe(s1, offsetof(InitializerWaitProbe, savedS1)), swProbe(s2, offsetof(InitializerWaitProbe, savedS2)),
            swProbe(sp, offsetof(InitializerWaitProbe, spAfter)), swProbe(s3, offsetof(InitializerWaitProbe, savedSp)),
            swProbe(gp, offsetof(InitializerWaitProbe, savedGp)),
            imm(0x23u, t0, sp, 0x20u), 0u, swProbe(t0, offsetof(InitializerWaitProbe, lowCanary)),
            imm(0x23u, t0, sp, 0x24u), 0u, swProbe(t0, offsetof(InitializerWaitProbe, highCanary)),
            imm(0x23u, t0, s5, 0u), 0u, swProbe(t0, offsetof(InitializerWaitProbe, argumentAfter)),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(InitializerWaitProbe, completed)),
            imm(0x23u, ra, sp, 0x3Cu), 0u, imm(9u, sp, sp, 0x40u),
            0x03E00008u, imm(9u, v0, zero, 2u), // Return 2 only after resuming.
        };
        const uint32_t worker[] = {
            imm(9u, sp, sp, 0xFFC0u), imm(0x2Bu, ra, sp, 0x3Cu), move(s4, a0),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, 0x700u),
            swProbe(sp, offsetof(InitializerWaitProbe, workerSp)), swProbe(gp, offsetof(InitializerWaitProbe, workerGp)),
            // Retain the initializer's pointers in this worker's CPU before DelayThread.
            imm(0x23u, s5, s0, offsetof(InitializerWaitProbe, argumentPointer)), 0u,
            imm(0x23u, s6, s0, offsetof(InitializerWaitProbe, stackPointer)), 0u,
            swProbe(s5, offsetof(InitializerWaitProbe, workerArgumentPointer)),
            swProbe(s6, offsetof(InitializerWaitProbe, workerStackPointer)),
            // Deliberately different registers and same-offset stack contents expose context/stack aliasing.
            imm(15u, s1, zero, 0xAAAAu), imm(13u, s1, s1, 0x5555u),
            imm(15u, s2, zero, 0x5555u), imm(13u, s2, s2, 0xAAAAu),
            move(s3, zero), imm(15u, gp, zero, 0xDECAu), imm(13u, gp, gp, 0xFBADu),
            imm(0x2Bu, s1, sp, 0x20u), imm(0x2Bu, s2, sp, 0x24u),
            imm(15u, a0, zero, delayMicroseconds >> 16u), imm(13u, a0, a0, delayMicroseconds),
            delayMicroseconds != 0u ? jal(delayThreadStub) : imm(9u, v0, zero, 0u), 0u,
            swProbe(v0, offsetof(InitializerWaitProbe, delayResult)),
            imm(0x23u, t0, s5, 0u), 0u, swProbe(t0, offsetof(InitializerWaitProbe, workerArgument)),
            imm(0x23u, t0, s6, 0u), 0u, swProbe(t0, offsetof(InitializerWaitProbe, workerStackBefore)),
            imm(15u, t0, zero, 0x51ACu), imm(13u, t0, t0, 0xFEEDu),
            writeRetainedStack ? imm(0x2Bu, t0, s6, 0u) : 0u,
            imm(0x23u, t0, s6, 0u), 0u, swProbe(t0, offsetof(InitializerWaitProbe, workerStackAfter)),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(InitializerWaitProbe, pointerAccessDone)),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(InitializerWaitProbe, workerRan)),
            imm(9u, t0, zero, 0x41u), swProbe(t0, offsetof(InitializerWaitProbe, reply)),
            move(a0, s4), imm(9u, a1, zero, 1u),
            signalEvent ? jal(setEventStub) : imm(9u, v0, zero, 0u), 0u,
            swProbe(v0, offsetof(InitializerWaitProbe, signalResult)),
            imm(0x23u, ra, sp, 0x3Cu), 0u, imm(9u, sp, sp, 0x40u),
            0x03E00008u, move(v0, zero),
        };
        const uint32_t thbaseImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x61626874u, 0x00006573u, // "thbase"
            0x03E00008u, 0x24000004u, // CreateThread
            0x03E00008u, 0x24000006u, // StartThread
            0x03E00008u, 0x24000021u, // DelayThread
            0u, 0u,
        };
        const uint32_t eventImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x76656874u, 0x00746E65u, // "thevent"
            0x03E00008u, 0x24000004u, // CreateEventFlag
            0x03E00008u, 0x24000006u, // SetEventFlag
            0x03E00008u, 0x2400000Au, // WaitEventFlag
            0u, 0u,
        };
        const uint32_t eventDescriptor[] = {0u, 0u, 0u};
        const uint32_t workerDescriptor[] = {0u, 0u, workerAddress, 0x400u, 20u};
        const InitializerWaitProbe probe{};
        static_assert(sizeof(entry) <= 0x300u);
        static_assert(sizeof(worker) <= 0x100u);
        static_assert(sizeof(probe) <= 0x100u);

        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t target, const void *data, size_t size)
        { std::memcpy(segment.data() + target - loadAddress, data, size); };
        put(loadAddress, entry, sizeof(entry));
        put(workerAddress, worker, sizeof(worker));
        put(thbaseTableAddress, thbaseImports, sizeof(thbaseImports));
        put(eventTableAddress, eventImports, sizeof(eventImports));
        put(eventDescriptorAddress, eventDescriptor, sizeof(eventDescriptor));
        put(workerDescriptorAddress, workerDescriptor, sizeof(workerDescriptor));
        put(initializerWaitProbeAddress, &probe, sizeof(probe));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeSifDmaIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t setDmaStub = importTableAddress + 20u;
        constexpr uint32_t dmaStatStub = setDmaStub + 8u;
        constexpr uint32_t descriptorAddress = loadAddress + 0x180u;
        constexpr uint32_t payloadAddress = loadAddress + 0x1A0u;
        constexpr uint32_t eeDestination = 0xC00u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x200u; program.memsz = 0x200u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x3C040001u, 0x34840180u, 0x24050001u,
            jal(setDmaStub), 0x00000000u,
            0x00402021u, // move a0, v0
            jal(dmaStatStub), 0x00000000u,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x6D666973u, 0x00006E61u, // "sifman"
            0x03E00008u, 0x24000007u, // sceSifSetDma
            0x03E00008u, 0x24000008u, // sceSifDmaStat
            0u, 0u,
        };
        const uint32_t descriptor[] = {
            payloadAddress, eeDestination, sizeof(uint32_t), 0u,
        };
        constexpr uint32_t payload = 0x53494621u; // "SIF!"

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memcpy(segment.data() + 0x180u, descriptor, sizeof(descriptor));
        std::memcpy(segment.data() + 0x1A0u, &payload, sizeof(payload));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    enum class SifDmaCompletionCase { Callback, NullCallback, InvalidSource, InvalidDestination };

    struct SifDmaCompletionProbe
    {
        uint32_t eventId = 0u;
        uint32_t workerId = 0u;
        uint32_t workerStartResult = 0xFFFFFFFFu;
        uint32_t dmaId = 0xFFFFFFFFu;
        uint32_t waitEntered = 0u;
        uint32_t waitResult = 0xFFFFFFFFu;
        uint32_t eventBits = 0u;
        uint32_t callbackCount = 0u;
        uint32_t callbackUserdata = 0u;
        uint32_t callbackCookie = 0u;
        uint32_t callbackGp = 0u;
        uint32_t callbackSignalResult = 0xFFFFFFFFu;
        uint32_t callbackSawWait = 0u;
        uint32_t callbackSp = 0u;
        uint32_t submitGpAfter = 0u;
        uint32_t submitT1After = 0u;
        uint32_t initializerCompleted = 0u;
    };

    constexpr uint32_t sifDmaCompletionProbeAddress = 0x00010580u;
    constexpr uint32_t sifDmaCompletionUserdata = 0x00010780u;
    constexpr uint32_t sifDmaCompletionCookie = 0xDECAFBADu;
    constexpr uint32_t sifDmaCompletionGp = 0x13572468u;
    constexpr uint32_t sifDmaCompletionT1 = 0x789ABCDEu;
    constexpr uint32_t sifDmaCompletionEeDestination = 0x1000u;

    std::array<uint8_t, 128> sifDmaCompletionPayload()
    {
        std::array<uint8_t, 128> payload{};
        for (size_t i = 0u; i < payload.size(); ++i)
            payload[i] = static_cast<uint8_t>((i * 29u) ^ 0xA5u);
        payload[0x1Cu] = 0xFFu;
        payload[0x1Du] = 0xBFu; // A pressed in a DBC-sized record, not an EE/IOP address alias.
        return payload;
    }

    void writeSifDmaCompletionIrx(TestHost &host, uint32_t address,
                                SifDmaCompletionCase scenario, bool submitFromWorker)
    {
        constexpr uint32_t codeOffset = 0x100u, loadAddress = 0x00010000u;
        constexpr uint32_t workerAddress = loadAddress + 0x200u;
        constexpr uint32_t callbackAddress = loadAddress + 0x300u;
        constexpr uint32_t sifmanTable = loadAddress + 0x400u, setDmaIntrStub = sifmanTable + 20u;
        constexpr uint32_t eventTable = loadAddress + 0x440u, createEventStub = eventTable + 20u;
        constexpr uint32_t setEventStub = createEventStub + 8u, waitEventStub = setEventStub + 8u;
        constexpr uint32_t pollEventStub = waitEventStub + 8u;
        constexpr uint32_t threadTable = loadAddress + 0x480u, createThreadStub = threadTable + 20u;
        constexpr uint32_t startThreadStub = createThreadStub + 8u, delayThreadStub = startThreadStub + 8u;
        constexpr uint32_t sysmemTable = loadAddress + 0x4C0u, kprintfStub = sysmemTable + 20u;
        constexpr uint32_t eventDescriptor = loadAddress + 0x500u, workerDescriptor = loadAddress + 0x520u;
        constexpr uint32_t dmaDescriptor = loadAddress + 0x600u, payloadAddress = loadAddress + 0x640u;
        constexpr uint32_t callbackMessage = loadAddress + 0x7C0u;
        constexpr uint32_t zero = 0u, v0 = 2u, a0 = 4u, a1 = 5u, a2 = 6u, a3 = 7u;
        constexpr uint32_t t0 = 8u, t1 = 9u, s0 = 16u, gp = 28u, sp = 29u, ra = 31u;
        const auto imm = [](uint32_t opcode, uint32_t target, uint32_t base, uint32_t value)
        { return (opcode << 26u) | (base << 21u) | (target << 16u) | (value & 0xFFFFu); };
        const auto move = [](uint32_t target, uint32_t source)
        { return (source << 21u) | (target << 11u) | 0x21u; };
        const auto jal = [](uint32_t target)
        { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto swProbe = [&](uint32_t source, size_t offset)
        { return imm(0x2Bu, source, s0, static_cast<uint32_t>(offset)); };
        const bool invalid = scenario == SifDmaCompletionCase::InvalidSource ||
                             scenario == SifDmaCompletionCase::InvalidDestination;
        const uint32_t descriptorCount = invalid ? 2u : 1u;
        const uint32_t completion = scenario == SifDmaCompletionCase::NullCallback ? 0u : callbackAddress;

        const uint32_t entryPrefix[] = {
            imm(9u, sp, sp, 0xFFD0u), imm(0x2Bu, ra, sp, 0x2Cu), imm(0x2Bu, zero, sp, 0x18u),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, 0x580u),
            imm(15u, gp, zero, sifDmaCompletionGp >> 16u), imm(13u, gp, gp, sifDmaCompletionGp),
            imm(15u, t1, zero, sifDmaCompletionT1 >> 16u), imm(13u, t1, t1, sifDmaCompletionT1),
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x500u),
            jal(createEventStub), 0u, swProbe(v0, offsetof(SifDmaCompletionProbe, eventId)),
        };
        const uint32_t directSubmit[] = {
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x600u), imm(9u, a1, zero, descriptorCount),
            imm(15u, a2, zero, completion >> 16u), imm(13u, a2, a2, completion),
            imm(15u, a3, zero, 1u), imm(13u, a3, a3, 0x780u),
            jal(setDmaIntrStub), 0u, swProbe(v0, offsetof(SifDmaCompletionProbe, dmaId)),
            swProbe(gp, offsetof(SifDmaCompletionProbe, submitGpAfter)),
            swProbe(t1, offsetof(SifDmaCompletionProbe, submitT1After)),
        };
        const uint32_t startWorker[] = {
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x520u), jal(createThreadStub), 0u,
            swProbe(v0, offsetof(SifDmaCompletionProbe, workerId)), move(a0, v0), move(a1, zero),
            jal(startThreadStub), 0u, swProbe(v0, offsetof(SifDmaCompletionProbe, workerStartResult)),
        };
        const uint32_t waitForCompletion[] = {
            imm(0x23u, a0, s0, offsetof(SifDmaCompletionProbe, eventId)), 0u,
            imm(9u, a1, zero, 1u), imm(9u, a2, zero, 0x10u), imm(9u, a3, sp, 0x18u),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(SifDmaCompletionProbe, waitEntered)),
            jal(waitEventStub), 0u, swProbe(v0, offsetof(SifDmaCompletionProbe, waitResult)),
            // Allow a lower-priority submitting worker to finish storing its result after the wakeup.
            imm(9u, a0, zero, 10u), jal(delayThreadStub), 0u,
        };
        const uint32_t expectNoCompletion[] = {
            // Give an erroneously queued completion time to run; do not block on expected failures/null callback.
            imm(9u, a0, zero, 100u), jal(delayThreadStub), 0u,
            imm(0x23u, a0, s0, offsetof(SifDmaCompletionProbe, eventId)), 0u,
            imm(9u, a1, zero, 1u), move(a2, zero), imm(9u, a3, sp, 0x18u),
            jal(pollEventStub), 0u, swProbe(v0, offsetof(SifDmaCompletionProbe, waitResult)),
        };
        const uint32_t entryEpilogue[] = {
            imm(0x23u, t0, sp, 0x18u), 0u, swProbe(t0, offsetof(SifDmaCompletionProbe, eventBits)),
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(SifDmaCompletionProbe, initializerCompleted)),
            imm(0x23u, ra, sp, 0x2Cu), 0u, imm(9u, sp, sp, 0x30u), 0x03E00008u, imm(9u, v0, zero, 2u),
        };
        const uint32_t workerPrefix[] = {
            imm(9u, sp, sp, 0xFFE0u), imm(0x2Bu, ra, sp, 0x1Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, 0x580u),
            imm(15u, gp, zero, sifDmaCompletionGp >> 16u), imm(13u, gp, gp, sifDmaCompletionGp),
            imm(15u, t1, zero, sifDmaCompletionT1 >> 16u), imm(13u, t1, t1, sifDmaCompletionT1),
            imm(9u, a0, zero, 100u), jal(delayThreadStub), 0u,
        };
        const uint32_t workerEpilogue[] = {
            imm(0x23u, ra, sp, 0x1Cu), 0u, imm(9u, sp, sp, 0x20u), 0x03E00008u, move(v0, zero),
        };
        const uint32_t callback[] = {
            imm(9u, sp, sp, 0xFFE0u), imm(0x2Bu, ra, sp, 0x1Cu), imm(0x2Bu, s0, sp, 0x18u),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, 0x580u),
            swProbe(a0, offsetof(SifDmaCompletionProbe, callbackUserdata)),
            swProbe(gp, offsetof(SifDmaCompletionProbe, callbackGp)), swProbe(sp, offsetof(SifDmaCompletionProbe, callbackSp)),
            imm(0x23u, t0, a0, 0u), 0u, swProbe(t0, offsetof(SifDmaCompletionProbe, callbackCookie)),
            imm(0x23u, t0, s0, offsetof(SifDmaCompletionProbe, callbackCount)), 0u,
            imm(9u, t0, t0, 1u), swProbe(t0, offsetof(SifDmaCompletionProbe, callbackCount)),
            imm(0x23u, t0, s0, offsetof(SifDmaCompletionProbe, waitEntered)), 0u,
            swProbe(t0, offsetof(SifDmaCompletionProbe, callbackSawWait)),
            imm(9u, t1, zero, 0x2468u), // Asynchronous callback must not overwrite the submitting CPU's t1.
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x7C0u), jal(kprintfStub), 0u,
            imm(0x23u, a0, s0, offsetof(SifDmaCompletionProbe, eventId)), 0u,
            imm(9u, a1, zero, 1u), jal(setEventStub), 0u,
            swProbe(v0, offsetof(SifDmaCompletionProbe, callbackSignalResult)),
            imm(0x23u, ra, sp, 0x1Cu), 0u, imm(0x23u, s0, sp, 0x18u), 0u,
            imm(9u, sp, sp, 0x20u), 0x03E00008u, imm(9u, v0, zero, 0x6BADu), // Not the DMA id.
        };
        static_assert(sizeof(entryPrefix) + std::max(sizeof(directSubmit), sizeof(startWorker)) +
                      std::max(sizeof(waitForCompletion), sizeof(expectNoCompletion)) + sizeof(entryEpilogue) <= 0x200u);
        static_assert(sizeof(workerPrefix) + sizeof(directSubmit) + sizeof(workerEpilogue) <= 0x100u);
        static_assert(sizeof(callback) <= 0x100u);
        static_assert(sizeof(SifDmaCompletionProbe) <= 0x80u);

        const uint32_t sifmanImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x6D666973u, 0x00006E61u, // "sifman"
            0x03E00008u, 0x24000020u, 0u, 0u, // sceSifSetDmaIntr, ordinal 32 (not 7).
        };
        const uint32_t eventImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x76656874u, 0x00746E65u,
            0x03E00008u, 0x24000004u, 0x03E00008u, 0x24000006u,
            0x03E00008u, 0x2400000Au, 0x03E00008u, 0x2400000Bu, 0u, 0u,
        };
        const uint32_t threadImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x61626874u, 0x00006573u,
            0x03E00008u, 0x24000004u, 0x03E00008u, 0x24000006u,
            0x03E00008u, 0x24000021u, 0u, 0u,
        };
        const uint32_t sysmemImports[] = {
            0x41E00000u, 0u, 0x00000102u, 0x6D737973u, 0x00006D65u,
            0x03E00008u, 0x2400000Eu, 0u, 0u, // Kprintf observes EE contents at callback execution time.
        };
        const uint32_t eventData[] = {0u, 0u, 0u};
        const uint32_t workerData[] = {0u, 0u, workerAddress, 0x400u, 40u};
        const auto payload = sifDmaCompletionPayload();
        const uint32_t descriptors[] = {
            payloadAddress, sifDmaCompletionEeDestination, sizeof(payload), 0u,
            // Start the 128-byte transfer in the last 64 bytes of the 2 MiB IOP RAM.
            scenario == SifDmaCompletionCase::InvalidSource ? 0x001FFFC0u : payloadAddress,
            scenario == SifDmaCompletionCase::InvalidDestination
                ? static_cast<uint32_t>(host.guest.size()) - 64u : sifDmaCompletionEeDestination + 0x100u,
            sizeof(payload), 0u,
        };
        const SifDmaCompletionProbe probe{};
        constexpr char message[] = "sif-dma-completion-test\n";
        std::vector<uint8_t> segment(0x800u, 0u);
        const auto put = [&](uint32_t target, const void *data, size_t size)
        { std::memcpy(segment.data() + target - loadAddress, data, size); };
        uint32_t entryCursor = loadAddress;
        const auto appendEntry = [&](const void *data, size_t size)
        { put(entryCursor, data, size); entryCursor += static_cast<uint32_t>(size); };
        appendEntry(entryPrefix, sizeof(entryPrefix));
        if (submitFromWorker) appendEntry(startWorker, sizeof(startWorker));
        else appendEntry(directSubmit, sizeof(directSubmit));
        if (scenario == SifDmaCompletionCase::Callback) appendEntry(waitForCompletion, sizeof(waitForCompletion));
        else appendEntry(expectNoCompletion, sizeof(expectNoCompletion));
        appendEntry(entryEpilogue, sizeof(entryEpilogue));
        put(workerAddress, workerPrefix, sizeof(workerPrefix));
        put(workerAddress + sizeof(workerPrefix), directSubmit, sizeof(directSubmit));
        put(workerAddress + sizeof(workerPrefix) + sizeof(directSubmit), workerEpilogue, sizeof(workerEpilogue));
        put(callbackAddress, callback, sizeof(callback));
        put(sifmanTable, sifmanImports, sizeof(sifmanImports));
        put(eventTable, eventImports, sizeof(eventImports));
        put(threadTable, threadImports, sizeof(threadImports));
        put(sysmemTable, sysmemImports, sizeof(sysmemImports));
        put(eventDescriptor, eventData, sizeof(eventData));
        put(workerDescriptor, workerData, sizeof(workerData));
        put(sifDmaCompletionProbeAddress, &probe, sizeof(probe));
        put(dmaDescriptor, descriptors, sizeof(descriptors));
        put(payloadAddress, payload.data(), payload.size());
        put(sifDmaCompletionUserdata, &sifDmaCompletionCookie, sizeof(sifDmaCompletionCookie));
        put(callbackMessage, message, sizeof(message));

        writeMinimalIrx(host, address);
        ProgramHeader program{};
        std::memcpy(&program, host.guest.data() + address + sizeof(ElfHeader), sizeof(program));
        program.filesz = program.memsz = static_cast<uint32_t>(segment.size());
        program.flags = 7u;
        std::memcpy(host.guest.data() + address + sizeof(ElfHeader), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    enum class SifDmaLifecycleCase { InterruptMask, NestedCompletion };

    struct SifDmaLifecycleProbe
    {
        uint32_t dmaIdA = 0xFFFFFFFFu;
        uint32_t dmaIdB = 0xFFFFFFFFu;
        uint32_t savedMask = 0xFFFFFFFFu;
        uint32_t suspendResult = 0xFFFFFFFFu;
        uint32_t resumeResult = 0xFFFFFFFFu;
        uint32_t callbackCountA = 0u;
        uint32_t callbackCountB = 0u;
        uint32_t callbackArgumentA = 0u;
        uint32_t callbackArgumentB = 0u;
        uint32_t callbackGpA = 0u;
        uint32_t callbackGpB = 0u;
        uint32_t stage = 0u;
        uint32_t callbackStage = 0u;
        uint32_t beforeResumeFirst = 0xFFFFFFFFu;
        uint32_t beforeResumeLast = 0xFFFFFFFFu;
        uint32_t afterResume = 0xFFFFFFFFu;
        uint32_t callbackACompleted = 0u;
        uint32_t initializerCompleted = 0u;
    };

    constexpr uint32_t sifDmaLifecycleProbeAddress = 0x00010800u;
    constexpr uint32_t sifDmaLifecycleUserdataB = 0xB16B00B5u;
    constexpr uint32_t sifDmaResumeProbeAddress = 0x000120C0u;

    void writeSifDmaLifecycleIrx(TestHost &host, uint32_t address, SifDmaLifecycleCase scenario)
    {
        // Reuse only the existing ELF/import/descriptor data; all executed entry/callback code below is new.
        writeSifDmaCompletionIrx(host, address, SifDmaCompletionCase::Callback, false);
        constexpr uint32_t codeOffset = 0x100u, loadAddress = 0x00010000u;
        constexpr uint32_t callbackA = loadAddress + 0x300u, callbackB = loadAddress + 0x700u;
        constexpr uint32_t setDmaIntrStub = loadAddress + 0x414u, delayThreadStub = loadAddress + 0x4A4u;
        constexpr uint32_t intrmanTable = loadAddress + 0x540u;
        constexpr uint32_t suspendIntrStub = intrmanTable + 20u, resumeIntrStub = suspendIntrStub + 8u;
        constexpr uint32_t zero = 0u, v0 = 2u, a0 = 4u, a1 = 5u, a2 = 6u, a3 = 7u;
        constexpr uint32_t t0 = 8u, t1 = 9u, s0 = 16u, gp = 28u, sp = 29u, ra = 31u;
        const auto imm = [](uint32_t opcode, uint32_t target, uint32_t base, uint32_t value)
        { return (opcode << 26u) | (base << 21u) | (target << 16u) | (value & 0xFFFFu); };
        const auto jal = [](uint32_t target)
        { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto swProbe = [&](uint32_t source, size_t offset)
        { return imm(0x2Bu, source, s0, static_cast<uint32_t>(offset)); };
        const uint32_t prefix[] = {
            imm(9u, sp, sp, 0xFFD0u), imm(0x2Bu, ra, sp, 0x2Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, 0x800u),
            imm(15u, gp, zero, sifDmaCompletionGp >> 16u), imm(13u, gp, gp, sifDmaCompletionGp),
        };
        const uint32_t suspend[] = {
            imm(9u, a0, sp, 0x18u), jal(suspendIntrStub), 0u,
            swProbe(v0, offsetof(SifDmaLifecycleProbe, suspendResult)),
            imm(0x23u, t0, sp, 0x18u), 0u, swProbe(t0, offsetof(SifDmaLifecycleProbe, savedMask)),
        };
        const uint32_t submitA[] = {
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x600u), imm(9u, a1, zero, 1u),
            imm(15u, a2, zero, callbackA >> 16u), imm(13u, a2, a2, callbackA),
            imm(15u, a3, zero, sifDmaCompletionUserdata >> 16u), imm(13u, a3, a3, sifDmaCompletionUserdata),
            jal(setDmaIntrStub), 0u, swProbe(v0, offsetof(SifDmaLifecycleProbe, dmaIdA)),
        };
        const uint32_t stageOne[] = {
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(SifDmaLifecycleProbe, stage)),
        };
        const uint32_t resumeAfterSpin[] = {
            imm(0x23u, t0, s0, offsetof(SifDmaLifecycleProbe, callbackCountA)), 0u,
            swProbe(t0, offsetof(SifDmaLifecycleProbe, beforeResumeFirst)),
            // Finite guest work while masked, without sleeping/waiting in an interrupt-disabled context.
            imm(9u, t0, zero, 128u), imm(9u, t0, t0, 0xFFFFu), imm(5u, zero, t0, 0xFFFEu), 0u,
            imm(0x23u, t0, s0, offsetof(SifDmaLifecycleProbe, callbackCountA)), 0u,
            swProbe(t0, offsetof(SifDmaLifecycleProbe, beforeResumeLast)),
            imm(9u, t0, zero, 2u), swProbe(t0, offsetof(SifDmaLifecycleProbe, stage)),
            imm(0x23u, a0, sp, 0x18u), 0u, jal(resumeIntrStub), 0u,
            swProbe(v0, offsetof(SifDmaLifecycleProbe, resumeResult)),
            imm(9u, a0, zero, 100u), jal(delayThreadStub), 0u,
            imm(0x23u, t0, s0, offsetof(SifDmaLifecycleProbe, callbackCountA)), 0u,
            swProbe(t0, offsetof(SifDmaLifecycleProbe, afterResume)),
        };
        const uint32_t epilogue[] = {
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(SifDmaLifecycleProbe, initializerCompleted)),
            imm(0x23u, ra, sp, 0x2Cu), 0u, imm(9u, sp, sp, 0x30u), 0x03E00008u, imm(9u, v0, zero, 2u),
        };
        const uint32_t callbackPrefix[] = {
            imm(9u, sp, sp, 0xFFD0u), imm(0x2Bu, ra, sp, 0x2Cu), imm(0x2Bu, s0, sp, 0x28u),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, 0x800u),
            swProbe(a0, offsetof(SifDmaLifecycleProbe, callbackArgumentA)),
            swProbe(gp, offsetof(SifDmaLifecycleProbe, callbackGpA)),
            imm(0x23u, t0, s0, offsetof(SifDmaLifecycleProbe, callbackCountA)), 0u,
            imm(9u, t0, t0, 1u), swProbe(t0, offsetof(SifDmaLifecycleProbe, callbackCountA)),
            imm(0x23u, t0, s0, offsetof(SifDmaLifecycleProbe, stage)), 0u,
            swProbe(t0, offsetof(SifDmaLifecycleProbe, callbackStage)),
        };
        const uint32_t submitB[] = {
            imm(15u, a0, zero, 1u), imm(13u, a0, a0, 0x610u), imm(9u, a1, zero, 1u),
            imm(15u, a2, zero, callbackB >> 16u), imm(13u, a2, a2, callbackB),
            imm(15u, a3, zero, sifDmaLifecycleUserdataB >> 16u), imm(13u, a3, a3, sifDmaLifecycleUserdataB),
            jal(setDmaIntrStub), 0u, swProbe(v0, offsetof(SifDmaLifecycleProbe, dmaIdB)),
        };
        const uint32_t callbackEpilogue[] = {
            imm(9u, t0, zero, 1u), swProbe(t0, offsetof(SifDmaLifecycleProbe, callbackACompleted)),
            imm(0x23u, ra, sp, 0x2Cu), 0u, imm(0x23u, s0, sp, 0x28u), 0u,
            imm(9u, sp, sp, 0x30u), 0x03E00008u, imm(9u, v0, zero, 0x6BADu),
        };
        const uint32_t callbackBCode[] = {
            // No imports: removing the stopped module's import table alone must not hide a stale callback.
            imm(15u, t0, zero, 1u), imm(13u, t0, t0, 0x800u),
            imm(0x2Bu, a0, t0, offsetof(SifDmaLifecycleProbe, callbackArgumentB)),
            imm(0x2Bu, gp, t0, offsetof(SifDmaLifecycleProbe, callbackGpB)),
            imm(0x23u, t1, t0, offsetof(SifDmaLifecycleProbe, callbackCountB)), 0u,
            imm(9u, t1, t1, 1u), imm(0x2Bu, t1, t0, offsetof(SifDmaLifecycleProbe, callbackCountB)),
            0x03E00008u, imm(9u, v0, zero, 0u),
        };
        const uint32_t intrmanImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x72746E69u, 0x006E616Du, // "intrman"
            0x03E00008u, 0x24000011u, 0x03E00008u, 0x24000012u, 0u, 0u,
        };
        static_assert(sizeof(prefix) + sizeof(suspend) + sizeof(stageOne) + sizeof(submitA) +
                      sizeof(resumeAfterSpin) + sizeof(epilogue) <= 0x200u);
        static_assert(sizeof(callbackPrefix) + sizeof(suspend) + sizeof(submitB) + sizeof(callbackEpilogue) <= 0x100u);
        static_assert(sizeof(callbackBCode) <= 0x80u && sizeof(SifDmaLifecycleProbe) <= 0x100u);
        static_assert(0x540u + sizeof(intrmanImports) <= 0x580u);
        std::vector<uint8_t> segment(0x900u, 0u);
        std::memcpy(segment.data(), host.guest.data() + address + codeOffset, 0x800u);
        std::fill(segment.begin(), segment.begin() + 0x200u, 0u);
        std::fill(segment.begin() + 0x300u, segment.begin() + 0x400u, 0u);
        const auto put = [&](uint32_t target, const void *data, size_t size)
        { std::memcpy(segment.data() + target - loadAddress, data, size); };
        uint32_t cursor = loadAddress;
        const auto append = [&](const void *data, size_t size)
        { put(cursor, data, size); cursor += static_cast<uint32_t>(size); };
        append(prefix, sizeof(prefix));
        if (scenario == SifDmaLifecycleCase::InterruptMask)
        {
            append(suspend, sizeof(suspend));
            append(stageOne, sizeof(stageOne));
        }
        append(submitA, sizeof(submitA));
        if (scenario == SifDmaLifecycleCase::InterruptMask) append(resumeAfterSpin, sizeof(resumeAfterSpin));
        append(epilogue, sizeof(epilogue));
        cursor = callbackA;
        append(callbackPrefix, sizeof(callbackPrefix));
        if (scenario == SifDmaLifecycleCase::NestedCompletion)
        {
            // A queues B with interrupts suspended, so host-side cancellation needs no slice/timing assumptions.
            append(suspend, sizeof(suspend));
            append(submitB, sizeof(submitB));
        }
        append(callbackEpilogue, sizeof(callbackEpilogue));
        put(callbackB, callbackBCode, sizeof(callbackBCode));
        put(intrmanTable, intrmanImports, sizeof(intrmanImports));
        const SifDmaLifecycleProbe probe{};
        put(sifDmaLifecycleProbeAddress, &probe, sizeof(probe));
        ProgramHeader program{};
        std::memcpy(&program, host.guest.data() + address + sizeof(ElfHeader), sizeof(program));
        program.filesz = program.memsz = static_cast<uint32_t>(segment.size());
        std::memcpy(host.guest.data() + address + sizeof(ElfHeader), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeSifDmaInterruptResumeIrx(TestHost &host, uint32_t address)
    {
        // Separate module range: resuming after stop must not overwrite callback B or its observation record.
        writeMinimalIrx(host, address);
        constexpr uint32_t loadAddress = 0x00012000u, codeOffset = 0x100u;
        const uint32_t code[] = {
            0x27BDFFE0u, 0xAFBF001Cu, // Save the real module-start return address.
            0x3C040001u, 0x8C840808u, 0u, // a0 = lifecycleProbe.savedMask (0x10808).
            0x0C004825u, 0u, // jal 0x12094: CpuResumeIntr, ordinal 18.
            0x3C080001u, 0xAD0220C0u, // Save the resume result at 0x120C0.
            0x8FBF001Cu, 0u, 0x27BD0020u, 0x03E00008u, 0x24020002u,
        };
        const uint32_t intrmanImports[] = {
            0x41E00000u, 0u, 0x00000101u, 0x72746E69u, 0x006E616Du,
            0x03E00008u, 0x24000012u, 0u, 0u,
        };
        static_assert(offsetof(SifDmaLifecycleProbe, savedMask) == 8u);
        static_assert(sizeof(code) <= 0x80u && 0x80u + sizeof(intrmanImports) <= 0xC0u);
        std::array<uint8_t, 0x100u> segment{};
        std::memcpy(segment.data(), code, sizeof(code));
        std::memcpy(segment.data() + 0x80u, intrmanImports, sizeof(intrmanImports));
        const uint32_t pendingResult = 0xFFFFFFFFu;
        std::memcpy(segment.data() + 0xC0u, &pendingResult, sizeof(pendingResult));
        ElfHeader header{};
        ProgramHeader program{};
        std::memcpy(&header, host.guest.data() + address, sizeof(header));
        std::memcpy(&program, host.guest.data() + address + sizeof(header), sizeof(program));
        header.entry = program.vaddr = program.paddr = loadAddress;
        program.filesz = program.memsz = static_cast<uint32_t>(segment.size());
        program.flags = 7u;
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    struct ThreadAlarmProbe
    {
        uint32_t count = 0u, argument = 0u, gp = 0u, threadId = 0xFFFFFFFFu;
        uint32_t setResult = 0xFFFFFFFFu, savedMask = 0u, suspendResult = 0xFFFFFFFFu;
        uint32_t duplicateResult = 0u, badClockResult = 0u, badCallbackResult = 0u;
        uint32_t wrongCancelResult = 0u, cancelResult = 0xFFFFFFFFu, absentCancelResult = 0u;
        uint32_t sawWait = 0u, sawCompleted = 0u, signalResult = 0xFFFFFFFFu;
    };

    enum class ThreadAlarmCase { Rpc, Cancelled, OneShot, Repeat, Masked };
    constexpr uint32_t threadAlarmProbeAddress = 0x00010C00u;
    constexpr uint32_t threadAlarmClockAddress = 0x00010C80u;
    constexpr uint32_t threadAlarmArgument = 0xB16B00B5u;

    void writeThreadAlarmIrx(TestHost &host, uint32_t address, ThreadAlarmCase scenario,
                             uint64_t ticks = 0u, bool interruptOrdinals = false)
    {
        // Keep the existing RPC handler, including its stack/argument canaries and real WaitSema.
        writeBlockingRpcIrx(host, address, false, false);
        constexpr uint32_t loadAddress = 0x10000u, callbackAddress = 0x10580u;
        constexpr uint32_t setAlarmStub = 0x10B14u, cancelAlarmStub = 0x10B1Cu;
        constexpr uint32_t suspendStub = 0x10B54u;
        constexpr uint32_t zero = 0u, v0 = 2u, a0 = 4u, a1 = 5u, a2 = 6u, a3 = 7u;
        constexpr uint32_t t0 = 8u, t1 = 9u, s0 = 16u, s1 = 17u, gp = 28u, sp = 29u, ra = 31u;
        const auto imm = [](uint32_t op, uint32_t target, uint32_t base, uint32_t value)
        { return (op << 26u) | (base << 21u) | (target << 16u) | (value & 0xFFFFu); };
        const auto jal = [](uint32_t target) { return 0x0C000000u | (target >> 2u); };
        const auto sw = [&](uint32_t source, size_t offset)
        { return imm(0x2Bu, source, s1, static_cast<uint32_t>(offset)); };
        const auto lw = [&](uint32_t target, size_t offset)
        { return imm(0x23u, target, s1, static_cast<uint32_t>(offset)); };
        std::vector<uint32_t> entry{
            imm(9u, sp, sp, 0xFFC0u), imm(0x2Bu, ra, sp, 0x3Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, blockingRpcProbeAddress),
            imm(15u, s1, zero, 1u), imm(13u, s1, s1, threadAlarmProbeAddress),
            imm(15u, gp, zero, blockingRpcGp >> 16u), imm(13u, gp, gp, blockingRpcGp),
        };
        const auto emit = [&](std::initializer_list<uint32_t> words)
        { entry.insert(entry.end(), words.begin(), words.end()); };
        const auto setArguments = [&] {
            emit({imm(15u, a0, zero, 1u), imm(13u, a0, a0, threadAlarmClockAddress),
                  imm(15u, a1, zero, 1u), imm(13u, a1, a1, callbackAddress),
                  imm(15u, a2, zero, threadAlarmArgument >> 16u), imm(13u, a2, a2, threadAlarmArgument)});
        };
        const auto cancelArguments = [&](uint32_t argument) {
            emit({imm(15u, a0, zero, 1u), imm(13u, a0, a0, callbackAddress),
                  imm(15u, a1, zero, argument >> 16u), imm(13u, a1, a1, argument)});
        };
        if (scenario == ThreadAlarmCase::Rpc)
        {
            // The existing handler releases this worker only after entering the real RPC dispatch.
            emit({imm(0x23u, a0, s0, offsetof(BlockingRpcProbe, startEvent)), 0u,
                  imm(9u, a1, zero, 1u), imm(9u, a2, zero, 0u), imm(9u, a3, zero, 0u),
                  jal(0x10774u), 0u}); // WaitEventFlag
        }
        if (scenario == ThreadAlarmCase::Masked)
            emit({imm(9u, a0, s1, offsetof(ThreadAlarmProbe, savedMask)), jal(suspendStub), 0u,
                  sw(v0, offsetof(ThreadAlarmProbe, suspendResult))});
        setArguments();
        emit({jal(setAlarmStub), 0u, sw(v0, offsetof(ThreadAlarmProbe, setResult))});
        if (scenario == ThreadAlarmCase::Cancelled)
        {
            setArguments();
            emit({jal(setAlarmStub), 0u, sw(v0, offsetof(ThreadAlarmProbe, duplicateResult))});
            setArguments();
            emit({imm(15u, a0, zero, 0x1Fu), imm(13u, a0, a0, 0xFFFCu),
                  jal(setAlarmStub), 0u, sw(v0, offsetof(ThreadAlarmProbe, badClockResult))});
            setArguments();
            emit({imm(15u, a1, zero, 0x20u), jal(setAlarmStub), 0u,
                  sw(v0, offsetof(ThreadAlarmProbe, badCallbackResult))});
            cancelArguments(threadAlarmArgument + 1u);
            emit({jal(cancelAlarmStub), 0u, sw(v0, offsetof(ThreadAlarmProbe, wrongCancelResult))});
            cancelArguments(threadAlarmArgument);
            emit({jal(cancelAlarmStub), 0u, sw(v0, offsetof(ThreadAlarmProbe, cancelResult))});
            cancelArguments(threadAlarmArgument);
            emit({jal(cancelAlarmStub), 0u, sw(v0, offsetof(ThreadAlarmProbe, absentCancelResult))});
        }
        // A later GP change must not change the callback's captured GP.
        emit({imm(15u, gp, zero, 0xDECAu), imm(13u, gp, gp, 0xFBADu)});
        if (scenario == ThreadAlarmCase::Rpc)
            // Expire inside a running worker: the alarm must temporarily detach kernel.currentThread.
            emit({imm(9u, t1, zero, 2000u), imm(9u, t1, t1, 0xFFFFu),
                  imm(5u, zero, t1, 0xFFFEu), 0u});
        emit({imm(0x23u, ra, sp, 0x3Cu), 0u, imm(9u, sp, sp, 0x40u),
              0x03E00008u, imm(9u, v0, zero, 2u)});

        const uint32_t callback[] = {
            imm(9u, sp, sp, 0xFFC0u), imm(0x2Bu, ra, sp, 0x3Cu),
            imm(15u, s0, zero, 1u), imm(13u, s0, s0, blockingRpcProbeAddress),
            imm(15u, s1, zero, 1u), imm(13u, s1, s1, threadAlarmProbeAddress),
            sw(a0, offsetof(ThreadAlarmProbe, argument)), sw(gp, offsetof(ThreadAlarmProbe, gp)),
            lw(t0, offsetof(ThreadAlarmProbe, count)), 0u, imm(9u, t0, t0, 1u),
            sw(t0, offsetof(ThreadAlarmProbe, count)),
            jal(0x1072Cu), 0u, sw(v0, offsetof(ThreadAlarmProbe, threadId)), // GetThreadId
            imm(0x23u, t0, s0, offsetof(BlockingRpcProbe, waitEntered)), 0u,
            sw(t0, offsetof(ThreadAlarmProbe, sawWait)),
            imm(0x23u, t0, s0, offsetof(BlockingRpcProbe, completed)), 0u,
            sw(t0, offsetof(ThreadAlarmProbe, sawCompleted)),
            imm(9u, t0, zero, 0x41u), imm(0x2Bu, t0, s0, offsetof(BlockingRpcProbe, reply)),
            imm(9u, t0, zero, 1u), imm(0x2Bu, t0, s0, offsetof(BlockingRpcProbe, workerRan)),
            imm(0x23u, a0, s0, offsetof(BlockingRpcProbe, semaphore)), 0u,
            scenario == ThreadAlarmCase::Rpc ? jal(0x107ACu) : imm(9u, v0, zero, 0u), 0u,
            sw(v0, offsetof(ThreadAlarmProbe, signalResult)),
            // Slow repeats overrun their interval; fast repeats expose failure to clamp a return of 1.
            imm(9u, t1, zero, scenario == ThreadAlarmCase::Repeat && ticks != 0u ? 2000u : 1u),
            imm(9u, t1, t1, 0xFFFFu), imm(5u, zero, t1, 0xFFFEu), 0u,
            lw(t0, offsetof(ThreadAlarmProbe, count)), 0u,
            scenario == ThreadAlarmCase::Repeat ? imm(0x0Bu, v0, t0, 3u) : imm(9u, v0, zero, 0u),
            imm(15u, gp, zero, 0xAAAAu), imm(0x2Bu, gp, sp, 0x20u), imm(0x2Bu, gp, sp, 0x24u),
            imm(0x23u, ra, sp, 0x3Cu), 0u, imm(9u, sp, sp, 0x40u), 0x03E00008u, 0u,
        };
        const uint32_t alarmImports[] = {
            0x41E00000u, 0u, 0x101u, 0x61626874u, 0x00006573u,
            0x03E00008u, 0x24000000u | (interruptOrdinals ? 36u : 35u),
            0x03E00008u, 0x24000000u | (interruptOrdinals ? 38u : 37u), 0u, 0u,
        };
        const uint32_t intrmanImports[] = {
            0x41E00000u, 0u, 0x101u, 0x72746E69u, 0x006E616Du,
            0x03E00008u, 0x24000011u, 0u, 0u,
        };
        const std::array<uint32_t, 2> clock{static_cast<uint32_t>(ticks), static_cast<uint32_t>(ticks >> 32u)};
        const ThreadAlarmProbe probe{};
        static_assert(sizeof(callback) <= 0x180u && sizeof(probe) <= 0x80u);
        const uint32_t entryAddress = scenario == ThreadAlarmCase::Rpc ? 0x10400u : loadAddress;
        if (entry.size() * sizeof(uint32_t) > (scenario == ThreadAlarmCase::Rpc ? 0x180u : 0x200u))
            std::abort();
        const auto put = [&](uint32_t target, const void *data, size_t size)
        { std::memcpy(host.guest.data() + address + 0x100u + target - loadAddress, data, size); };
        put(entryAddress, entry.data(), entry.size() * sizeof(uint32_t));
        put(callbackAddress, callback, sizeof(callback));
        put(0x10B00u, alarmImports, sizeof(alarmImports));
        put(0x10B40u, intrmanImports, sizeof(intrmanImports));
        put(threadAlarmProbeAddress, &probe, sizeof(probe));
        put(threadAlarmClockAddress, clock.data(), sizeof(clock));
        ProgramHeader program{};
        std::memcpy(&program, host.guest.data() + address + sizeof(ElfHeader), sizeof(program));
        program.filesz = program.memsz = 0xD00u;
        std::memcpy(host.guest.data() + address + sizeof(ElfHeader), &program, sizeof(program));
    }

    void writeThreadAlarmResumeIrx(TestHost &host, uint32_t address)
    {
        writeSifDmaInterruptResumeIrx(host, address);
        const uint32_t loadSavedMask = 0x8C840000u |
            ((threadAlarmProbeAddress + static_cast<uint32_t>(offsetof(ThreadAlarmProbe, savedMask))) & 0xFFFFu);
        std::memcpy(host.guest.data() + address + 0x100u + 3u * sizeof(uint32_t), &loadSavedMask, sizeof(loadSavedMask));
    }

    void writeMcmanRegistrationIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t initAddress = loadAddress + 0x100u;
        constexpr uint32_t deinitAddress = loadAddress + 0x120u;
        constexpr uint32_t callbackAddress = loadAddress + 0x140u;
        constexpr uint32_t deviceAddress = loadAddress + 0x200u;
        constexpr uint32_t operationsAddress = loadAddress + 0x220u;
        constexpr uint32_t nameAddress = loadAddress + 0x280u;
        constexpr uint32_t markerAddress = loadAddress + 0x290u;
        constexpr uint32_t secrmanTableAddress = loadAddress + 0x300u;
        constexpr uint32_t secrCommandStub = secrmanTableAddress + 20u;
        constexpr uint32_t secrDeviceIdStub = secrCommandStub + 8u;
        constexpr uint32_t modloadTableAddress = loadAddress + 0x340u;
        constexpr uint32_t setKelfCallbackStub = modloadTableAddress + 20u;
        constexpr uint32_t iomanTableAddress = loadAddress + 0x380u;
        constexpr uint32_t deleteMissingDriverStub = iomanTableAddress + 20u;
        constexpr uint32_t addDriverStub = deleteMissingDriverStub + 8u;
        constexpr uint32_t deleteDriverStub = addDriverStub + 8u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x400u; program.memsz = 0x400u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        constexpr uint32_t epilogueAddress = loadAddress + 35u * sizeof(uint32_t);
        const uint32_t entry[] = {
            0x27BDFFE0u, 0xAFBF001Cu,
            0x3C040001u, 0x34840140u, jal(secrCommandStub), 0x00000000u,
            0x3C040001u, 0x34840140u, jal(secrDeviceIdStub), 0x00000000u,
            0x3C040001u, 0x34840140u, jal(setKelfCallbackStub), 0x00000000u,
            0x3C040001u, 0x34840280u, jal(deleteMissingDriverStub), 0x00000000u,
            0x3C040001u, 0x34840200u, jal(addDriverStub), 0x00000000u,
            0x1440000Bu, 0x00000000u, // bnez v0, failure
            0x3C040001u, 0x34840280u, jal(deleteDriverStub), 0x00000000u,
            0x14400005u, 0x00000000u, // bnez v0, failure
            0x3C080001u, 0x8D020290u, jump(epilogueAddress), 0x00000000u,
            0x2402FFFFu, // failure: return -1
            0x8FBF001Cu, 0x27BD0020u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t init[] = {
            0x3C080001u, 0x35080290u, 0x24090001u, 0xAD090000u,
            0x03E00008u, 0x00001021u,
        };
        const uint32_t deinit[] = {
            0x3C080001u, 0x35080290u, 0x8D090000u, 0x00000000u,
            0x25290001u, 0xAD090000u, 0x03E00008u, 0x00001021u,
        };
        const uint32_t callback[] = {0x03E00008u, 0x00001021u};
        const uint32_t device[] = {nameAddress, 0u, 0u, 0u, operationsAddress};
        uint32_t operations[17]{};
        operations[0] = initAddress;
        operations[1] = deinitAddress;
        const char name[] = "mc";
        const uint32_t secrmanImports[] = {
            0x41E00000u, 0u, 0x00000104u,
            0x72636573u, 0x006E616Du, // "secrman"
            0x03E00008u, 0x24000004u,
            0x03E00008u, 0x24000005u,
            0u, 0u,
        };
        const uint32_t modloadImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x6C646F6Du, 0x0064616Fu, // "modload"
            0x03E00008u, 0x2400000Du,
            0u, 0u,
        };
        const uint32_t iomanImports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x616D6F69u, 0x0000006Eu, // "ioman"
            0x03E00008u, 0x24000015u, // DelDrv
            0x03E00008u, 0x24000014u, // AddDrv
            0x03E00008u, 0x24000015u, // DelDrv
            0u, 0u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        const auto put = [&](uint32_t offset, const void *data, size_t size)
        {
            std::memcpy(segment.data() + offset, data, size);
        };
        put(0x000u, entry, sizeof(entry));
        put(0x100u, init, sizeof(init));
        put(0x120u, deinit, sizeof(deinit));
        put(0x140u, callback, sizeof(callback));
        put(0x200u, device, sizeof(device));
        put(0x220u, operations, sizeof(operations));
        put(0x280u, name, sizeof(name));
        put(0x300u, secrmanImports, sizeof(secrmanImports));
        put(0x340u, modloadImports, sizeof(modloadImports));
        put(0x380u, iomanImports, sizeof(iomanImports));

        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeCdvdLifecycleIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t initStub = importTableAddress + 20u;
        constexpr uint32_t callbackStub = initStub + 8u;
        constexpr uint32_t epilogueAddress = loadAddress + 26u * sizeof(uint32_t);

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x140u; program.memsz = 0x140u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x00002021u, jal(initStub), 0x00000000u,
            0x24080001u, 0x14480012u, 0x00000000u,
            0x3C041234u, 0x34845678u, jal(callbackStub), 0x00000000u,
            0x1440000Cu, 0x00000000u,
            0x3C0489ABu, 0x3484CDEFu, jal(callbackStub), 0x00000000u,
            0x3C081234u, 0x35085678u, 0x14480004u, 0x00000000u,
            0x00001021u, jump(epilogueAddress), 0x00000000u,
            0x2402FFFFu,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64766463u, 0x006E616Du, // "cdvdman"
            0x03E00008u, 0x24000004u, // sceCdInit
            0x03E00008u, 0x24000025u, // sceCdCallback
            0u, 0u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeCdvdPvdReadIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t readBuffer = loadAddress + 0x800u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t callbackStub = importTableAddress + 20u;
        constexpr uint32_t readStub = callbackStub + 8u;
        constexpr uint32_t callbackFunction = loadAddress + 0x180u;
        constexpr uint32_t epilogueAddress = loadAddress + 26u * sizeof(uint32_t);

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x200u; program.memsz = 0x1000u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const auto jump = [](uint32_t target) { return 0x08000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x3C040001u, 0x34840180u, jal(callbackStub), 0x00000000u,
            0x24040010u, 0x24050001u,
            0x3C060001u, 0x34C60800u, jal(readStub), 0x00000000u,
            0x1040000Cu, 0x00000000u,
            0x90C80000u, 0x24090001u, 0x15090008u, 0x00000000u,
            0x90C80001u, 0x24090043u, 0x15090004u, 0x00000000u,
            0x00001021u, jump(epilogueAddress), 0x00000000u,
            0x2402FFFFu,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64766463u, 0x006E616Du, // "cdvdman"
            0x03E00008u, 0x24000025u, // sceCdCallback
            0x03E00008u, 0x24000006u, // sceCdRead
            0u, 0u,
        };
        const uint32_t callback[] = {
            0x3C080001u, 0x350801C0u, 0xAD040000u,
            0x03E00008u, 0x00000000u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memcpy(segment.data() + (callbackFunction - loadAddress), callback, sizeof(callback));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    void writeCdvdSeekIrx(TestHost &host, uint32_t address)
    {
        constexpr uint32_t codeOffset = 0x100u;
        constexpr uint32_t loadAddress = 0x00010000u;
        constexpr uint32_t importTableAddress = loadAddress + 0x100u;
        constexpr uint32_t initStub = importTableAddress + 20u;
        constexpr uint32_t callbackStub = initStub + 8u;
        constexpr uint32_t seekStub = callbackStub + 8u;
        constexpr uint32_t callbackFunction = loadAddress + 0x180u;

        ElfHeader header{};
        header.ident[0] = 0x7Fu; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
        header.ident[4] = 1u; header.ident[5] = 1u; header.ident[6] = 1u;
        header.type = 2u; header.machine = 8u; header.version = 1u;
        header.entry = loadAddress; header.phoff = sizeof(ElfHeader);
        header.ehsize = sizeof(ElfHeader); header.phentsize = sizeof(ProgramHeader); header.phnum = 1u;

        ProgramHeader program{};
        program.type = 1u; program.offset = codeOffset; program.vaddr = loadAddress; program.paddr = loadAddress;
        program.filesz = 0x200u; program.memsz = 0x200u; program.flags = 7u; program.align = 4u;

        const auto jal = [](uint32_t target) { return 0x0C000000u | ((target >> 2u) & 0x03FFFFFFu); };
        const uint32_t entry[] = {
            0x27BDFFF0u, 0xAFBF000Cu,
            0x00002021u, jal(initStub), 0x00000000u,
            0x3C040001u, 0x34840180u, jal(callbackStub), 0x00000000u,
            0x24041234u, jal(seekStub), 0x00000000u,
            0x8FBF000Cu, 0x27BD0010u, 0x03E00008u, 0x00000000u,
        };
        const uint32_t imports[] = {
            0x41E00000u, 0u, 0x00000101u,
            0x64766463u, 0x006E616Du, // "cdvdman"
            0x03E00008u, 0x24000004u, // sceCdInit
            0x03E00008u, 0x24000025u, // sceCdCallback
            0x03E00008u, 0x24000007u, // sceCdSeek
            0u, 0u,
        };
        const uint32_t callback[] = {
            0x3C080001u, 0x350801C0u, 0xAD040000u,
            0x03E00008u, 0x00001021u,
        };

        std::vector<uint8_t> segment(program.filesz, 0u);
        std::memcpy(segment.data(), entry, sizeof(entry));
        std::memcpy(segment.data() + 0x100u, imports, sizeof(imports));
        std::memcpy(segment.data() + (callbackFunction - loadAddress), callback, sizeof(callback));
        std::memset(host.guest.data() + address, 0, codeOffset + program.filesz);
        std::memcpy(host.guest.data() + address, &header, sizeof(header));
        std::memcpy(host.guest.data() + address + sizeof(header), &program, sizeof(program));
        std::memcpy(host.guest.data() + address + codeOffset, segment.data(), segment.size());
    }

    bool expect(bool value, const char *message)
    {
        if (!value)
            std::cerr << "FAIL: " << message << '\n';
        return value;
    }
}

int main()
{
    TestHost host(0x20000u);
    IopSubsystem iop(host);

    writeMinimalIrx(host, 0x100u);
    const ModuleLoadResult result = iop.loadModuleBuffer(0x100u);
    const DebugSnapshot snapshot = iop.debugSnapshot();

    if (!expect(result.handled, "Emulator must claim IRX loads")) return 1;
    if (!expect(result.moduleId == 1, "First emulated IRX must get module id 1")) return 1;
    if (!expect(result.startResult == 7, "R3000A branch delay slot result mismatch")) return 1;
    if (!expect(snapshot.emulatorLoadedModules == 1u, "Loaded-module debug count mismatch")) return 1;
    if (!expect(snapshot.emulatorInstructions >= 5u, "Instruction counter did not advance")) return 1;

    int32_t stopResult = -1;
    if (!expect(iop.stopModule(result.moduleId, &stopResult), "Emulated module stop failed")) return 1;
    if (!expect(stopResult == 0, "Emulated module stop result mismatch")) return 1;
    if (!expect(iop.debugSnapshot().emulatorLoadedModules == 0u, "Module was not released")) return 1;

    bool explicitExitTestsPassed = true;
    for (uint16_t exitOrdinal : {uint16_t{8u}, uint16_t{9u}})
    {
        iop.reset();
        writeTailExitInitializerIrx(host, 0x100u, exitOrdinal);
        const auto exited = iop.loadModuleBuffer(0x100u);
        const auto exitSnapshot = iop.debugSnapshot();
        explicitExitTestsPassed &= expect(exited.handled && exited.moduleId < 0 && exited.startResult < 0 &&
                                          exitSnapshot.emulatorLoadedModules == 0u,
            exitOrdinal == 8u ? "Tail-called ExitThread was reported as a successful module start"
                              : "Tail-called ExitDeleteThread was reported as a successful module start");
        // Invalid/rejected ELF input must not make this failure-path regression pass without guest execution.
        explicitExitTestsPassed &= expect(exitSnapshot.emulatorInstructions >= 3u,
                                         "Tail-exit initializer did not execute its jump, delay slot, and import");
    }
    if (!explicitExitTestsPassed) return 1;

    constexpr uint32_t initializerArgument = 0x47524156u;
    for (uint32_t delayMicroseconds : {0u, 100u})
    {
        iop.reset();
        writeInitializerWaitIrx(host, 0x100u, delayMicroseconds, true);
        const auto initialized = iop.loadModuleBuffer(0x100u, &initializerArgument, sizeof(initializerArgument));
        // Intentionally no runEeCycles: module_start must finish its own blocking initialization.
        InitializerWaitProbe probe{};
        if (!expect(iop.readMemory(initializerWaitProbeAddress, &probe, sizeof(probe)),
                    "Could not read the synthetic initializer probe")) return 1;
        if (!expect(probe.cachedId == 0x41u,
                    "loadModuleBuffer returned before its initializer cached the worker reply")) return 1;
        if (!expect(initialized.handled && initialized.moduleId > 0 && initialized.startResult == 2 &&
                    iop.debugSnapshot().emulatorLoadedModules == 1u && probe.completed == 1u,
                    "Blocking module initializer did not return its real resident result")) return 1;
        if (!expect(probe.reply == 0x41u && probe.workerRan == 1u && static_cast<int32_t>(probe.eventId) > 0 &&
                    static_cast<int32_t>(probe.workerId) > 0 && probe.startResult == 0u && probe.delayResult == 0u,
                    "Initializer worker/event setup or delayed execution failed")) return 1;
        if (!expect(probe.waitEntered == 1u && probe.waitResult == 0u && probe.eventBits == 1u,
                    "Initializer WaitEventFlag failed or lost its stack-backed result bits")) return 1;
        if (!expect(probe.savedS1 == 0x13579BDFu && probe.savedS2 == 0x2468ACE0u &&
                    probe.savedGp == initializerWaitProbeAddress && probe.workerGp == initializerWaitProbeAddress,
                    "Initializer registers/GP were not preserved across worker scheduling")) return 1;
        if (!expect(probe.spBefore != 0u && (probe.spBefore & 15u) == 0u &&
                    probe.spBefore == probe.spAfter && probe.spBefore == probe.savedSp &&
                    probe.workerSp != 0u && probe.workerSp != probe.spBefore &&
                    probe.lowCanary == 0x11223344u && probe.highCanary == 0x89ABCDEFu,
                    "Initializer stack/register canaries were corrupted or shared with the worker")) return 1;
        if (!expect(probe.argc == sizeof(initializerArgument) && probe.argumentBefore == initializerArgument &&
                    probe.argumentAfter == initializerArgument,
                    "Initializer argument storage did not survive its blocking wait")) return 1;
    }

    iop.reset();
    writeInitializerWaitIrx(host, 0x100u, 100u, false);
    const auto unsatisfiedInitializer = iop.loadModuleBuffer(0x100u, &initializerArgument, sizeof(initializerArgument));
    InitializerWaitProbe unsatisfiedProbe{};
    if (!expect(iop.readMemory(initializerWaitProbeAddress, &unsatisfiedProbe, sizeof(unsatisfiedProbe)),
                "Could not read the unsatisfied initializer probe")) return 1;
    if (!expect(unsatisfiedInitializer.moduleId < 0 && unsatisfiedInitializer.startResult < 0,
                "An initializer whose event never signals was reported as a successful module start")) return 1;
    if (!expect(unsatisfiedProbe.workerRan == 1u && unsatisfiedProbe.reply == 0x41u &&
                unsatisfiedProbe.waitEntered == 1u && unsatisfiedProbe.cachedId == 0u &&
                unsatisfiedProbe.completed == 0u && unsatisfiedProbe.waitResult == 0xFFFFFFFFu,
                "Unsatisfied initializer resumed past its wait or was not allowed to run its worker")) return 1;

    iop.reset();
    writeMinimalIrx(host, 0x100u);
    for (uint32_t loadIndex = 0u; loadIndex < 80u; ++loadIndex)
    {
        // No arguments, workers, or resets: only the temporary loader stack can consume heap here.
        const auto repeated = iop.loadModuleBuffer(0x100u);
        if (!expect(repeated.handled && repeated.moduleId > 0 && repeated.startResult == 7,
                    "Repeated minimal initialization exhausted temporary loader stack capacity")) return 1;
        int32_t repeatedStop = -1;
        if (!expect(iop.stopModule(repeated.moduleId, &repeatedStop) && repeatedStop == 0 &&
                    iop.debugSnapshot().emulatorLoadedModules == 0u,
                    "Repeated minimal initializer was not released between loads")) return 1;
    }
    const uint32_t remainingLowHeap = iop.allocateMemory(0xC0000u, 16u);
    if (!expect(remainingLowHeap != 0u,
                "Successful initializer stacks permanently consumed low-heap capacity")) return 1;
    if (!expect(iop.freeMemory(remainingLowHeap), "Could not release repeated-load capacity probe")) return 1;

    for (bool lateSignal : {false, true})
    {
        iop.reset();
        // Exceed the two-second loader deadline without a guest busy loop.
        writeInitializerWaitIrx(host, 0x100u, 2'100'000u, lateSignal, true);
        const auto lateInitializer = iop.loadModuleBuffer(0x100u, &initializerArgument, sizeof(initializerArgument));
        InitializerWaitProbe lateProbe{};
        if (!expect(iop.readMemory(initializerWaitProbeAddress, &lateProbe, sizeof(lateProbe)),
                    "Could not read the timed-out initializer pointer probe")) return 1;
        if (!expect(lateInitializer.moduleId < 0 && lateInitializer.startResult < 0 &&
                    lateProbe.waitEntered == 1u && lateProbe.completed == 0u && lateProbe.workerRan == 0u &&
                    lateProbe.pointerAccessDone == 0u && lateProbe.waitResult == 0xFFFFFFFFu,
                    "Delayed initializer did not fail while its worker was still asleep")) return 1;
        if (!expect(lateProbe.argumentPointer != 0u && lateProbe.stackPointer == lateProbe.spBefore + 0x20u &&
                    lateProbe.workerArgumentPointer == lateProbe.argumentPointer &&
                    lateProbe.workerStackPointer == lateProbe.stackPointer && lateProbe.workerSp != 0u,
                    "Delayed worker did not retain the initializer argument and stack pointers")) return 1;

        // Bounds/readability alone do not prove ownership. Occupy and poison all remaining high-heap holes.
        // The first request specifically reclaims a freed 0x4040-byte loader stack in the broken implementation.
        std::vector<std::array<uint32_t, 2>> pressureAllocations;
        const uint32_t stackReuseProbe = iop.allocateMemoryHigh(0x4040u, 16u);
        if (!expect(stackReuseProbe != 0u, "Could not allocate the failed-stack reuse probe")) return 1;
        pressureAllocations.push_back({stackReuseProbe, 0x4040u});
        for (uint32_t blockSize = 0x80000u; blockSize >= 0x10u; blockSize >>= 1u)
        {
            // With just argv, worker stack, and quarantined loader stack, four attempts per size suffice.
            for (uint32_t attempt = 0u; attempt < 4u; ++attempt)
            {
                const uint32_t block = iop.allocateMemoryHigh(blockSize, 16u);
                if (block == 0u)
                    break;
                pressureAllocations.push_back({block, blockSize});
            }
        }
        if (!expect(iop.allocateMemoryHigh(16u, 16u) == 0u,
                    "Bounded quarantine pressure did not exhaust the available allocation holes")) return 1;
        for (const auto &block : pressureAllocations)
        {
            const auto overlaps = [&](uint32_t address)
            { return block[0] < address + sizeof(uint32_t) && address < block[0] + block[1]; };
            if (!expect(!overlaps(lateProbe.argumentPointer) && !overlaps(lateProbe.stackPointer),
                        "Failed initializer argument/stack storage was reclaimed by high-heap allocation")) return 1;
            const std::vector<uint8_t> poison(block[1], 0xA5u);
            if (!expect(iop.writeMemory(block[0], poison.data(), poison.size()),
                        "Could not poison the quarantine pressure allocation")) return 1;
        }
        uint32_t retainedArgument = 0u, retainedStack = 0u;
        if (!expect(iop.readMemory(lateProbe.argumentPointer, &retainedArgument, sizeof(retainedArgument)) &&
                    iop.readMemory(lateProbe.stackPointer, &retainedStack, sizeof(retainedStack)) &&
                    retainedArgument == initializerArgument && retainedStack == 0x11223344u,
                    "Allocator pressure changed quarantined initializer storage before worker wakeup")) return 1;

        // One fixed quarter-second advance (8 EE cycles per IOP cycle), not a host polling loop, and the field for which
        // the IOP waits for the EE after such a long call.
        const uint64_t instructionsBeforeWake = iop.debugSnapshot().emulatorInstructions;
        iop.runEeCycles(8ull * (36'864'000ull / 4ull + 36'864'000ull / 59ull));
        if (!expect(iop.readMemory(initializerWaitProbeAddress, &lateProbe, sizeof(lateProbe)) &&
                    lateProbe.workerRan == 1u && lateProbe.delayResult == 0u && lateProbe.pointerAccessDone == 1u &&
                    lateProbe.workerArgument == initializerArgument && lateProbe.workerStackBefore == 0x11223344u &&
                    lateProbe.workerStackAfter == 0x51ACFEEDu && lateProbe.reply == 0x41u,
                    "Post-timeout worker could not safely read argv and update the retained initializer stack")) return 1;
        if (!expect(lateProbe.completed == 0u && lateProbe.cachedId == 0u &&
                    lateProbe.waitResult == 0xFFFFFFFFu && lateProbe.signalResult == 0u &&
                    iop.debugSnapshot().emulatorLoadedModules == 0u &&
                    iop.debugSnapshot().emulatorInstructions - instructionsBeforeWake < 1024u,
                    "Failed initializer resumed after worker wakeup/event signal or kept executing")) return 1;
        if (!expect(iop.readMemory(lateProbe.argumentPointer, &retainedArgument, sizeof(retainedArgument)) &&
                    iop.readMemory(lateProbe.stackPointer, &retainedStack, sizeof(retainedStack)) &&
                    retainedArgument == initializerArgument && retainedStack == 0x51ACFEEDu,
                    "Worker's post-timeout retained-memory accesses were lost or corrupted")) return 1;
        for (const auto &block : pressureAllocations)
        {
            std::vector<uint8_t> readback(block[1], 0u);
            if (!expect(iop.readMemory(block[0], readback.data(), readback.size()) &&
                        std::all_of(readback.begin(), readback.end(), [](uint8_t value) { return value == 0xA5u; }),
                        "Delayed worker corrupted a live pressure allocation through freed initializer storage")) return 1;
            if (!expect(iop.freeMemory(block[0]), "Could not release quarantine pressure allocation")) return 1;
        }
    }

    constexpr uint32_t blockingRpcFunction = 0x41827365u;
    const std::array<uint32_t, 2> blockingRpcPayload{0xA17ECAFEu, 0x01234567u};
    const std::array<uint32_t, 4> blockingRpcArguments{
        blockingRpcFunction, blockingRpcBufferAddress, sizeof(blockingRpcPayload), 0u};
    for (const bool waitOnEvent : {false, true})
    {
        for (const bool releaseWait : {true, false})
        {
            iop.reset();
            writeBlockingRpcIrx(host, 0x100u, waitOnEvent, releaseWait);
            const auto blockingRpcModule = iop.loadModuleBuffer(0x100u);
            BlockingRpcProbe rpcProbe{};
            if (!expect(blockingRpcModule.handled && blockingRpcModule.moduleId > 0 &&
                        blockingRpcModule.startResult == 2 && iop.canBindRpc(blockingRpcSid) &&
                        iop.readMemory(blockingRpcProbeAddress, &rpcProbe, sizeof(rpcProbe)) &&
                        rpcProbe.startEvent > 0u && rpcProbe.releaseEvent > 0u && rpcProbe.semaphore > 0u &&
                        rpcProbe.workerId > 0u && rpcProbe.startResult == 0u && rpcProbe.registerResult == 0x10900u &&
                        rpcProbe.entered == 0u && rpcProbe.workerRan == 0u,
                        "Blocking native RPC fixture did not register its server and gated worker")) return 1;
            std::memcpy(host.guest.data() + 0x800u, blockingRpcPayload.data(), sizeof(blockingRpcPayload));
            std::fill(host.guest.begin() + 0x8F0u, host.guest.begin() + 0x920u, uint8_t{0xA5u});
            const auto beforeRpcGuest = host.guest;
            RpcRequest blockingRequest{};
            blockingRequest.sid = blockingRpcSid;
            blockingRequest.function = blockingRpcFunction;
            blockingRequest.mode = 1u; // NOWAIT must not publish completion before the native handler really finishes.
            blockingRequest.send = {0x800u, sizeof(blockingRpcPayload)};
            blockingRequest.receive = {0x900u, sizeof(blockingRpcPayload)};
            blockingRequest.endFunction = 0x00401000u;
            blockingRequest.endParameter = 0x5A5AA5A5u;
            // No preliminary EE-cycle pump may satisfy the wait on behalf of handleRpc.
            const auto blockingResult = iop.handleRpc(blockingRequest);
            if (!expect(iop.readMemory(blockingRpcProbeAddress, &rpcProbe, sizeof(rpcProbe)),
                        "Could not read the executed native RPC wait probe")) return 1;
            if (releaseWait)
            {
                // Old bare callFunction reaches this cache with zero before its worker can run.
                if (!expect(rpcProbe.cachedReply == 0x41u && rpcProbe.workerRan == 1u && rpcProbe.completed == 1u,
                            "Native RPC returned before its handler cached the worker reply")) return 1;
            }
            else
            {
                if (!expect(rpcProbe.completed == 0u && rpcProbe.cachedReply == 0u &&
                            rpcProbe.waitResult == 0xFFFFFFFFu && rpcProbe.argumentsAfter == std::array<uint32_t, 4>{},
                            "Native RPC ran past an unsatisfied wait instead of failing its bounded context")) return 1;
            }
            if (!expect(rpcProbe.entered == 1u && rpcProbe.waitEntered == 1u &&
                        rpcProbe.argumentsBefore == blockingRpcArguments && rpcProbe.entryGp == blockingRpcGp &&
                        rpcProbe.inputBefore == blockingRpcPayload[0] && rpcProbe.startSignalResult == 0u &&
                        rpcProbe.beforeWaitWorkerRan == 0u && rpcProbe.workerSawWait == 1u &&
                        rpcProbe.workerWaitResult == 0u && rpcProbe.delayResult == 0u && rpcProbe.workerRan == 1u &&
                        rpcProbe.reply == 0x41u && rpcProbe.workerGp == blockingRpcGp,
                        "Native RPC arguments/GP or worker-after-wait execution order was lost")) return 1;
            if (!expect(rpcProbe.handlerThreadId > 0u && rpcProbe.workerThreadId == rpcProbe.workerId &&
                        rpcProbe.handlerThreadId != rpcProbe.workerThreadId && rpcProbe.spBefore != 0u &&
                        rpcProbe.workerSp != 0u && rpcProbe.spBefore != rpcProbe.workerSp,
                        "Native RPC did not own a distinct scheduler thread and worker-independent stack")) return 1;
            auto expectedRpcGuest = beforeRpcGuest;
            if (releaseWait)
            {
                const std::array<uint32_t, 2> response{0x41u, blockingRpcPayload[1]};
                std::memcpy(expectedRpcGuest.data() + 0x900u, response.data(), sizeof(response));
                if (!expect(blockingResult.handled && blockingResult.signalCompletion && blockingResult.signalNowaitCompletion &&
                            blockingResult.serverDispatchPolicy == ServerDispatchPolicy::Suppress &&
                            rpcProbe.waitResult == 0u && rpcProbe.signalResult == 0u &&
                            rpcProbe.eventBits == (waitOnEvent ? 1u : 0u) &&
                            rpcProbe.argumentsAfter == blockingRpcArguments && rpcProbe.returnedGp == blockingRpcGp &&
                            rpcProbe.inputAfter == blockingRpcPayload[0] && rpcProbe.spAfter == rpcProbe.spBefore &&
                            rpcProbe.lowCanary == 0x11223344u && rpcProbe.highCanary == 0x89ABCDEFu &&
                            host.guest == expectedRpcGuest,
                            "Blocking RPC lost its wake result, preserved context, reply bounds, or real completion")) return 1;
            }
            else
            {
                if (!expect(blockingResult.handled && !blockingResult.signalCompletion && !blockingResult.signalNowaitCompletion &&
                            blockingResult.serverDispatchPolicy == ServerDispatchPolicy::Suppress &&
                            blockingResult.callbackPolicy == CallbackPolicy::Suppress && host.guest == expectedRpcGuest,
                            "Unfinished native RPC published completion/callback, fell through, or copied a partial EE reply")) return 1;
            }
            iop.runEeCycles(8u * 4096u);
            if (!expect(iop.readMemory(blockingRpcProbeAddress, &rpcProbe, sizeof(rpcProbe)) &&
                        rpcProbe.completed == (releaseWait ? 1u : 0u) && rpcProbe.workerRan == 1u &&
                        rpcProbe.cachedReply == (releaseWait ? 0x41u : 0u) && host.guest == expectedRpcGuest,
                        "Native RPC repeated, resumed after failure, or wrote another EE reply on a later pump")) return 1;
        }
    }
    for (const uint16_t exitOrdinal : {uint16_t{8u}, uint16_t{9u}})
    {
        iop.reset();
        writeBlockingRpcIrx(host, 0x100u, false, false, exitOrdinal);
        const auto exitRpcModule = iop.loadModuleBuffer(0x100u);
        if (!expect(exitRpcModule.handled && exitRpcModule.moduleId > 0 && exitRpcModule.startResult == 2 &&
                    iop.canBindRpc(blockingRpcSid), "Tail-exit RPC fixture did not register")) return 1;
        std::memcpy(host.guest.data() + 0x800u, blockingRpcPayload.data(), sizeof(blockingRpcPayload));
        std::fill(host.guest.begin() + 0x8F0u, host.guest.begin() + 0x920u, uint8_t{0x5Au});
        const auto beforeExitRpcGuest = host.guest;
        RpcRequest exitRequest{};
        exitRequest.sid = blockingRpcSid;
        exitRequest.function = blockingRpcFunction;
        exitRequest.mode = 1u;
        exitRequest.send = {0x800u, sizeof(blockingRpcPayload)};
        exitRequest.receive = {0x900u, sizeof(blockingRpcPayload)};
        exitRequest.endFunction = 0x00401000u;
        const auto exitRpcResult = iop.handleRpc(exitRequest);
        BlockingRpcProbe exitProbe{};
        if (!expect(iop.readMemory(blockingRpcProbeAddress, &exitProbe, sizeof(exitProbe)) &&
                    exitProbe.entered == 1u && exitProbe.argumentsBefore == blockingRpcArguments &&
                    exitProbe.entryGp == blockingRpcGp && exitProbe.completed == 0u,
                    "RPC tail-exit handler did not execute with its real arguments and original ra")) return 1;
        if (!expect(exitRpcResult.handled && !exitRpcResult.signalCompletion && !exitRpcResult.signalNowaitCompletion &&
                    exitRpcResult.serverDispatchPolicy == ServerDispatchPolicy::Suppress &&
                    exitRpcResult.callbackPolicy == CallbackPolicy::Suppress && host.guest == beforeExitRpcGuest,
                    "ExitThread/ExitDeleteThread was mistaken for a normally returned RPC reply")) return 1;
        iop.runEeCycles(8u * 4096u);
        if (!expect(iop.readMemory(blockingRpcProbeAddress, &exitProbe, sizeof(exitProbe)) &&
                    exitProbe.completed == 0u && host.guest == beforeExitRpcGuest,
                    "Explicitly exited RPC handler later resumed or published an EE reply")) return 1;
    }

    iop.reset();
    // Alarm-driven native RPC: the old success-only SetAlarm stubs leave this semaphore blocked.
    for (const bool interruptOrdinals : {false, true})
    {
        iop.reset();
        writeThreadAlarmIrx(host, 0x100u, ThreadAlarmCase::Rpc, 0u, interruptOrdinals);
        const auto alarmModule = iop.loadModuleBuffer(0x100u);
        if (!expect(alarmModule.handled && alarmModule.moduleId > 0 && alarmModule.startResult == 2 &&
                    iop.canBindRpc(blockingRpcSid), "Thread-alarm RPC fixture did not register")) return 1;
        std::memcpy(host.guest.data() + 0x800u, blockingRpcPayload.data(), sizeof(blockingRpcPayload));
        std::fill(host.guest.begin() + 0x8F0u, host.guest.begin() + 0x920u, uint8_t{0xA5u});
        auto expectedGuest = host.guest;
        const std::array<uint32_t, 2> reply{0x41u, blockingRpcPayload[1]};
        std::memcpy(expectedGuest.data() + 0x900u, reply.data(), sizeof(reply));
        RpcRequest request{};
        request.sid = blockingRpcSid; request.function = blockingRpcFunction; request.mode = 1u;
        request.send = {0x800u, sizeof(blockingRpcPayload)};
        request.receive = {0x900u, sizeof(blockingRpcPayload)};
        request.endFunction = 0x00401000u; request.endParameter = 0x5A5AA5A5u;
        const auto response = iop.handleRpc(request); // No pump may release the semaphore in advance.
        ThreadAlarmProbe alarm{};
        BlockingRpcProbe rpc{};
        if (!expect(iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) &&
                    iop.readMemory(blockingRpcProbeAddress, &rpc, sizeof(rpc)) &&
                    response.handled && response.signalCompletion && response.signalNowaitCompletion &&
                    response.serverDispatchPolicy == ServerDispatchPolicy::Suppress &&
                    alarm.setResult == 0u && alarm.count == 1u && alarm.signalResult == 0u &&
                    alarm.argument == threadAlarmArgument && alarm.gp == blockingRpcGp && alarm.threadId == 0u &&
                    alarm.sawWait == 1u && alarm.sawCompleted == 0u && rpc.waitResult == 0u &&
                    rpc.cachedReply == 0x41u && rpc.completed == 1u,
                    "SetAlarm did not release the native RPC semaphore exactly once in interrupt context")) return 1;
        if (!expect(rpc.argumentsBefore == blockingRpcArguments && rpc.argumentsAfter == blockingRpcArguments &&
                    rpc.entryGp == blockingRpcGp && rpc.returnedGp == blockingRpcGp &&
                    rpc.inputBefore == blockingRpcPayload[0] && rpc.inputAfter == blockingRpcPayload[0] &&
                    rpc.spBefore != 0u && rpc.spAfter == rpc.spBefore && rpc.handlerThreadId > 0u &&
                    rpc.lowCanary == 0x11223344u && rpc.highCanary == 0x89ABCDEFu && host.guest == expectedGuest,
                    "Thread alarm corrupted the RPC context, stack canaries, input, or guarded EE reply")) return 1;
        iop.runEeCycles(8u * 16384u);
        if (!expect(iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) && alarm.count == 1u &&
                    iop.readMemory(blockingRpcProbeAddress, &rpc, sizeof(rpc)) && rpc.completed == 1u &&
                    host.guest == expectedGuest, "One-shot alarm or RPC completed again on a later pump")) return 1;
    }

    // Both cancel ordinals must match callback+argument and reject invalid or duplicate registrations.
    for (const bool interruptOrdinals : {false, true})
    {
        iop.reset();
        writeThreadAlarmIrx(host, 0x100u, ThreadAlarmCase::Cancelled, 65536u, interruptOrdinals);
        const auto module = iop.loadModuleBuffer(0x100u);
        ThreadAlarmProbe alarm{};
        if (!expect(module.handled && module.moduleId > 0 && module.startResult == 2 &&
                    iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) && alarm.setResult == 0u &&
                    alarm.duplicateResult == static_cast<uint32_t>(-104) &&
                    alarm.badClockResult == static_cast<uint32_t>(-402) &&
                    alarm.badCallbackResult == static_cast<uint32_t>(-402) &&
                    alarm.wrongCancelResult == static_cast<uint32_t>(-105) && alarm.cancelResult == 0u &&
                    alarm.absentCancelResult == static_cast<uint32_t>(-105) && alarm.count == 0u,
                    "Alarm validation or callback+argument cancellation returned incorrect errors")) return 1;
        iop.runEeCycles(8u * 131072u);
        if (!expect(iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) && alarm.count == 0u,
                    "Cancelled or rejected thread alarm fired after its original deadline")) return 1;
    }

    // Zero delays clamp to 100us; the clock pointer's high word must not be truncated to a short delay.
    for (const uint64_t ticks : {uint64_t{0u}, uint64_t{1u} << 32u})
    {
        iop.reset();
        writeThreadAlarmIrx(host, 0x100u, ThreadAlarmCase::OneShot, ticks);
        const auto module = iop.loadModuleBuffer(0x100u);
        ThreadAlarmProbe alarm{};
        std::array<uint32_t, 2> clock{};
        iop.runEeCycles(8u * 1024u);
        if (!expect(module.handled && module.moduleId > 0 && module.startResult == 2 &&
                    iop.readMemory(threadAlarmClockAddress, clock.data(), sizeof(clock)) &&
                    clock[0] == (ticks == 0u ? 3686u : 0u) && clock[1] == static_cast<uint32_t>(ticks >> 32u) &&
                    iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) &&
                    alarm.setResult == 0u && alarm.count == 0u, "Thread alarm ran before its clamped/64-bit deadline")) return 1;
        iop.runEeCycles(8u * 65536u);
        const uint32_t expected = ticks == 0u ? 1u : 0u;
        if (!expect(iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) && alarm.count == expected &&
                    (expected == 0u || (alarm.argument == threadAlarmArgument && alarm.gp == blockingRpcGp)),
                    "One-shot alarm missed its deadline, repeated, or truncated the 64-bit clock")) return 1;
    }

    for (const bool slowCallback : {false, true})
    {
        iop.reset();
        writeThreadAlarmIrx(host, 0x100u, ThreadAlarmCase::Repeat, slowCallback ? 3686u : 0u);
        const auto repeatModule = iop.loadModuleBuffer(0x100u);
        ThreadAlarmProbe repeatAlarm{};
        iop.runEeCycles(8u * 1024u);
        if (!expect(repeatModule.handled && repeatModule.moduleId > 0 && repeatModule.startResult == 2 &&
                    iop.readMemory(threadAlarmProbeAddress, &repeatAlarm, sizeof(repeatAlarm)) &&
                    repeatAlarm.setResult == 0u && repeatAlarm.count == 0u,
                    "Repeating alarm fired before its first deadline")) return 1;
        for (uint32_t expected = 1u; expected <= 3u; ++expected)
        {
            const uint64_t before = iop.debugSnapshot().emulatorInstructions;
            if (expected == 1u || !slowCallback)
                iop.runEeCycles(8u * 4096u);
            else // the callback took longer than its interval: the next one comes as soon as the IOP goes on
                for (const uint64_t now = iop.debugSnapshot().emulatorCycles; iop.debugSnapshot().emulatorCycles == now;)
                    iop.runEeCycles(8u);
            if (!expect(iop.readMemory(threadAlarmProbeAddress, &repeatAlarm, sizeof(repeatAlarm)) &&
                        repeatAlarm.count == expected && repeatAlarm.argument == threadAlarmArgument &&
                        repeatAlarm.gp == blockingRpcGp && repeatAlarm.threadId == 0u &&
                        iop.debugSnapshot().emulatorInstructions - before < 6500u,
                        "Repeat alarm missed its minimum interval, recursively drained, or used callback completion time")) return 1;
        }
        iop.runEeCycles(8u * 16384u);
        if (!expect(iop.readMemory(threadAlarmProbeAddress, &repeatAlarm, sizeof(repeatAlarm)) && repeatAlarm.count == 3u,
                    "Zero callback return did not terminate the repeating alarm")) return 1;
    }

    // Unstopped positive control, module-stop, then reset: each starts with an overdue masked alarm.
    for (uint32_t lifecycle = 0u; lifecycle < 3u; ++lifecycle)
    {
        iop.reset();
        writeThreadAlarmIrx(host, 0x100u, ThreadAlarmCase::Masked);
        const auto module = iop.loadModuleBuffer(0x100u);
        ThreadAlarmProbe alarm{};
        iop.runEeCycles(8u * 8192u);
        if (!expect(module.handled && module.moduleId > 0 && module.startResult == 2 &&
                    iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) && alarm.setResult == 0u &&
                    alarm.suspendResult == 0u && alarm.savedMask == 1u && alarm.count == 0u,
                    "Thread alarm escaped CpuSuspendIntr before interrupt resume")) return 1;
        if (lifecycle == 2u)
        {
            iop.reset();
            // Reuse the exact callback/argument identity and code addresses after reset.
            writeThreadAlarmIrx(host, 0x100u, ThreadAlarmCase::OneShot, uint64_t{1u} << 32u);
            const auto afterReset = iop.loadModuleBuffer(0x100u);
            iop.runEeCycles(8u * 16384u);
            if (!expect(afterReset.handled && afterReset.moduleId > 0 && afterReset.startResult == 2 &&
                        iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) &&
                        alarm.setResult == 0u && alarm.count == 0u,
                        "Reset retained an old alarm identity or dispatched its stale deadline")) return 1;
            continue;
        }
        if (lifecycle == 1u)
        {
            int32_t stop = -1;
            if (!expect(iop.stopModule(module.moduleId, &stop) && stop == 0,
                        "Could not stop the module owning a masked thread alarm")) return 1;
        }
        // Another module resumes interrupts without overwriting the stopped callback or its probe.
        writeThreadAlarmResumeIrx(host, 0x2000u);
        const auto resumed = iop.loadModuleBuffer(0x2000u);
        uint32_t resumeResult = 0xFFFFFFFFu;
        iop.runEeCycles(8u * 16384u);
        if (!expect(resumed.handled && resumed.moduleId > 0 && resumed.startResult == 2 &&
                    iop.readMemory(sifDmaResumeProbeAddress, &resumeResult, sizeof(resumeResult)) && resumeResult == 0u &&
                    iop.readMemory(threadAlarmProbeAddress, &alarm, sizeof(alarm)) &&
                    alarm.count == (lifecycle == 0u ? 1u : 0u) &&
                    (lifecycle != 0u || (alarm.argument == threadAlarmArgument && alarm.gp == blockingRpcGp)),
                    "Interrupt resume lost/repeated an alarm or dispatched a stopped module's callback")) return 1;
    }

    iop.reset();
    constexpr uint32_t rpcSid = 0xF00DCAFEu;
    writeRpcServerIrx(host, 0x100u);
    const ModuleLoadResult rpcModule = iop.loadModuleBuffer(0x100u);
    if (!expect(rpcModule.handled && rpcModule.startResult == 0,
                "Synthetic RPC server IRX did not start")) return 1;
    if (!expect(iop.debugSnapshot().emulatorRpcServers == 1u,
                "Registered RPC server count mismatch")) return 1;
    if (!expect(iop.canBindRpc(rpcSid),
                "Emulator did not expose the SID registered by the IRX")) return 1;

    iop.reset();
    if (!expect(!iop.canBindRpc(rpcSid),
                "IOP reset did not remove the registered RPC server")) return 1;

    constexpr uint32_t lotrSoundSid = 0x00012345u;
    writeRpcServerIrx(host, 0x100u, lotrSoundSid);
    const ModuleLoadResult physicalSoundModule = iop.loadModuleBuffer(0x100u);
    if (!expect(physicalSoundModule.handled && physicalSoundModule.startResult == 0,
                "Synthetic physical sound RPC server did not start")) return 1;

    const uint32_t soundHandler[] = {
        0x3C020001u, // lui v0, 1
        0x34420400u, // ori v0, v0, 0x400 (registered server buffer)
        0x03E00008u, // jr ra
        0x00000000u, // nop
    };
    if (!expect(iop.writeMemory(0x00010300u, soundHandler, sizeof(soundHandler)),
                "Could not install the physical sound RPC handler")) return 1;
    constexpr uint32_t soundPayload = 0x1234ABCDu;
    std::memcpy(host.guest.data() + 0x800u, &soundPayload, sizeof(soundPayload));
    RpcRequest soundRequest{};
    soundRequest.sid = lotrSoundSid;
    soundRequest.send = {0x800u, sizeof(soundPayload)};
    soundRequest.receive = {0x900u, sizeof(soundPayload)};
    const uint64_t soundInstructionsBefore = iop.debugSnapshot().emulatorInstructions;
    const RpcResult soundResult = iop.handleRpc(soundRequest);
    uint32_t soundResponse = 0u;
    std::memcpy(&soundResponse, host.guest.data() + 0x900u, sizeof(soundResponse));
    if (!expect(soundResult.handled && soundResponse == soundPayload,
                "Physical sound RPC did not return its own payload")) return 1;
    if (!expect(iop.debugSnapshot().emulatorInstructions > soundInstructionsBefore,
                "Sound RPC did not execute the physical IOP handler")) return 1;

    const uint32_t rawSource=iop.allocateMemory(64u,16u);
    if (!expect(rawSource!=0u && iop.hasEmulatedRpcServer(lotrSoundSid),
                "Physical RPC source allocation/server lookup failed")) return 1;
    for(uint32_t source:{rawSource,rawSource|0x80000000u,0x00010400u,0x00010402u}){
        const std::array<uint32_t,4> payload{0x11223344u,0x89ABCDEFu,0xDEADC0DEu,0x76543210u};
        if(!expect(iop.writeMemory(source,payload.data(),sizeof(payload)),"IOP RPC source write failed"))return 1;
        auto expectedGuest=host.guest;
        std::memcpy(expectedGuest.data()+0x900u,payload.data(),sizeof(payload));
        soundRequest.send={0xFFFFFFFFu,sizeof(payload)}; // Must never be read as EE memory.
        soundRequest.receive={0x900u,sizeof(payload)};
        const auto before=iop.debugSnapshot().emulatorInstructions;
        const auto rawResult=iop.handleRpcFromIopBuffer(soundRequest,source);
        if(!expect(rawResult.handled&&host.guest==expectedGuest&&iop.debugSnapshot().emulatorInstructions>before,
                   "IOP-source RPC touched unrelated EE memory, failed overlap/alias copying, or skipped guest execution"))return 1;
    }
    soundRequest.send.size=4u;
    const auto beforeRejected=host.guest;
    const auto rejectedInstructions=iop.debugSnapshot().emulatorInstructions;
    if(!expect(!iop.handleRpcFromIopBuffer(soundRequest,0x1FFFFEu).handled&&host.guest==beforeRejected&&
               iop.debugSnapshot().emulatorInstructions==rejectedInstructions,
               "Out-of-bounds IOP-source RPC was executed or wrote EE memory"))return 1;
    soundRequest.sid=0xDEADBEEFu;
    if(!expect(!iop.handleRpcFromIopBuffer(soundRequest,rawSource).handled&&!iop.hasEmulatedRpcServer(soundRequest.sid),
               "Missing physical server became an HLE/generic success"))return 1;
    if(!expect(iop.freeMemory(rawSource),"IOP RPC source cleanup failed"))return 1;

    constexpr uint32_t relocatableRpcSid = 0xA11CE001u;
    writeRelocatableRpcServerIrx(host, 0x100u);
    const ModuleLoadResult relocatableRpcModule = iop.loadModuleBuffer(0x100u);
    if (!expect(relocatableRpcModule.handled && relocatableRpcModule.startResult == 0,
                "Relocatable RPC server IRX did not start")) return 1;
    if (!expect(iop.canBindRpc(relocatableRpcSid),
                "R_MIPS_26 did not relocate a symbol-less IRX import call")) return 1;

    RpcRequest relocatableRequest{};
    relocatableRequest.sid = relocatableRpcSid;
    relocatableRequest.receive = {0x800u, sizeof(uint32_t)};
    const uint64_t rpcInstructionsBefore = iop.debugSnapshot().emulatorInstructions;
    const RpcResult relocatableRpcResult = iop.handleRpc(relocatableRequest);
    const uint64_t rpcInstructions = iop.debugSnapshot().emulatorInstructions - rpcInstructionsBefore;
    if (!expect(relocatableRpcResult.handled,
                "Relocatable IRX RPC handler was not dispatched")) return 1;
    if (!expect(rpcInstructions < 100u,
                "R_MIPS_HI16/LO16 did not relocate the IRX RPC handler")) return 1;
    uint32_t relocatedGpData = 0u;
    std::memcpy(&relocatedGpData, host.guest.data() + relocatableRequest.receive.address,
                sizeof(relocatedGpData));
    if (!expect(relocatedGpData == 0x47505250u,
                "Physical RPC callback did not inherit the registering module's GP")) return 1;

    iop.reset();
    writeExportProviderIrx(host, 0x100u);
    const ModuleLoadResult exportProvider = iop.loadModuleBuffer(0x100u);
    if (!expect(exportProvider.handled && exportProvider.startResult == 0,
                "Synthetic export provider did not register")) return 1;
    writeExportConsumerIrx(host, 0x500u);
    const ModuleLoadResult exportConsumer = iop.loadModuleBuffer(0x500u);
    if (!expect(exportConsumer.handled && exportConsumer.startResult == 0x42,
                "IRX export ordinal was shifted by implicit function slots")) return 1;

    iop.reset();
    constexpr uint32_t eeSource = 0x100u;
    constexpr uint32_t iopBuffer = 0x500u;
    constexpr uint32_t eeDestination = 0x900u;
    const uint32_t transferPayload = 0x53494621u; // "SIF!"
    std::memcpy(host.guest.data() + eeSource, &transferPayload, sizeof(transferPayload));
    if (!expect(iop.writeMemory(iopBuffer, &transferPayload, sizeof(transferPayload)),
                "Could not initialize physical IOP memory")) return 1;
    iop.onSifTransfer({
        SifTransferKind::SetDma,
        SifTransferPhase::AfterCopy,
        eeSource,
        iopBuffer,
        sizeof(transferPayload),
    });
    std::memset(host.guest.data() + iopBuffer, 0, sizeof(transferPayload));
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        iopBuffer,
        eeDestination,
        sizeof(transferPayload),
    });
    uint32_t stagedIopPayload = 0u;
    std::memcpy(&stagedIopPayload, host.guest.data() + iopBuffer, sizeof(stagedIopPayload));
    if (!expect(stagedIopPayload == 0u,
                "SIF notification aliased physical IOP memory into EE RAM")) return 1;
    uint32_t physicalIopPayload = 0u;
    if (!expect(iop.readMemory(iopBuffer, &physicalIopPayload, sizeof(physicalIopPayload)) &&
                    physicalIopPayload == transferPayload,
                "SIF notification corrupted physical IOP memory")) return 1;

    iop.reset();
    constexpr uint32_t sifDmaDestination = 0xC00u;
    writeSifDmaIrx(host, 0x100u);
    const ModuleLoadResult sifDmaModule = iop.loadModuleBuffer(0x100u);
    uint32_t sifDmaPayload = 0u;
    std::memcpy(&sifDmaPayload, host.guest.data() + sifDmaDestination,
                sizeof(sifDmaPayload));
    if (!expect(sifDmaModule.handled && sifDmaModule.startResult == -1,
                "sceSifDmaStat did not report the synchronous transfer as complete")) return 1;
    if (!expect(sifDmaPayload == 0x53494621u,
                "IOP sceSifSetDma did not copy the payload into EE memory")) return 1;

    struct DmaCompletionTestCase { SifDmaCompletionCase scenario; bool submitFromWorker; };
    const DmaCompletionTestCase dmaCompletionCases[] = {
        {SifDmaCompletionCase::Callback, false}, {SifDmaCompletionCase::Callback, true},
        {SifDmaCompletionCase::NullCallback, false}, {SifDmaCompletionCase::InvalidSource, false},
        {SifDmaCompletionCase::InvalidDestination, false},
    };
    for (const auto &test : dmaCompletionCases)
    {
        iop.reset();
        writeSifDmaCompletionIrx(host, 0x100u, test.scenario, test.submitFromWorker);
        const auto payload = sifDmaCompletionPayload();
        std::fill(host.guest.begin() + sifDmaCompletionEeDestination - 16u,
                  host.guest.begin() + sifDmaCompletionEeDestination + payload.size() + 16u, 0xCDu);
        auto expectedGuest = host.guest;
        const bool rejected = test.scenario == SifDmaCompletionCase::InvalidSource ||
                              test.scenario == SifDmaCompletionCase::InvalidDestination;
        const bool completionExpected = test.scenario == SifDmaCompletionCase::Callback;
        if (!rejected)
            std::memcpy(expectedGuest.data() + sifDmaCompletionEeDestination, payload.data(), payload.size());
        host.dmaCompletionWatchAddress = sifDmaCompletionEeDestination;
        host.dmaCompletionWatchSize = payload.size();
        host.dmaCompletionWatchValid = true;
        host.dmaCompletionObservedPayloads.clear();
        const auto completionModule = iop.loadModuleBuffer(0x100u);
        SifDmaCompletionProbe completionProbe{};
        if (!expect(iop.readMemory(sifDmaCompletionProbeAddress, &completionProbe, sizeof(completionProbe)),
                    "Could not read the ordinal-32 completion probe")) return 1;
        if (!expect(completionModule.handled && completionModule.moduleId > 0 && completionModule.startResult == 2 &&
                    completionProbe.initializerCompleted == 1u && iop.debugSnapshot().emulatorInstructions >= 24u,
                    "sceSifSetDmaIntr MIPS initializer did not complete its completion/event path")) return 1;
        if (!expect(rejected ? completionProbe.dmaId == 0u
                             : static_cast<int32_t>(completionProbe.dmaId) > 0 && completionProbe.dmaId != 0x6BADu,
                    "sceSifSetDmaIntr returned a wrong DMA id or substituted the callback return value")) return 1;
        if (!expect(host.guest == expectedGuest,
                    "Ordinal-32 DMA copied a wrong payload, touched EE guards, or partially committed a rejected chain")) return 1;
        if (!expect(completionProbe.submitGpAfter == sifDmaCompletionGp && completionProbe.submitT1After == sifDmaCompletionT1,
                    "DMA completion clobbered the submitting CPU context")) return 1;
        if (completionExpected)
        {
            if (!expect(completionProbe.callbackCount == 1u && completionProbe.callbackUserdata == sifDmaCompletionUserdata &&
                        completionProbe.callbackCookie == sifDmaCompletionCookie && completionProbe.callbackGp == sifDmaCompletionGp &&
                        completionProbe.callbackSp != 0u && completionProbe.callbackSignalResult == 0u,
                        "Ordinal-32 completion did not execute exactly once with its userdata and original GP")) return 1;
            if (!expect(completionProbe.waitEntered == 1u && completionProbe.waitResult == 0u && completionProbe.eventBits == 1u,
                        "DMA completion callback did not satisfy WaitEventFlag with the expected result bits")) return 1;
            if (!expect(host.dmaCompletionWatchValid && host.dmaCompletionObservedPayloads.size() == 1u &&
                        std::equal(payload.begin(), payload.end(), host.dmaCompletionObservedPayloads.front().begin()),
                        "DMA completion callback ran before its EE payload was committed")) return 1;
            if (test.submitFromWorker && !expect(completionProbe.workerId > 0u && completionProbe.workerStartResult == 0u &&
                                                completionProbe.callbackSawWait == 1u,
                        "Worker DMA did not wake the initializer after it entered its event wait")) return 1;
        }
        else if (!expect(completionProbe.callbackCount == 0u && host.dmaCompletionObservedPayloads.empty() &&
                         completionProbe.waitResult == static_cast<uint32_t>(-418) && completionProbe.eventBits == 0u,
                         "Rejected DMA/null completion invoked a callback or signaled its event")) return 1;

        // Flush any accidentally duplicated/deferred completion; successful and rejected transfers stay stable.
        const uint32_t expectedCallbacks = completionExpected ? 1u : 0u;
        const uint64_t completionInstructions = iop.debugSnapshot().emulatorInstructions;
        iop.runEeCycles(8u * 4096u);
        if (!expect(iop.readMemory(sifDmaCompletionProbeAddress, &completionProbe, sizeof(completionProbe)) &&
                    completionProbe.callbackCount == expectedCallbacks &&
                    host.dmaCompletionObservedPayloads.size() == expectedCallbacks && host.guest == expectedGuest &&
                    iop.debugSnapshot().emulatorInstructions - completionInstructions < 1024u,
                    "Ordinal-32 completion repeated, fired after rejection, or wrote EE memory after completion")) return 1;
        host.dmaCompletionWatchSize = 0u;
        host.dmaCompletionObservedPayloads.clear();
    }

    iop.reset();
    writeSifDmaLifecycleIrx(host, 0x100u, SifDmaLifecycleCase::InterruptMask);
    const auto lifecyclePayload = sifDmaCompletionPayload();
    std::fill(host.guest.begin() + sifDmaCompletionEeDestination - 16u,
              host.guest.begin() + sifDmaCompletionEeDestination + lifecyclePayload.size() + 16u, 0xCDu);
    auto maskedExpectedGuest = host.guest;
    std::memcpy(maskedExpectedGuest.data() + sifDmaCompletionEeDestination,
                lifecyclePayload.data(), lifecyclePayload.size());
    const auto maskedDmaModule = iop.loadModuleBuffer(0x100u);
    SifDmaLifecycleProbe lifecycleProbe{};
    if (!expect(iop.readMemory(sifDmaLifecycleProbeAddress, &lifecycleProbe, sizeof(lifecycleProbe)) &&
                maskedDmaModule.handled && maskedDmaModule.moduleId > 0 && maskedDmaModule.startResult == 2 &&
                lifecycleProbe.initializerCompleted == 1u && static_cast<int32_t>(lifecycleProbe.dmaIdA) > 0 &&
                lifecycleProbe.savedMask == 1u && lifecycleProbe.suspendResult == 0u && lifecycleProbe.resumeResult == 0u,
                "Interrupt-masked ordinal-32 initializer did not submit DMA and restore its original interrupt state")) return 1;
    if (!expect(lifecycleProbe.beforeResumeFirst == 0u && lifecycleProbe.beforeResumeLast == 0u,
                "sceSifSetDmaIntr completion ran while CpuSuspendIntr was active")) return 1;
    if (!expect(lifecycleProbe.afterResume == 1u && lifecycleProbe.callbackCountA == 1u &&
                lifecycleProbe.callbackCountB == 0u && lifecycleProbe.callbackStage == 2u &&
                lifecycleProbe.callbackACompleted == 1u && lifecycleProbe.callbackArgumentA == sifDmaCompletionUserdata &&
                lifecycleProbe.callbackGpA == sifDmaCompletionGp && host.guest == maskedExpectedGuest,
                "Resuming interrupts did not deliver exactly one completion with its saved context and committed EE payload")) return 1;
    iop.runEeCycles(8u * 4096u);
    if (!expect(iop.readMemory(sifDmaLifecycleProbeAddress, &lifecycleProbe, sizeof(lifecycleProbe)) &&
                lifecycleProbe.callbackCountA == 1u && lifecycleProbe.callbackCountB == 0u && host.guest == maskedExpectedGuest,
                "Interrupt-resumed DMA completion repeated or changed EE memory later")) return 1;

    // Positive control first: the same nested B must execute if its owning module is not stopped.
    for (bool stopBeforeResume : {false, true})
    {
        iop.reset();
        writeSifDmaLifecycleIrx(host, 0x100u, SifDmaLifecycleCase::NestedCompletion);
        writeSifDmaInterruptResumeIrx(host, 0x2000u);
        std::fill(host.guest.begin() + sifDmaCompletionEeDestination - 16u,
                  host.guest.begin() + sifDmaCompletionEeDestination + 0x100u + lifecyclePayload.size() + 16u, 0xCDu);
        auto nestedExpectedGuest = host.guest;
        std::memcpy(nestedExpectedGuest.data() + sifDmaCompletionEeDestination,
                    lifecyclePayload.data(), lifecyclePayload.size());
        std::memcpy(nestedExpectedGuest.data() + sifDmaCompletionEeDestination + 0x100u,
                    lifecyclePayload.data(), lifecyclePayload.size());
        const auto nestedDmaModule = iop.loadModuleBuffer(0x100u);
        if (!expect(iop.readMemory(sifDmaLifecycleProbeAddress, &lifecycleProbe, sizeof(lifecycleProbe)) &&
                    nestedDmaModule.handled && nestedDmaModule.moduleId > 0 && nestedDmaModule.startResult == 2 &&
                    lifecycleProbe.initializerCompleted == 1u && lifecycleProbe.callbackACompleted == 1u &&
                    lifecycleProbe.callbackCountA == 1u && lifecycleProbe.callbackCountB == 0u &&
                    static_cast<int32_t>(lifecycleProbe.dmaIdA) > 0 && static_cast<int32_t>(lifecycleProbe.dmaIdB) > 0 &&
                    lifecycleProbe.dmaIdA != lifecycleProbe.dmaIdB && lifecycleProbe.savedMask == 1u &&
                    lifecycleProbe.suspendResult == 0u && lifecycleProbe.callbackArgumentA == sifDmaCompletionUserdata &&
                    lifecycleProbe.callbackGpA == sifDmaCompletionGp && host.guest == nestedExpectedGuest,
                    "Callback A did not genuinely submit nested DMA B and leave its completion pending while masked")) return 1;
        iop.runEeCycles(8u * 4096u);
        if (!expect(iop.readMemory(sifDmaLifecycleProbeAddress, &lifecycleProbe, sizeof(lifecycleProbe)) &&
                    lifecycleProbe.callbackCountA == 1u && lifecycleProbe.callbackCountB == 0u && host.guest == nestedExpectedGuest,
                    "Nested DMA completion escaped its interrupt-suspended cancellation barrier")) return 1;
        if (stopBeforeResume)
        {
            int32_t nestedStopResult = -1;
            if (!expect(iop.stopModule(nestedDmaModule.moduleId, &nestedStopResult) && nestedStopResult == 0 &&
                        iop.debugSnapshot().emulatorLoadedModules == 0u,
                        "Could not stop the module owning pending callback B")) return 1;
        }
        // Resume via a different real MIPS initializer; no reset or overwrite of B's code/data can mask a stale dispatch.
        const auto resumeModule = iop.loadModuleBuffer(0x2000u);
        uint32_t resumeResult = 0xFFFFFFFFu;
        if (!expect(resumeModule.handled && resumeModule.moduleId > 0 && resumeModule.startResult == 2 &&
                    iop.readMemory(sifDmaResumeProbeAddress, &resumeResult, sizeof(resumeResult)) && resumeResult == 0u,
                    "Separate interrupt-resume initializer did not complete")) return 1;
        iop.runEeCycles(8u * 4096u);
        const uint32_t expectedB = stopBeforeResume ? 0u : 1u;
        if (!expect(iop.readMemory(sifDmaLifecycleProbeAddress, &lifecycleProbe, sizeof(lifecycleProbe)) &&
                    lifecycleProbe.callbackCountA == 1u && lifecycleProbe.callbackCountB == expectedB &&
                    lifecycleProbe.callbackArgumentB == (stopBeforeResume ? 0u : sifDmaLifecycleUserdataB) &&
                    lifecycleProbe.callbackGpB == (stopBeforeResume ? 0u : sifDmaCompletionGp) && host.guest == nestedExpectedGuest,
                    stopBeforeResume ? "Stopped module's queued ordinal-32 callback B still executed after interrupt resume"
                                     : "Unstopped nested callback B was lost, repeated, or received the wrong saved context")) return 1;
        iop.runEeCycles(8u * 4096u);
        if (!expect(iop.readMemory(sifDmaLifecycleProbeAddress, &lifecycleProbe, sizeof(lifecycleProbe)) &&
                    lifecycleProbe.callbackCountA == 1u && lifecycleProbe.callbackCountB == expectedB && host.guest == nestedExpectedGuest,
                    "Nested DMA callback repeated or survived module-stop cancellation on a later pump")) return 1;
    }

    iop.reset();
    writeVblankSchedulingIrx(host, 0x100u);
    const ModuleLoadResult vblankModule = iop.loadModuleBuffer(0x100u);
    if (!expect(vblankModule.handled && vblankModule.startResult == 0,
                "Synthetic VBlank scheduling IRX did not start")) return 1;
    iop.runEeCycles(8u * 4096u);
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        0x00010400u,
        0x1000u,
        sizeof(uint32_t),
    });
    uint32_t lowPriorityMarker = 0u;
    if (!expect(iop.readMemory(0x00010400u, &lowPriorityMarker, sizeof(lowPriorityMarker)),
                "Could not read the IOP scheduling marker")) return 1;
    if (!expect(lowPriorityMarker == 1u,
                "WaitVblankEnd returned immediately and starved a lower-priority IOP thread")) return 1;

    {
        // Both processors run from one crystal: what a call from the EE takes on the IOP is waited for afterwards.
        constexpr uint64_t eeField = 4915299u;
        constexpr uint64_t iopField = (36'864'000ull * 1001ull + 30'000ull) / 60'000ull;
        // The IOP follows the EE in steps, and is brought up to the EE's moment when the EE does something to it, like this read.
        const auto clock = [&iop]
        {
            uint32_t word = 0u;
            (void)iop.readMemory(0x100u, &word, sizeof(word));
            return iop.debugSnapshot().emulatorCycles;
        };
        iop.reset();
        iop.runEeCycles(8u * 1000u);
        if (!expect(1000u - iop.debugSnapshot().emulatorCycles < 32u, "The IOP was further behind the EE than one step")) return 1;
        if (!expect(clock() == 1000u, "The IOP's clock did not follow the EE's")) return 1;
        writeVblankSchedulingIrx(host, 0x100u, 4u);
        if (!expect(iop.loadModuleBuffer(0x100u).startResult == 0, "Counting VBlank IRX did not start")) return 1;
        const uint64_t afterCall = clock();
        if (!expect(afterCall > 1000u, "A module start took no IOP time")) return 1;
        iop.runEeCycles(8u * (afterCall - 1000u));
        if (!expect(clock() == afterCall, "The IOP ran on although it was ahead of the EE")) return 1;
        iop.runEeCycles(8u * 100u);
        if (!expect(clock() == afterCall + 100u, "The IOP did not go on when the EE had caught up")) return 1;

        // One wake for every field of the EE, right after its start, however long this goes on.
        const auto wakes = [&iop]
        {
            uint32_t count = 0u;
            (void)iop.readMemory(0x00010404u, &count, sizeof(count));
            return count;
        };
        iop.vblankStarted(eeField);
        iop.runEeCycles(eeField); // the wait that began before the first report
        const uint32_t base = wakes();
        for (uint32_t i = 0u; i < 2000u; ++i)
        {
            iop.vblankStarted(eeField);
            iop.runEeCycles(8000u);
            const uint32_t early = wakes();
            iop.runEeCycles(eeField - 8000u);
            if (!expect(early == base + 1u + i && wakes() == early, "A thread did not wake once at the start of the EE's field")) return 1;
        }

        // A call of more than a field: the IOP waits for one field, not for all of it.
        const uint64_t beforeLong = clock();
        writeVblankSchedulingIrx(host, 0x100u, 4u, true);
        if (!expect(iop.loadModuleBuffer(0x100u).startResult == 0, "Slow VBlank IRX did not start")) return 1;
        const uint64_t afterLong = clock();
        if (!expect(afterLong > beforeLong + iopField, "Three waits for the vertical blank took less than a field")) return 1;
        iop.runEeCycles(8u * (iopField + 100u));
        if (!expect(clock() == afterLong + 100u, "After a long call the IOP stood still for another time than one field")) return 1;
    }

    {
        // A call as on the console: it only starts, and the IOP works on it while the EE's clock goes on. Both clocks stay together
        // however long it takes, everything else on the IOP goes on, and the next call for the same thread waits for its turn.
        constexpr uint64_t eeField = 4915299u;
        iop.reset();
        host.sent.clear();
        writeSlowServerIrx(host, 0x100u);
        if (!expect(iop.loadModuleBuffer(0x100u).startResult == 2 && iop.canBindRpc(slowServerSid), "Slow server IRX did not start")) return 1;
        uint64_t ee = iop.debugSnapshot().emulatorCycles * 8u;
        iop.runEeCycles(ee); // the EE catches up with the module's start
        const auto counted = [&iop]
        {
            uint32_t count = 0u;
            (void)iop.readMemory(0x00010404u, &count, sizeof(count));
            return count;
        };
        const auto call = [&](uint32_t function, uint32_t receive, uint32_t id)
        {
            const uint32_t argument = 0xA0000000u + function;
            RpcRequest request{};
            request.sid = slowServerSid; request.function = function;
            request.send = {0u, sizeof(argument)}; request.receive = {receive, 12u};
            return iop.writeMemory(0x00010680u, &argument, sizeof(argument)) &&
                   iop.startRpcFromIopBuffer(request, 0x00010680u, {48u, 0u, 0x80000008u, 0u, 0u, id});
        };
        std::memset(host.guest.data() + 0x900u, 0xA5, 0x40u);
        iop.vblankStarted(eeField, 0u);
        const uint32_t base = counted();
        const uint64_t before = iop.debugSnapshot().emulatorCycles;
        if (!expect(call(5u, 0x900u, 71u) && call(2u, 0x920u, 72u), "A call was not taken")) return 1;
        uint32_t untouched = 0u;
        std::memcpy(&untouched, host.guest.data() + 0x900u, sizeof(untouched));
        if (!expect(iop.debugSnapshot().emulatorCycles == before && host.sent.empty() && untouched == 0xA5A5A5A5u,
                    "A call ran before the EE's clock went on")) return 1;
        uint64_t now = 0u;
        const auto runTo = [&](uint64_t to) { iop.runEeCycles(to - now); now = to; };
        for (uint32_t field = 1u; field <= 20u; ++field)
        {
            // The EE reports the start of a field late and never at the same place. The IOP does not depend on that.
            const uint64_t start = field * eeField, late = (field * 7919u) % 6000u;
            runTo(start + late);
            iop.vblankStarted(eeField, late);
            runTo(start + 8000u);
            const uint64_t behind = 8u * before + now - 8u * iop.debugSnapshot().emulatorCycles;
            if (!expect(behind < 256u, "The clocks of the two processors went apart")) return 1; // the IOP follows in steps
            if (!expect(counted() - base == field, "Not one wake for each field, right after its start")) return 1;
            if (!expect(host.sent.size() == (field >= 7u ? 2u : field >= 5u ? 1u : 0u), "An answer came at the wrong time")) return 1;
        }
        std::array<uint32_t, 3> first{}, second{};
        std::memcpy(first.data(), host.guest.data() + 0x900u, sizeof(first));
        std::memcpy(second.data(), host.guest.data() + 0x920u, sizeof(second));
        if (!expect(host.sent.size() == 2u && host.sent[0][5] == 71u && host.sent[1][5] == 72u && host.sent[0][2] == 0x80000008u,
                    "The answers did not come one after the other with the numbers of their calls")) return 1;
        if (!expect(first[1] - base == 5u && second[1] - base == 7u, "The second call did not wait for the first one")) return 1;

        // A handler that ends without returning gives no answer. The EE waits for ever, as it would on the console.
        iop.reset();
        host.sent.clear(); host.logs.clear();
        writeBlockingRpcIrx(host, 0x100u, true, true, 8u);
        if (!expect(iop.loadModuleBuffer(0x100u).startResult == 2, "Tail-exit RPC fixture did not start")) return 1;
        RpcRequest request{};
        request.sid = blockingRpcSid;
        if (!expect(iop.startRpcFromIopBuffer(request, 0u, {48u, 0u, 0x80000008u}), "The call was not taken")) return 1;
        iop.runEeCycles(8u * 1'000'000u);
        if (!expect(host.sent.empty() && std::any_of(host.logs.begin(), host.logs.end(),
                        [](const std::string &line) { return line.find("rpc-call-failed") != std::string::npos; }),
                    "A handler that did not return gave an answer, or nobody said so")) return 1;
        request.sid = 0x12345678u;
        if (!expect(!iop.startRpcFromIopBuffer(request, 0u, {}), "A call for a server that does not exist was taken")) return 1;
    }

    {
        // Two servers at once, a module start beside the EE, and a reset and the end of the program in the middle of calls.
        constexpr uint64_t eeField = 4915299u;
        struct Clock
        {
            IopSubsystem &iop;
            uint64_t field = 0u;
            void toField(uint64_t last)
            {
                for (; field < last; ++field)
                {
                    iop.runEeCycles(eeField - (field == 0u ? 0u : 8000u));
                    iop.vblankStarted(eeField, 0u);
                    iop.runEeCycles(8000u);
                }
            }
        };
        const auto call = [](IopSubsystem &target, uint32_t sid, uint32_t fields, uint32_t receive, uint32_t id)
        {
            RpcRequest request{};
            request.sid = sid; request.function = fields; request.receive = {receive, 12u};
            return target.startRpcFromIopBuffer(request, 0u, {48u, 0u, 0x80000008u, 0u, 0u, id});
        };
        const auto startServers = [&](IopSubsystem &target)
        {
            writeSlowServerIrx(host, 0x100u, true);
            const bool started = target.loadModuleBuffer(0x100u).startResult == 2 && target.canBindRpc(slowServerSid) && target.canBindRpc(secondServerSid);
            target.runEeCycles(target.debugSnapshot().emulatorCycles * 8u);
            target.vblankStarted(eeField, 0u);
            host.sent.clear();
            return started;
        };
        iop.reset();
        if (!expect(startServers(iop), "Two slow servers did not start")) return 1;
        Clock clock{iop};
        // Five fields and then one for the first server, two for the second: all three calls come in one moment.
        if (!expect(call(iop, slowServerSid, 5u, 0x900u, 1u) && call(iop, secondServerSid, 2u, 0x920u, 2u) && call(iop, slowServerSid, 1u, 0x940u, 3u),
                    "A call was not taken")) return 1;
        const std::array<size_t, 7> answers{0u, 0u, 1u, 1u, 1u, 2u, 3u};
        for (uint64_t field = 1u; field < answers.size(); ++field)
        {
            clock.toField(field);
            if (!expect(host.sent.size() == answers[field], "Two servers did not work side by side, or one took two calls at once")) return 1;
        }
        if (!expect(host.sent[0][5] == 2u && host.sent[1][5] == 1u && host.sent[2][5] == 3u, "The answers came in another order")) return 1;

        host.sent.clear();
        if (!expect(call(iop, slowServerSid, 4u, 0x900u, 4u), "A call was not taken")) return 1;
        clock.toField(clock.field + 2u);
        if (!expect(iop.rpcRunning(slowServerSid) && !iop.rpcRunning(secondServerSid), "The running call was not known")) return 1;
        iop.reset();
        Clock afterReset{iop};
        afterReset.toField(6u);
        if (!expect(!iop.rpcRunning(slowServerSid) && host.sent.empty(), "A call from before a reset went on")) return 1;

        // The start function waits for three vertical blanks. The answer comes when it has returned, and the EE's clock never stood still.
        iop.reset();
        writeVblankSchedulingIrx(host, 0x100u, 4u, true);
        std::vector<uint8_t> image(host.guest.begin() + 0x100, host.guest.begin() + 0x800);
        std::memset(host.guest.data() + 0x900u, 0xA5, 8u);
        if (!expect(iop.writeMemory(0x80000u, image.data(), image.size()), "No room for the module's image")) return 1;
        iop.vblankStarted(eeField, 0u);
        Clock starting{iop};
        if (!expect(iop.startModuleIopBuffer(0x80000u, "one", 4u, {0x900u, 8u}, {48u, 0u, 0x80000008u, 0u, 0u, 7u}), "A module start was not taken")) return 1;
        starting.toField(2u);
        if (!expect(host.sent.empty(), "A module start was answered before its start function had returned")) return 1;
        starting.toField(3u);
        std::array<int32_t, 2> result{};
        std::memcpy(result.data(), host.guest.data() + 0x900u, sizeof(result));
        if (!expect(host.sent.size() == 1u && host.sent[0][5] == 7u && result[0] > 0 && result[1] == 0, "A module start had no answer or a wrong one")) return 1;
        std::fill(image.begin(), image.end(), uint8_t{0x55});
        (void)iop.writeMemory(0x90000u, image.data(), image.size());
        (void)iop.startModuleIopBuffer(0x90000u, nullptr, 0u, {0x900u, 8u}, {48u, 0u, 0x80000008u, 0u, 0u, 8u});
        starting.toField(4u);
        std::memcpy(result.data(), host.guest.data() + 0x900u, sizeof(result));
        if (!expect(host.sent.size() == 2u && host.sent[1][5] == 8u && result[0] < 0, "What is no module had no answer with an error")) return 1;

        host.sent.clear();
        {
            IopSubsystem closed(host);
            if (!expect(startServers(closed) && call(closed, slowServerSid, 9u, 0x900u, 1u) && call(closed, slowServerSid, 9u, 0x920u, 2u) &&
                            call(closed, secondServerSid, 9u, 0x940u, 3u), "A call was not taken")) return 1;
            Clock{closed}.toField(3u);
        }
        if (!expect(host.sent.empty(), "A call was answered after the end")) return 1;
        iop.reset();
    }

    iop.reset();
    host.logs.clear();
    writeMcmanRegistrationIrx(host, 0x100u);
    const ModuleLoadResult mcmanRegistration = iop.loadModuleBuffer(0x100u);
    if (mcmanRegistration.startResult != 2)
    {
        std::cerr << "MCMAN synthetic start result: " << mcmanRegistration.startResult << '\n';
        for (const auto &message : host.logs)
            std::cerr << message << '\n';
    }
    if (!expect(mcmanRegistration.handled && mcmanRegistration.startResult == 2,
                "MCMAN callback registration or IOMAN AddDrv/DelDrv lifecycle failed")) return 1;
    const bool emittedUnhandledImport = std::any_of(
        host.logs.begin(), host.logs.end(),
        [](const std::string &message) { return message.find("unhandled import") != std::string::npos; });
    if (!expect(!emittedUnhandledImport,
                "MCMAN registration still emitted an unhandled IOP import")) return 1;

    iop.reset();
    host.logs.clear();
    writeCdvdLifecycleIrx(host, 0x100u);
    const ModuleLoadResult cdvdLifecycle = iop.loadModuleBuffer(0x100u);
    if (!expect(cdvdLifecycle.handled && cdvdLifecycle.startResult == 0,
                "CDVD init or callback replacement semantics failed")) return 1;
    const bool emittedUnhandledCdvdImport = std::any_of(
        host.logs.begin(), host.logs.end(),
        [](const std::string &message) { return message.find("unhandled import cdvdman") != std::string::npos; });
    if (!expect(!emittedUnhandledCdvdImport,
                "CDVD lifecycle still emitted an unhandled IOP import")) return 1;

    iop.reset();
    writeCdvdLifecycleIrx(host, 0x100u);
    const ModuleLoadResult cdvdAfterReset = iop.loadModuleBuffer(0x100u);
    if (!expect(cdvdAfterReset.handled && cdvdAfterReset.startResult == 0,
                "IOP reset did not clear the CDVD callback")) return 1;

    iop.reset();
    const auto uniqueSuffix = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path virtualCdRoot =
        std::filesystem::temp_directory_path() /
        ("ps2x-iop-cdvd-" + std::to_string(uniqueSuffix));
    std::error_code cdRootError;
    std::filesystem::create_directory(virtualCdRoot, cdRootError);
    if (!expect(!cdRootError, "Could not create the virtual-CD test directory")) return 1;
    host.cdRoot = virtualCdRoot.string();
    writeCdvdPvdReadIrx(host, 0x100u);
    const ModuleLoadResult cdvdPvdRead = iop.loadModuleBuffer(0x100u);
    iop.runEeCycles(4096u);
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        0x000101C0u,
        0x1000u,
        sizeof(uint32_t),
    });
    uint32_t cdvdCallbackReason = 0u;
    if (!expect(iop.readMemory(0x000101C0u, &cdvdCallbackReason, sizeof(cdvdCallbackReason)),
                "Could not read the physical CDVD callback result")) return 1;
    host.cdRoot.clear();
    std::filesystem::remove(virtualCdRoot, cdRootError);
    if (!expect(cdvdPvdRead.handled && cdvdPvdRead.startResult == 0,
                "CDVD did not expose the extracted CD root as an ISO9660 PVD")) return 1;
    if (!expect(cdvdCallbackReason == 1u,
                "CDVD read completion did not invoke the registered guest callback")) return 1;

    iop.reset();
    host.logs.clear();
    writeCdvdSeekIrx(host, 0x100u);
    const ModuleLoadResult cdvdSeek = iop.loadModuleBuffer(0x100u);
    iop.runEeCycles(4096u);
    iop.onSifTransfer({
        SifTransferKind::GetOtherData,
        SifTransferPhase::BeforeCopy,
        0x000101C0u,
        0x1100u,
        sizeof(uint32_t),
    });
    uint32_t cdvdSeekCallbackReason = 0u;
    if (!expect(iop.readMemory(0x000101C0u, &cdvdSeekCallbackReason, sizeof(cdvdSeekCallbackReason)),
                "Could not read the physical CDVD callback result")) return 1;
    if (!expect(cdvdSeek.handled && cdvdSeek.startResult == 1,
                "sceCdSeek did not accept a valid LBN")) return 1;
    if (!expect(cdvdSeekCallbackReason == 4u,
                "sceCdSeek completion did not invoke the registered callback")) return 1;
    const bool emittedUnhandledSeek = std::any_of(
        host.logs.begin(), host.logs.end(),
        [](const std::string &message)
        { return message.find("unhandled import cdvdman:7") != std::string::npos; });
    if (!expect(!emittedUnhandledSeek,
                "sceCdSeek still emitted an unhandled IOP import")) return 1;

    iop.reset();
    const uint32_t lowBlock=iop.allocateMemory(256u,64u);
    const uint32_t highBlock=iop.allocateMemoryHigh(512u,64u);
    const uint32_t secondHigh=iop.allocateMemoryHigh(256u,64u);
    if (!expect(lowBlock!=0u && highBlock==0x1EFE00u && secondHigh==0x1EFD00u &&
                lowBlock+256u<=secondHigh, "high IOP allocation overlapped or ignored last-fit order")) return 1;
    const std::array<uint32_t,4> highPattern={0x12345678u,0xAABBCCDDu,0x88776655u,0xDEADBEEFu};
    std::array<uint32_t,4> highReadback{};
    if (!expect(iop.writeMemory(highBlock,highPattern.data(),sizeof(highPattern)) &&
                iop.readMemory(highBlock,highReadback.data(),sizeof(highReadback)) && highReadback==highPattern,
                "high allocation has no valid private RAM backing")) return 1;
    if (!expect(iop.freeMemory(highBlock) && iop.allocateMemoryHigh(512u,64u)==highBlock,
                "high allocator did not reuse a freed upper gap")) return 1;
    if (!expect(iop.allocateMemoryHigh(0u,64u)==0u && iop.allocateMemoryHigh(0xFFFFFFFFu,64u)==0u &&
                iop.allocateMemoryHigh(128u,3u)==0u && iop.allocateMemoryHigh(0xD0000u,64u)==0u,
                "high allocator accepted an invalid size/alignment or overlapping allocation")) return 1;

    iop.reset();
    writeMinimalIrx(host,0x100u);
    const uint32_t iopImage=iop.allocateMemory(0x1000u,64u);
    if (!expect(iopImage!=0u && iop.writeMemory(iopImage,host.guest.data()+0x100u,0x1000u),
                "Could not stage synthetic IRX in private IOP RAM")) return 1;
    std::memset(host.guest.data()+0x100u,0,4u);
    const auto fromIop=iop.loadModuleIopBuffer(iopImage);
    if (!expect(fromIop.handled && fromIop.moduleId==1 && fromIop.startResult==7 &&
                iop.debugSnapshot().emulatorLoadedModules==1u && iop.debugSnapshot().emulatorInstructions>=5u,
                "Private IOP-buffer loader aliased the EE source or failed to execute the real module")) return 1;
    const auto invalidIopImage=iop.loadModuleIopBuffer(0x1FFFF0u);
    if (!expect(invalidIopImage.moduleId<0 && iop.debugSnapshot().emulatorLoadedModules==1u,
                "Truncated IOP image was accepted or fabricated a module")) return 1;

    std::cout << "ps2xIOP emulator smoke tests, high-heap and private-buffer loader regressions passed\n";
    return 0;
}
