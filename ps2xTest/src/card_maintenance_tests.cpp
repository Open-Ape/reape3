#include "legacy_snapshot.h"
#include "cards/card_image.h"
#include "cards/win_file.h"

#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ps2x::cards;
namespace fs = std::filesystem;

static void require(bool ok, const char *why)
{
    if (!ok)
        throw std::runtime_error(why);
}

static std::string contents(const fs::path &path)
{
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

int wmain() try
{
    const auto temp = fs::temp_directory_path() / ("card-maintenance-" + std::to_string(GetCurrentProcessId()));
    require(fs::create_directory(temp), "isolated root");
    const auto root = temp / "custom";
    const auto second = temp / "custom_slot1";
    const auto snapshot = temp / "snapshot";
    require(secondSlot(temp / "MC0") == temp / "mc1" && secondSlot(root) == second &&
            secondSlot(root / "") == root / "mc1", "legacy slot mapping");
    const auto save = root / L"\u30bb\u30fc\u30d6";
    fs::create_directories(save / "empty");
    fs::create_directory(second);
    std::ofstream(save / "icon.sys", std::ios::binary).write("A\0B", 3);
    std::ofstream(save / "zero").close();
    std::ofstream(second / "other") << "other title";
    require(!snapshotLegacy(root, root / "nested") && !fs::exists(root / "nested"), "no overlap");
    fs::create_hard_link(second / "other", save / "linked");
    require(!snapshotLegacy(root, snapshot) && !fs::exists(snapshot), "reject links");
    fs::remove(save / "linked");
    for (const auto *bad : {L"card.ps2", L"\U0001f601", L"01234567890123456789012345678901"})
    {
        std::ofstream(save / bad) << "reject";
        require(!snapshotLegacy(root, snapshot) && !fs::exists(snapshot), "reject raw or unrepresentable names");
        fs::remove(save / bad);
    }
    {
        auto writer = win::file(second / "other", OPEN_EXISTING);
        require(writer && !snapshotLegacy(root, snapshot) && !fs::exists(snapshot), "reject busy slot two");
    }
    require(snapshotLegacy(root, snapshot), "snapshot both slots");
    const auto manifest = contents(snapshot / "inventory.tsv");
    require(manifest.find("835a815b8375") != std::string::npos && manifest.find("69636f6e2e737973") != std::string::npos &&
            manifest.find("2\tF") != std::string::npos && manifest.find("\tD\t") != std::string::npos &&
            manifest.find("e3b0c44298fc1c14") != std::string::npos, "CP932 names, second slot and empty entries");
    require(contents(snapshot / "2.bin") == std::string("A\0B",3) &&
            contents(snapshot / "4.bin") == "other title", "binary content");
    require((GetFileAttributesW((snapshot / "2.bin").c_str()) & FILE_ATTRIBUTE_READONLY) != 0, "immutable snapshot");
    std::ofstream(second / "other") << "newer";
    require(!snapshotLegacy(root, snapshot) && contents(snapshot / "4.bin") == "other title" &&
            contents(second / "other") == "newer", "no replacement or rollback");
    require(snapshotLegacy(temp / "none", temp / "empty") &&
            contents(temp / "empty" / "inventory.tsv").find("empty") != std::string::npos, "record empty inventory");
    const auto raw = temp / "selected.ps2";
    {
        auto scratch = CardImage::create(temp / "scratch", 0);
        ps2x::iop::nand::Page data{};
        data.back() = 0x5A;
        require(scratch && scratch->programPage(*ps2x::iop::nand::PageIndex::from(9), data) ==
                ps2x::iop::CardStore::Error::None && scratch->checkpoint() && scratch->exportCopy(raw),
                "generate isolated raw fixture");
    }
    const auto out = temp / "imported";
    {
        auto lock = win::file(raw, OPEN_EXISTING);
        require(lock && !CardImage::importCopy(raw, out) && !fs::exists(out), "busy import");
    }
    fs::create_hard_link(raw, temp / "alias.ps2");
    require(!CardImage::importCopy(raw, out) && !fs::exists(out), "linked import");
    fs::remove(temp / "alias.ps2");
    require(!CardImage::importCopy(raw, temp) && !fs::exists(temp / "slot1.ps2"), "fresh profile only");
    require(CardImage::importCopy(raw, out) && !CardImage::importCopy(raw, out), "opt-in copy once");
    require(contents(raw) == contents(out / "slot1.ps2"), "copy preserves every spare byte");
    {
        auto mounted = CardImage::open(out, 0);
        require(mounted && mounted->eraseBlock(*ps2x::iop::nand::BlockIndex::from(0)) ==
                ps2x::iop::CardStore::Error::None && mounted->checkpoint(), "mutate copy");
    }
    require(contents(raw) != contents(out / "slot1.ps2") && contents(raw) == contents(out / "slot1.ps2.original"),
            "no writeback or shared file");
    fs::resize_file(raw,8388608);
    require(!CardImage::importCopy(raw, temp / "bad") && !fs::exists(temp / "bad"), "data-only dump");
    const auto conflict = temp / "conflict";
    fs::create_directory(conflict);
    std::ofstream(conflict / "slot1.ps2") << "old";
    require(!CardImage::create(conflict, 0) && !fs::exists(conflict / "slot1.ps2.lock") &&
            contents(conflict / "slot1.ps2") == "old", "foreign image preserved without sidecars");
    for (const auto &item : fs::recursive_directory_iterator(temp))
        if (item.is_regular_file())
            SetFileAttributesW(item.path().c_str(), FILE_ATTRIBUTE_NORMAL);
    fs::remove_all(temp);
    std::cout << "card maintenance tests passed\n";
    return 0;
}
catch (const std::exception &e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
