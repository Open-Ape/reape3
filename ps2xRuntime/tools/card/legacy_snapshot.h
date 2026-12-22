#pragma once

#include <filesystem>

namespace ps2x::cards
{
    std::filesystem::path secondSlot(const std::filesystem::path &first);
    // Selected source only. Never activates a card or edits either legacy slot.
    bool snapshotLegacy(const std::filesystem::path &first, const std::filesystem::path &destination);
}
