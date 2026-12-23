#include "magic_gate.h"
#include "../../iop_external.h"

#include <memory>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#endif

namespace ps2x::iop::detail::mg
{
    namespace
    {
        // Emulator-only values. No retail secrets, card dumps or BIOS data.
        constexpr Block challengeIv{'r','e','a','p','e','3','I','V'};
        constexpr Key low{'r','e','a','p','e','3','-','A','v','i','r','t','u','a','l','1'};
        constexpr Key high{'r','e','a','p','e','3','-','B','v','i','r','t','u','a','l','2'};

        bool cryptCbc(Key key, Block iv, std::span<uint8_t> data, bool encrypting) noexcept
        {
#ifdef _WIN32
            BCRYPT_KEY_HANDLE raw = nullptr;
            if (BCryptGenerateSymmetricKey(BCRYPT_3DES_112_CBC_ALG_HANDLE, &raw, nullptr, 0,
                                           key.data(), static_cast<ULONG>(key.size()), 0) < 0)
                return false;
            std::unique_ptr<void, decltype(&BCryptDestroyKey)> handle(raw, BCryptDestroyKey);
            const auto size = static_cast<ULONG>(data.size());
            ULONG done = 0;
            const auto crypt = encrypting ? BCryptEncrypt : BCryptDecrypt;
            return crypt(handle.get(), data.data(), size, nullptr, iv.data(), static_cast<ULONG>(iv.size()),
                         data.data(), size, &done, 0) >= 0 && done == size;
#else
            return false;
#endif
        }
    }

    bool random(Block &block) noexcept
    {
#ifdef _WIN32
        const bool ok = BCryptGenRandom(nullptr, block.data(), static_cast<ULONG>(block.size()),
                                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
#else
        const bool ok = false;
#endif
        return ExternalValues::pass("random", ok, block.data(), block.size());
    }

    bool derive(const Block &iv, const Block &seed, Key &key) noexcept
    {
        for (size_t i = 0; i < iv.size(); ++i)
            key[i] = key[8 + i] = iv[i] ^ seed[i];
        const bool ok = cryptCbc(low, {}, std::span(key).first<8>(), true) &&
                        cryptCbc(high, {}, std::span(key).last<8>(), true);
        return ExternalValues::pass("derive", ok, key.data(), key.size());
    }

    bool encrypt(const Key &key, Message &message) noexcept
    {
        const bool ok = cryptCbc(key, challengeIv, message, true);
        return ExternalValues::pass("encrypt", ok, message.data(), message.size());
    }

    bool decrypt(const Key &key, Message &message) noexcept
    {
        const bool ok = cryptCbc(key, challengeIv, message, false);
        return ExternalValues::pass("decrypt", ok, message.data(), message.size());
    }
}
