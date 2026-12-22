#include "cards/card_image.h"
#include "legacy_snapshot.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <iostream>
#include <string>
#include <string_view>

namespace fs = std::filesystem;
using ps2x::cards::CardImage;

static bool importSelected(const fs::path &profile)
{
    std::wstring file(32768, L'\0');
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFilter = L"8 MB raw PS2 card with spare bytes\0*.ps2\0";
    dialog.lpstrTitle = L"Import a copy of a closed card into a new profile";
    dialog.lpstrFile = file.data();
    dialog.nMaxFile = static_cast<DWORD>(std::size(file));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT |
                   OFN_NODEREFERENCELINKS | OFN_HIDEREADONLY | OFN_EXPLORER;
    return GetOpenFileNameW(&dialog) && CardImage::importCopy(file.c_str(), profile);
}

static bool run(int argc, wchar_t **argv)
{
    const std::wstring_view command = argc > 1 ? argv[1] : L"";
    if (argc == 3 && command == L"import-copy")
        return importSelected(argv[2]);
    if (argc == 4 && command == L"snapshot")
        return ps2x::cards::snapshotLegacy(argv[2], argv[3]);
    if (argc == 4 || argc == 5)
    {
        const std::wstring_view slot = argv[3];
        if (slot != L"1" && slot != L"2")
            return false;
        const unsigned index = slot == L"2" ? 1 : 0;
        if (argc == 4 && command == L"blank")
            return CardImage::create(argv[2], index) != nullptr;
        if (argc == 5 && command == L"export")
        {
            auto card = CardImage::open(argv[2], index);
            return card && card->checkpoint() && card->exportCopy(argv[4]);
        }
    }
    std::cerr << "Use absolute paths and close the runner first.\n"
              << "  reape3_card blank PROFILE 1|2\n"
              << "  reape3_card export PROFILE 1|2 NEW_FILE\n"
              << "  reape3_card import-copy NEW_PROFILE\n"
              << "  reape3_card snapshot LEGACY_SLOT_ONE NEW_SNAPSHOT\n";
    return false;
}

int wmain(int argc, wchar_t **argv) try
{
    if (run(argc, argv))
        return 0;
    std::cerr << "Card operation failed or cancelled. Check paths, locks, available space and media. "
                 "Keep any pending directory for recovery.\n";
    return 1;
}
catch (const std::exception &error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
