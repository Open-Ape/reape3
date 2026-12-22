#include "card_session.h"
#include "ps2x/iop/legacy_card.h"
#include "ps2x/iop/card_resident.h"

#include <cstdlib>
#include <stdexcept>

namespace ps2x::cards
{
    namespace fs = std::filesystem;

    bool CardSession::start(const fs::path &root, bool second)
    {
        if (media[0] || iop::legacyCardEnabled())
            return false;
        decltype(media) acquired;
        for (unsigned slot = 0; slot < (second ? 2u : 1u); ++slot)
        {
            acquired[slot] = CardImage::open(root, slot);
            if (!acquired[slot])
                return false;
        }
        auto resident = iop::cardResident();
        if (resident.empty() || !iop.setResident(std::move(resident)))
            return false;
        media = std::move(acquired);
        for (unsigned slot = 0; slot < media.size(); ++slot)
            iop.mountCard(slot, media[slot].get());
        return true;
    }

    static std::wstring setting(const wchar_t *key)
    {
        wchar_t *text = nullptr;
        size_t count = 0;
        if (_wdupenv_s(&text, &count, key))
            throw std::runtime_error("Cannot read memory card configuration");
        std::unique_ptr<wchar_t, decltype(&std::free)> buffer(text, std::free);
        return text ? std::wstring(text) : std::wstring();
    }

    void CardSession::startConfigured()
    {
        const auto profile = setting(L"PS2X_CARD_PROFILE");
        if (profile.empty())
            return;
        const auto root = profile == L"default" ? CardImage::defaultProfile() : fs::path(profile);
        if (!start(root, setting(L"PS2X_CARD_SLOT2") == L"1"))
            throw std::runtime_error("Card setup failed. Check profile lease, image, journal and built-in card resident.");
    }

    void CardSession::detach() noexcept
    {
        if (media[0])
        {
            for (unsigned slot = 0; slot < media.size(); ++slot)
                iop.mountCard(slot, nullptr);
            iop.setResident({});
        }
    }

    bool CardSession::finish()
    {
        detach();
        bool ok = true;
        for (auto &card : media)
        {
            if (card)
                ok &= card->checkpoint();
            card.reset();
        }
        return ok;
    }

    CardSession::~CardSession() { detach(); }
}
