// Opt-in SCUS_975.01 integration. Only freshly provisioned disposable profiles.
#include "cards/card_session.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <process.h>

namespace
{
    using namespace iop_test;
    using namespace ps2x::cards;
    namespace fs = std::filesystem;

    constexpr uint32_t sid = 0x80000400, packet = 0x1000, info = 0x2000;
    constexpr uint32_t source = 0x3000, destination = 0x4003, listing = 0x5000;

    std::vector<uint8_t> readFile(const fs::path &path)
    {
        std::ifstream file(path, std::ios::binary);
        require(file.good(), "cannot open fixture");
        std::vector<uint8_t> bytes(static_cast<size_t>(fs::file_size(path)));
        require(file.read(reinterpret_cast<char *>(bytes.data()), bytes.size()).good(), "short read");
        return bytes;
    }

    struct GuestCard
    {
        Host host;
        IopSubsystem iop{host};
        CardSession session{iop};
        uint32_t port = 0;

        void load(const fs::path &modules, bool resident = true)
        {
            iop.reset();
            require(iop.debugSnapshot().emulatorLoadedModules == unsigned(resident), "wrong resident count");
            for (const auto *name : {"sio2man.irx", "mcman.irx", "mcserv.irx"})
            {
                host.file = readFile(modules / name);
                const auto loaded = iop.loadModule(std::string("cdrom0:\\") + name);
                if (loaded.moduleId <= 0 || (loaded.startResult != 0 && loaded.startResult != 2))
                    throw std::runtime_error(std::string("failed guest start for ") + name +
                        " (" + std::to_string(loaded.startResult) + ")");
                host.file.clear();
            }
            require(iop.hasEmulatedRpcServer(sid), "no physical MCSERV server");
            require(rpc(0xFE, 0) == 0 && host.word(0x804) == 0x210 && host.word(0x808) == 0x230,
                    "wrong MCSERV/MCMAN versions");
        }

        int32_t rpc(uint32_t function, uint32_t bytes)
        {
            auto req = request(sid, function, 16);
            req.send = {packet, bytes};
            host.fill(req.receive.address, req.receive.size);
            const auto reply = iop.handleRpc(req);
            require(reply.handled && reply.resultAddress == req.receive.address && reply.signalCompletion &&
                    host.cardCalls.empty(), "missing normal guest reply or host card call");
            return static_cast<int32_t>(host.word(req.receive.address));
        }

        int32_t descriptor(uint32_t function, int32_t fd = 0, uint32_t size = 0, uint32_t offset = 0,
                           uint32_t origin = 0, uint32_t buffer = 0, uint32_t parameter = 0)
        {
            const uint32_t words[] = {static_cast<uint32_t>(fd), port, 0, size, offset, origin, buffer, parameter};
            host.fill(packet, 48, 0);
            require(host.writeGuest(packet, words, sizeof(words)), "descriptor staging");
            if (function == 6)
                std::copy_n(host.guest.begin() + source + 3, 13, host.guest.begin() + packet + 32);
            return rpc(function, 48);
        }

        int32_t named(uint32_t function, const char *name, uint32_t flags, uint32_t count = 0)
        {
            const uint32_t words[] = {port, 0, flags, count, count ? listing : 0};
            host.fill(packet, 1044, 0);
            require(host.writeGuest(packet, words, sizeof(words)) &&
                    host.writeGuest(packet + sizeof(words), name, std::strlen(name) + 1), "name staging");
            return rpc(function, 1044);
        }

        void checkInfo(int32_t status, bool empty = false)
        {
            const auto query = [&] {
                host.fill(info, 192);
                return descriptor(1, 0, 1, 1, 1, 0, info);
            };
            auto result = query();
            if (result == -1 && status == 0)
                result = query();
            if (result != status)
                throw std::runtime_error("GetInfo port " + std::to_string(port) + " expected " +
                    std::to_string(status) + " returned " + std::to_string(result) + " type " +
                    std::to_string(host.word(info)) + " format " + std::to_string(host.word(info + 144)));
            require(host.word(info) == (status == -11 ? 0u : 2u) &&
                    host.word(info + 144) == unsigned(status == 0), "wrong card type or format");
            if (empty)
                require(host.word(info + 4) == 8000, "wrong empty cluster count");
        }

        void create()
        {
            require(named(2, "/roundtrip", 0x40) == 0, "mkdir");
            const auto fd = named(2, "/roundtrip/test.bin", 0x203);
            require(fd >= 0, "open for writing");
            for (unsigned i = 0; i < 37; ++i)
                host.guest[source + 3 + i] = static_cast<uint8_t>(i + port * 64);
            require(descriptor(6, fd, 24, 0, 13, source + 16) == 37, "split write");
            require(descriptor(10, fd) == 0 && descriptor(3, fd) == 0, "flush and close");
        }

        void verify()
        {
            host.fill(listing - 16, 96);
            require(named(13, "/roundtrip/test.bin", 0, 1) == 1 && host.word(listing + 16) == 37,
                    "single directory entry");
            for (unsigned i = 0; i < 16; ++i)
                require(host.guest[listing - 16 + i] == 0xCC && host.guest[listing + 64 + i] == 0xCC,
                        "directory guards");
            const auto fd = named(2, "/roundtrip/test.bin", 1);
            require(fd >= 0, "reopen for reading");
            host.fill(destination - 16, 70);
            host.fill(info, 192);
            require(descriptor(5, fd, 38, 0, 0, destination, info) == 37, "short read at EOF");
            require(descriptor(3, fd) == 0, "close reader");
            // This unaligned short read fits entirely in the EE completion
            // packet. Validate the destination and extent before copying it.
            require(host.word(info) == 37 && !host.word(info + 4) && host.word(info + 8) == destination,
                    "bad unaligned read completion");
            require(host.writeGuest(destination, host.guest.data() + info + 16, 37), "apply read completion");
            for (unsigned i = 0; i < 37; ++i)
                require(host.guest[destination + i] == i + port * 64, "readback mismatch");
            for (unsigned i = 0; i < 16; ++i)
                require(host.guest[destination - 16 + i] == 0xCC && host.guest[destination + 37 + i] == 0xCC,
                        "readback guards");
        }

        void rejectWithoutCallback()
        {
            // Invoke the guest setter with null, then retry after a full reset
            // and fresh disc driver registration. Leave both devices intact.
            constexpr uint32_t base = 0x100000;
            Irx client(base);
            client.words(0, {0x27BDFFE8, 0xAFBF0014, 0x0C000000 | ((base + 0x54) >> 2), 0x00002021,
                             0x8FBF0014, 0x00001021, 0x27BD0018, 0x03E00008, 0});
            client.words(0x40, {0x41E00000, 0, 0x103, 0x72636573, 0x006E616D,
                                0x03E00008, 0x24000004, 0, 0});
            client.install(host);
            require(iop.loadModuleBuffer(0x1000).startResult == 0, "clear handler");
            checkInfo(-11);
        }

        void format()
        {
            checkInfo(-2);
            require(descriptor(16) == 0, "guest format failed");
            checkInfo(0, true);
        }
    };
}

int wmain(int argc, wchar_t **argv) try
{
    const auto *modules = _wgetenv(L"PS2X_TEST_IOP_MODULES");
    if (!modules || !*modules)
    {
        std::cout << "SKIP: set PS2X_TEST_IOP_MODULES to the title's extracted IOP module directory\n";
        return 77;
    }
    const bool cold = argc == 3 && std::wstring_view(argv[1]) == L"--cold";
    const bool formatOnly = argc == 3 && std::wstring_view(argv[1]) == L"--format-new";
    require(argc == 1 || cold || formatOnly, "bad arguments");
    const auto id = cold ? std::stoi(argv[2]) : _getpid();
    const auto root = formatOnly ? fs::path(argv[2]) :
        fs::temp_directory_path() / ("reape3-guest-test-" + std::to_string(id));
    if (!cold)
    {
        require(root.is_absolute() && fs::create_directory(root), "create isolated profile");
        for (unsigned slot = 0; slot < 2; ++slot)
            require(CardImage::create(root, slot) != nullptr, "new disposable card");
    }
    const auto first = root / "slot1.ps2", second = root / "slot2.ps2";
    const auto clean = [&] {
        for (const auto &path : {first, second})
            require(fs::file_size(path.wstring() + L".wal") == 96, "pending journal data");
    };
    if (!cold && !formatOnly)
    {
        GuestCard disconnected;
        disconnected.load(modules, false);
        disconnected.checkInfo(-11);
        const auto erased = readFile(first);
        GuestCard rejected;
        require(rejected.session.start(root, true), "negative session");
        rejected.load(modules);
        rejected.rejectWithoutCallback();
        rejected.load(modules);
        rejected.checkInfo(-2);
        rejected.port = 1;
        rejected.checkInfo(-2);
        rejected.iop.mountCard(1, nullptr);
        rejected.checkInfo(-11);
        rejected.port = 0;
        require(rejected.descriptor(1, 0, 1, 1, 1, 0, info) == 0 &&
                rejected.host.word(info) == 2 && rejected.host.word(info + 144) == 0,
                "other socket lost its cached erased-card state");
        require(rejected.session.finish() && readFile(first) == erased && readFile(second) == erased,
                "rejection changed an erased card");
        clean();
        std::cout << "PASS rejected GetInfo, unchanged images and journals\n";
    }
    for (unsigned slot : {0u, 1u})
    {
        const auto &other = slot ? first : second;
        const auto before = readFile(other);
        GuestCard card;
        require(card.session.start(root, true), "session startup");
        card.load(modules);
        card.port = slot;
        if (!cold)
        {
            card.format();
            if (!formatOnly)
                card.create();
        }
        else
            card.checkInfo(0);
        if (!formatOnly)
            card.verify();
        if (cold)
        {
            card.port = 1 - slot;
            card.checkInfo(0);
            card.verify();
            card.port = slot;
            card.checkInfo(0);
            card.verify();
        }
        require(card.session.finish() && readFile(other) == before, "other socket changed or checkpoint failed");
        clean();
        std::cout << "PASS " << (cold ? "cold read" : formatOnly ? "format" : "format and round trip")
                  << " on socket " << slot + 1 << std::endl;
    }
    if (!cold && !formatOnly)
    {
        const auto left = readFile(first), right = readFile(second);
        const auto quoted = L"\"" + std::wstring(argv[0]) + L"\"";
        require(_wspawnl(_P_WAIT, argv[0], quoted.c_str(), L"--cold", std::to_wstring(id).c_str(), nullptr) == 0,
                "cold process failed");
        require(readFile(first) == left && readFile(second) == right, "read changed checkpoint");
        clean();
        fs::remove_all(root);
    }
    return 0;
}
catch (const std::exception &error)
{
    std::cerr << "FAIL " << error.what() << '\n';
    return 1;
}
