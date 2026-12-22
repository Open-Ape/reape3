#include "cards/card_image.h"
#include "cards/card_session.h"
#include "ps2x/iop/card_resident.h"
#include "cards/journal.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <process.h>
#include <windows.h>

namespace fs = std::filesystem;
using namespace ps2x::iop;
using namespace ps2x::cards;

static void require(bool ok, const char *why)
{
    if (!ok)
        throw std::runtime_error(why);
}

int wmain(int argc, wchar_t **argv) try
{
    if (argc == 2)
    {
        auto image = CardImage::open(argv[1], 0);
        nand::Page page{};
        page[527] = 0x39;
        require(image && image->programPage(*nand::PageIndex::from(16), page) == CardStore::Error::None, "program");
        require(image->eraseBlock(*nand::BlockIndex::from(1)) == CardStore::Error::None, "erase");
        require(image->programPage(*nand::PageIndex::from(15), page) == CardStore::Error::None, "program survivor");
        ExitProcess(0); // Deliberately skip C++ shutdown.
    }
    const auto root = fs::temp_directory_path() / ("reape3-card-test-" + std::to_string(GetCurrentProcessId()));
    require(fs::create_directory(root), "create isolated profile");
    const auto path = root / "slot1.ps2";
    {
        iop_test::Host host;
        ps2x::iop::IopSubsystem iop(host);
        ps2x::cards::CardSession session(iop);
        _wputenv_s(L"PS2X_CARD_PROFILE", L"");
        session.startConfigured();
        require(iop.debugSnapshot().emulatorLoadedModules == 0, "no profile installed a resident");
        require(!session.start(root, false) && !fs::exists(path), "missing media created implicitly");
        require(!iop.setResident({1, 2, 3}), "invalid resident accepted");
    }
    {
        auto image = CardImage::create(root, 0);
        require(image && fs::file_size(path) == 0x840000, "exact raw image size");
        require(!CardImage::open(root, 0) && !CardImage::create(root, 0), "exclusive lease");
    }
    {
        iop_test::Host host;
        IopSubsystem iop(host);
        CardSession session(iop);
        require(!session.start(root, true) && CardImage::open(root, 0), "failed slot 2 leaked slot 1");
        require(iop.setResident(cardResident()) && !session.start(root, false) && CardImage::open(root, 0),
                "duplicate provider did not fail setup or leaked lease");
    }
    {
        iop_test::Host host;
        IopSubsystem iop(host);
        CardSession session(iop);
        _wputenv_s(L"PS2X_CARD_PROFILE", root.c_str());
        _wputenv_s(L"PS2X_CARD_SLOT2", L"");
        session.startConfigured();
        require(!CardImage::open(root, 0) && iop.debugSnapshot().emulatorLoadedModules == 1,
                "configured startup did not install one resident and acquire the lease");
        iop.reset();
        require(iop.debugSnapshot().emulatorLoadedModules == 1, "missing resident after reset");
        require(session.finish() && CardImage::open(root, 0), "failed to release profile");
        iop.reset();
        require(iop.debugSnapshot().emulatorLoadedModules == 0, "shutdown reinstalled resident");
        _wputenv_s(L"PS2X_CARD_PROFILE", L"");
    }
    {
        auto image = CardImage::open(root, 0);
        nand::Page data;
        require(image && image->readPage(*nand::PageIndex::from(16383), data) == CardStore::Error::None &&
                data.front() == 255 && data.back() == 255, "reopen last erased page");
    }
    require(_wspawnl(_P_WAIT, argv[0], argv[0], root.c_str(), nullptr) == 0, "crash writer");
    {
        auto image = CardImage::open(root, 0);
        nand::Page page{};
        require(image && image->readPage(*nand::PageIndex::from(15), page) == CardStore::Error::None &&
                page.back() == 0x39 && page.front() == 0, "durable program after process exit");
        require(image->readPage(*nand::PageIndex::from(16), page) == CardStore::Error::None &&
                page.back() == 0xFF && page.front() == 0xFF, "durable erase after process exit");
    }
    const auto wal = root / "slot1.ps2.wal";
    std::ofstream(wal, std::ios::binary | std::ios::app).write("torn", 4);
    {
        auto image = CardImage::open(root, 0);
        require(image && fs::exists(root / "slot1.ps2.wal.torn"), "save torn append and replay complete prefix");
        require(image->checkpoint(), "checkpoint");
        require(!image->exportCopy(root / "slot1.ps2"), "export cannot overwrite");
        require(image->exportCopy(root / "copy.ps2"), "export verified independent image");
    }
    {
        std::ifstream raw(path, std::ios::binary);
        raw.seekg(16 * 528 - 1);
        require(raw.get()==0x39 && raw.get()==255, "raw media checkpointed");
    }
    require(fs::file_size(root / "copy.ps2")==0x840000 && CardImage::open(root, 0), "reopen new generation");
    {
        auto image = CardImage::open(root, 0);
        nand::Page page{};
        require(image && image->programPage(*nand::PageIndex::from(2), page) == CardStore::Error::None &&
                image->checkpoint(), "second checkpoint");
        require(image->eraseBlock(*nand::BlockIndex::from(0)) == CardStore::Error::None, "third generation");
        // Simulate an interrupted scratch write before the transition is published.
        const auto pending = root / "slot1.ps2.wal.next";
        require(!fs::exists(pending), "no stale transition");
        std::ofstream(root / "slot1.ps2.next") << "conflict";
        require(!image->checkpoint(), "never replace an unverified scratch file");
    }
    {
        std::ifstream backup(root / "slot1.ps2.backup",std::ios::binary);
        backup.seekg(2*528);
        require(backup.get()==0, "last clean backup follows in-session checkpoints");
    }
    fs::remove(root / "slot1.ps2.next");
    {
        auto image = CardImage::open(root, 0);
        require(image && image->checkpoint(), "retry after conflict");
    }
    require(!CardImage::create(root, 0), "no replacement on create");
    fs::create_hard_link(path, root / "alias");
    require(!CardImage::open(root, 0), "reject linked image");
    fs::remove(root / "alias");
    fs::resize_file(path, 8388608);
    require(!CardImage::open(root, 0) && fs::file_size(path) == 8388608, "never repair data-only images");
    for (bool replaced : {false,true})
    {
        const auto profile = root / (replaced ? "post-swap" : "pre-swap");
        const auto base = profile / "slot1.ps2";
        const auto next = profile / "slot1.ps2.next";
        {
            auto image = CardImage::create(profile, 0);
            nand::Page bytes{};
            require(image && image->programPage(*nand::PageIndex::from(6), bytes) == CardStore::Error::None,
                    "before interrupted transition");
        }
        {
            std::vector<uint8_t> replayed(nand::imageSize, 255);
            auto lock = win::file(profile / "slot1.ps2.lock", OPEN_EXISTING);
            Journal journal;
            require(lock && journal.attach(base, lock, replayed, false) && journal.transition(replayed),
                    "stage validated transition");
            auto pending = win::file(next, CREATE_NEW);
            require(pending && win::write(pending,replayed), "stage image");
        }
        if (replaced)
            require(ReplaceFileW(base.c_str(), next.c_str(), nullptr, 0, nullptr, nullptr) != FALSE, "image rename");
        {
            auto image = CardImage::open(profile, 0);
            nand::Page bytes{};
            require(image && image->readPage(*nand::PageIndex::from(6), bytes) == CardStore::Error::None &&
                    bytes.front() == 0 && image->checkpoint() && !fs::exists(profile / "slot1.ps2.wal.next"),
                    "recover before and after image rename");
        }
        require(CardImage::open(profile,0) != nullptr, "reopen recovered generation");
        std::fstream origin(profile / "slot1.ps2.original", std::ios::binary | std::ios::out | std::ios::in);
        origin.put('x');
        origin.close();
        require(!CardImage::open(profile,0), "damaged original cannot be a trusted rollback point");
    }
    const auto bad = root / "corrupt";
    {
        auto image = CardImage::create(bad,0);
        nand::Page bytes{};
        for (unsigned page : {1u, 2u})
            require(image && image->programPage(*nand::PageIndex::from(page), bytes) == CardStore::Error::None,
                    "append records for interior corruption");
    }
    const auto log = bad / "slot1.ps2.wal";
    const auto length = fs::file_size(log);
    std::fstream edit(log, std::ios::binary | std::ios::in | std::ios::out);
    edit.seekp(155);
    edit.put('x');
    edit.close();
    require(!CardImage::open(bad,0) && fs::file_size(log) == length && !fs::exists(bad / "slot1.ps2.wal.torn"),
            "preserve interior corruption");
    fs::remove_all(root);
    std::cout << "card image tests passed\n";
    return 0;
}
catch (const std::exception &e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
