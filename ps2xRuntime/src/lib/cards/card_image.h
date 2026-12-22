#pragma once

#include "ps2x/iop/card_store.h"

#include <filesystem>
#include <memory>

namespace ps2x::cards
{
    class CardImage final : public iop::CardStore
    {
    public:
        static std::unique_ptr<CardImage> create(const std::filesystem::path &profile, unsigned slot);
        static std::unique_ptr<CardImage> open(const std::filesystem::path &profile, unsigned slot);
        static std::filesystem::path defaultProfile();
        static bool importCopy(const std::filesystem::path &selected, const std::filesystem::path &freshProfile);

        struct LeaseKey { private: friend class CardImage; LeaseKey() = default; };
        explicit CardImage(LeaseKey);
        ~CardImage() override;
        CardImage(const CardImage &) = delete;
        CardImage &operator=(const CardImage &) = delete;

        bool checkpoint();
        bool exportCopy(const std::filesystem::path &destination) const;
        Error readPage(iop::nand::PageIndex page, std::span<uint8_t, iop::nand::pageSize> out) noexcept override;
        Error programPage(iop::nand::PageIndex page, std::span<const uint8_t, iop::nand::pageSize> after) noexcept override;
        Error eraseBlock(iop::nand::BlockIndex block) noexcept override;

    private:
        struct State;
        std::unique_ptr<State> m;
        static std::unique_ptr<CardImage> acquire(const std::filesystem::path &, unsigned, bool,
                                                  std::span<const uint8_t> seed = {});
    };
}
