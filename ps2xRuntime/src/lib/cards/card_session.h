#pragma once

#include "card_image.h"
#include "ps2x/iop/iop_subsystem.h"

namespace ps2x::cards
{
    class CardSession
    {
    public:
        explicit CardSession(iop::IopSubsystem &owner) : iop(owner) {}
        ~CardSession();
        bool start(const std::filesystem::path &root, bool second);
        void startConfigured();
        bool finish();

    private:
        iop::IopSubsystem &iop;
        std::array<std::unique_ptr<CardImage>, 2> media;
        void detach() noexcept;
    };
}
