#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/iop_types.h"
#include "../../ps2xRuntime/src/lib/ps2_iop_transport.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// Explicit comparison only. Both routes use an isolated profile.
namespace
{
    namespace fs = std::filesystem;

    constexpr uint32_t kCardSid = 0x80000400u;
    constexpr uint32_t kSend = 0x00100000u;
    constexpr uint32_t kRecv = 0x00102000u;
    constexpr uint32_t kEndParam = 0x00103000u;
    constexpr uint32_t kTable = 0x00104000u;
    constexpr uint32_t kSource = 0x00105003u; // deliberately not 16-byte aligned, as libmc sees it
    constexpr uint32_t kReadBack = 0x00106000u;
    constexpr uint32_t kDirEntryBytes = 64u;

    void require(bool value, const std::string &message)
    {
        if (!value)
            throw std::runtime_error(message);
    }

    void write32(uint8_t *ram, uint32_t address, uint32_t value) { std::memcpy(ram + address, &value, 4); }
    uint32_t read32(const uint8_t *ram, uint32_t address)
    {
        uint32_t value = 0u;
        std::memcpy(&value, ram + address, 4);
        return value;
    }

    // A real IOP module whose start routine registers an RPC server on the memory-card SID,
    // standing in for the disc's MCSERV (same fixture shape as ae3_sif_wire_regression).
    void loadPhysicalCardServer(PS2Runtime *runtime, uint8_t *ram, R5900Context *ctx)
    {
        constexpr uint32_t base = 0x180000u, stub = base + 0x74u;
        std::array<uint8_t, 0x420> image{};
        auto word = [&](size_t off, uint32_t v) { std::memcpy(image.data() + off, &v, 4); };
        auto half = [&](size_t off, uint16_t v) { std::memcpy(image.data() + off, &v, 2); };
        image[0] = 0x7F; image[1] = 'E'; image[2] = 'L'; image[3] = 'F'; image[4] = image[5] = image[6] = 1;
        half(16, 2); half(18, 8); word(20, 1); word(24, base); word(28, 52); half(40, 52); half(42, 32); half(44, 1);
        word(52, 1); word(56, 0x100); word(60, base); word(64, base); word(68, 0x310); word(72, 0x500); word(76, 7); word(80, 4);
        const uint32_t code[] = {0x27BDFFE0u, 0xAFBF001Cu, 0x3C040018u, 0x34840200u,
                                 0x3C050000u | (kCardSid >> 16u), 0x34A50000u | (kCardSid & 0xFFFFu),
                                 0x3C060018u, 0x34C60300u, 0x3C070018u, 0x34E70400u, 0xAFA00010u, 0xAFA00014u, 0xAFA00018u,
                                 0x0C000000u | ((stub >> 2u) & 0x03FFFFFFu), 0u, 0x8FBF001Cu, 0x00001021u, 0x27BD0020u, 0x03E00008u, 0u};
        const uint32_t imports[] = {0x41E00000u, 0u, 0x101u, 0x63666973u, 0x646Du, 0x03E00008u, 0x24000011u, 0u, 0u};
        const uint32_t handler[] = {0x3C020018u, 0x34420400u, 0x03E00008u, 0u};
        std::memcpy(image.data() + 0x100, code, sizeof(code));
        std::memcpy(image.data() + 0x160, imports, sizeof(imports));
        std::memcpy(image.data() + 0x400, handler, sizeof(handler));
        const uint32_t staging = runtime->allocateIopMemory(static_cast<uint32_t>(image.size()), 16u);
        require(staging && runtime->writeIopMemory(staging, image.data(), image.size()), "physical card IRX staging failed");
        const auto loaded = PS2IopTransport::loadIopBuffer(runtime, ram, ctx, staging, nullptr, 0u);
        require(loaded.handled && loaded.moduleId > 0 && loaded.startResult == 0, "physical card IRX did not start");
        require(PS2IopTransport::canBindRpc(runtime, kCardSid), "physical card IRX did not register the memory-card SID");
    }

    struct Card
    {
        PS2Runtime *runtime;
        uint8_t *ram;
        R5900Context *ctx;

        int32_t rpc(uint32_t function, uint32_t sendBytes, uint32_t receiveBytes = 4u)
        {
            write32(ram, kRecv, 0xCCCCCCCCu);
            ps2x::iop::RpcRequest request{};
            request.sid = kCardSid;
            request.function = function;
            request.send = {kSend, sendBytes};
            request.receive = {kRecv, receiveBytes};
            require(PS2IopTransport::handleRpc(runtime, ram, ctx, request).handled, "card RPC was not handled");
            return static_cast<int32_t>(read32(ram, kRecv));
        }

        // XMCSERV name packet: port, slot, flags, maxent, pointer, name[1024].
        int32_t named(uint32_t function, const char *name, uint32_t flags = 0u, uint32_t maxEntries = 0u, uint32_t pointer = 0u)
        {
            std::memset(ram + kSend, 0, 1044u);
            write32(ram, kSend + 8u, flags);
            write32(ram, kSend + 12u, maxEntries);
            write32(ram, kSend + 16u, pointer);
            std::strncpy(reinterpret_cast<char *>(ram + kSend + 20u), name, 1023u);
            return rpc(function, 1044u);
        }

        // XMCSERV descriptor packet: fd, port, slot, size, offset, origin, buffer, param, data[16].
        int32_t descriptor(uint32_t function, int32_t fd, uint32_t size, uint32_t offset, uint32_t origin,
                           uint32_t buffer, uint32_t parameter, const uint8_t *inlineData = nullptr)
        {
            std::memset(ram + kSend, 0, 48u);
            write32(ram, kSend, static_cast<uint32_t>(fd));
            write32(ram, kSend + 12u, size);
            write32(ram, kSend + 16u, offset);
            write32(ram, kSend + 20u, origin);
            write32(ram, kSend + 24u, buffer);
            write32(ram, kSend + 28u, parameter);
            if (inlineData)
                std::memcpy(ram + kSend + 32u, inlineData, 16u);
            return rpc(function, 48u);
        }

        // Entry name -> (attributes, size) for a sceMcGetDir listing.
        bool find(uint32_t count, const char *name, uint32_t &attributes, uint32_t &size) const
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint8_t *entry = ram + kTable + i * kDirEntryBytes;
                if (std::strncmp(reinterpret_cast<const char *>(entry + 32u), name, 32u) == 0)
                {
                    uint16_t attr = 0u;
                    std::memcpy(&attr, entry + 20u, 2);
                    attributes = attr;
                    size = read32(entry, 16u);
                    return true;
                }
            }
            return false;
        }
    };

    void setHostCardEnv(const char *value)
    {
#ifdef _WIN32
        _putenv_s("PS2X_HOST_MEMORY_CARD", value);
#else
        if (*value)
            setenv("PS2X_HOST_MEMORY_CARD", value, 1);
        else
            unsetenv("PS2X_HOST_MEMORY_CARD");
#endif
    }

    unsigned hostCardScenario(const fs::path &root)
    {
        setHostCardEnv("1");
        auto runtime = std::make_unique<PS2Runtime>();
        auto ctx = std::make_unique<R5900Context>();
        std::vector<uint8_t> ram(PS2_RAM_SIZE, 0);
        PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
        paths.mcRoot = root / "mc0";
        PS2Runtime::setIoPaths(paths);
        loadPhysicalCardServer(runtime.get(), ram.data(), ctx.get());
        Card card{runtime.get(), ram.data(), ctx.get()};
        unsigned cases = 0;

        // 1. The wire transport asks this before choosing the physical IOP-buffer path.
        require(!PS2IopTransport::hasEmulatedRpcServer(runtime.get(), kCardSid),
                "memory-card SID is still routed to the physical module (which has no card device behind it)");
        ++cases;

        // 2. Init must satisfy the game's libmc (FUN_004133a0): mcserv >= 0x20A and mcman >= 0x20E,
        //    otherwise sceMcInit fails and the game waits on "Checking MEMORY CARD" forever.
        std::memset(ram.data() + kSend, 0, 48u);
        require(card.rpc(0xFEu, 48u, 12u) == 0, "card init failed");
        require(read32(ram.data(), kRecv + 4u) >= 0x020Au && read32(ram.data(), kRecv + 8u) >= 0x020Eu,
                "card init reports driver versions the game's libmc rejects");
        ++cases;

        // 3. GetInfo: a formatted PS2 card is present.
        std::memset(ram.data() + kEndParam, 0xCC, 192u);
        require(card.descriptor(0x01u, 0, 1u, 1u, 1u, 0u, kEndParam) == 0, "GetInfo did not report a usable card");
        require(read32(ram.data(), kEndParam) == 2u && read32(ram.data(), kEndParam + 144u) == 1u &&
                    read32(ram.data(), kEndParam + 4u) != 0u,
                "GetInfo type/free/format do not describe a formatted PS2 card");
        ++cases;

        // 4. Create the save directory and a file, written the way libmc splits an unaligned buffer.
        require(card.named(0x02u, "/BASCUS-97501AE3", 0x40u) == 0, "save directory was not created");
        const int32_t fd = card.named(0x02u, "/BASCUS-97501AE3/save.bin", 0x203u);
        require(fd > 0, "save file was not created");
        std::array<uint8_t, 37> payload{};
        for (size_t i = 0; i < payload.size(); ++i)
            payload[i] = static_cast<uint8_t>(0x40u + i);
        std::memcpy(ram.data() + kSource, payload.data(), payload.size());
        const uint32_t aligned = ((kSource - 1u) & 0xFFFFFFF0u) + 16u;
        const uint32_t prefix = aligned - kSource;
        std::array<uint8_t, 16> inlineData{};
        std::memcpy(inlineData.data(), payload.data(), prefix);
        require(card.descriptor(0x06u, fd, static_cast<uint32_t>(payload.size()) - prefix, 0u, prefix, aligned, 0u,
                                inlineData.data()) == static_cast<int32_t>(payload.size()),
                "write did not store the inline prefix plus the aligned body");
        require(card.descriptor(0x03u, fd, 0u, 0u, 0u, 0u, 0u) == 0, "close failed");
        ++cases;

        // 5. The directory listing must show what is on the card (it used to return zero entries).
        std::memset(ram.data() + kTable, 0xEE, 16u * kDirEntryBytes);
        const int32_t rootCount = card.named(0x0Du, "/*", 0u, 16u, kTable);
        uint32_t attributes = 0u, size = 0u;
        require(rootCount >= 1 && card.find(static_cast<uint32_t>(rootCount), "BASCUS-97501AE3", attributes, size) &&
                    (attributes & 0x0020u) != 0u,
                "root listing does not contain the save directory");
        const int32_t saveCount = card.named(0x0Du, "/BASCUS-97501AE3/*", 0u, 16u, kTable);
        require(saveCount >= 1 && card.find(static_cast<uint32_t>(saveCount), "save.bin", attributes, size) &&
                    (attributes & 0x0010u) != 0u && size == payload.size(),
                "save directory listing does not contain the file with its size");
        ++cases;

        // 6. maxent bounds the table: one record, nothing after it.
        std::memset(ram.data() + kTable, 0xEE, 4u * kDirEntryBytes);
        require(card.named(0x0Du, "/BASCUS-97501AE3/*", 0u, 1u, kTable) == 1, "maxent=1 did not return exactly one entry");
        require(ram[kTable + kDirEntryBytes] == 0xEE && ram[kTable + 2u * kDirEntryBytes - 1u] == 0xEE,
                "listing wrote past maxent records");
        ++cases;

        // 7. Read it back through the card and from the host folder.
        const int32_t readFd = card.named(0x02u, "/BASCUS-97501AE3/save.bin", 0x01u);
        require(readFd > 0, "save file could not be reopened");
        std::memset(ram.data() + kReadBack, 0, 64u);
        require(card.descriptor(0x05u, readFd, static_cast<uint32_t>(payload.size()), 0u, 0u, kReadBack, kEndParam) ==
                        static_cast<int32_t>(payload.size()) &&
                    std::memcmp(ram.data() + kReadBack, payload.data(), payload.size()) == 0,
                "read did not return the bytes that were written");
        require(card.descriptor(0x03u, readFd, 0u, 0u, 0u, 0u, 0u) == 0, "close after read failed");
        std::ifstream hostFile(root / "mc0" / "BASCUS-97501AE3" / "save.bin", std::ios::binary);
        const std::vector<uint8_t> onDisk((std::istreambuf_iterator<char>(hostFile)), std::istreambuf_iterator<char>());
        require(onDisk.size() == payload.size() && std::memcmp(onDisk.data(), payload.data(), payload.size()) == 0,
                "the save is not in the host card folder");
        ++cases;
        return cases;
    }

    unsigned physicalRouteScenario(const fs::path &root)
    {
        // Opt-out: the physical module keeps its SID and nothing reaches the host folder.
        setHostCardEnv("0");
        auto runtime = std::make_unique<PS2Runtime>();
        auto ctx = std::make_unique<R5900Context>();
        std::vector<uint8_t> ram(PS2_RAM_SIZE, 0);
        PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
        paths.mcRoot = root / "mc0";
        PS2Runtime::setIoPaths(paths);
        loadPhysicalCardServer(runtime.get(), ram.data(), ctx.get());
        Card card{runtime.get(), ram.data(), ctx.get()};
        require(PS2IopTransport::hasEmulatedRpcServer(runtime.get(), kCardSid),
                "PS2X_HOST_MEMORY_CARD=0 did not keep the physical server");
        (void)card.named(0x02u, "/BASCUS-CONTROL", 0x40u);
        require(!fs::exists(root / "mc0" / "BASCUS-CONTROL"), "opt-out still wrote to the host card folder");
        setHostCardEnv("");
        return 1u;
    }
}

int main()
{
    std::error_code ec;
    const fs::path root = fs::temp_directory_path() / "ae3_host_memory_card_regression";
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    try
    {
        const PS2Runtime::IoPaths oldPaths = PS2Runtime::getIoPaths();
        unsigned cases = hostCardScenario(root);
        cases += physicalRouteScenario(root);
        PS2Runtime::setIoPaths(oldPaths);
        fs::remove_all(root, ec);
        std::cout << "PASS: " << cases
                  << " memory-card cases: card SID owned by a physical module is served from the host folder; init, "
                     "GetInfo, mkdir/open/write/close, GetDir with real entries and maxent bound, read-back, file on "
                     "disk; PS2X_HOST_MEMORY_CARD=0 keeps the physical route\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        fs::remove_all(root, ec);
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
