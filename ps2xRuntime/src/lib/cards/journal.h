#pragma once

#include "win_file.h"
#include "ps2x/iop/card_store.h"

#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstring>

namespace ps2x::cards
{
    using Digest = std::array<uint8_t, 32>;

    inline bool digest(std::span<const uint8_t> bytes, Digest &out) noexcept
    {
        return bytes.size() <= MAXDWORD &&
            BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(bytes.data()),
                       static_cast<ULONG>(bytes.size()), out.data(), static_cast<ULONG>(out.size())) >= 0;
    }

    // Private little-endian sidecar. The raw image stays immutable during play.
    class Journal
    {
        using File = win::File;
        using Identity = std::array<uint8_t, 16>;
        static constexpr size_t headerSize = 96;
        static constexpr size_t prefix = 48;
        static constexpr size_t suffix = 36;
        static constexpr uint64_t limit = 64 * 1024 * 1024;
        static constexpr uint32_t footer = 0x31444E45;
        File log;
        Identity id{};
        Digest chain{};
        Digest original{};
        uint64_t sequence = 0;
        uint64_t length = 0;
        std::filesystem::path name;

        static void put(uint8_t *p, uint32_t v) noexcept { std::memcpy(p, &v, 4); }
        static uint32_t get(const uint8_t *p) noexcept
        {
            uint32_t v;
            std::memcpy(&v, p, 4);
            return v;
        }

        bool tornTail() const
        {
            // Preserve the exact damaged log before dropping a partial final append.
            LARGE_INTEGER pos{};
            pos.QuadPart = length;
            std::vector<uint8_t> copy(static_cast<size_t>(win::size(log)));
            auto saved = win::file(name.wstring() + L".torn", CREATE_NEW);
            return saved && SetFilePointerEx(log.get(), {}, nullptr, FILE_BEGIN) && win::read(log, copy) &&
                   win::write(saved, copy) && SetFilePointerEx(log.get(), pos, nullptr, FILE_BEGIN) &&
                   SetEndOfFile(log.get()) && FlushFileBuffers(log.get());
        }

        bool replay(std::span<uint8_t> image)
        {
            const auto total = win::size(log);
            if (total < 0 || static_cast<uint64_t>(total) > limit)
                return false;
            std::array<uint8_t, prefix + iop::nand::blockSize + suffix> buffer;
            while (length < static_cast<uint64_t>(total))
            {
                const auto left = total - length;
                auto record = std::span(buffer);
                if (left < prefix)
                    return tornTail();
                if (!win::read(log, record.first(prefix)))
                    return false;
                const auto n = get(buffer.data());
                const auto offset = get(buffer.data() + 4);
                if ((n != iop::nand::pageSize && n != iop::nand::blockSize) ||
                    offset % n || offset > image.size() - n || get(buffer.data()+8) != sequence + 1 ||
                    get(buffer.data()+12) != ~n || !std::ranges::equal(chain, record.subspan(16,32)))
                    return false;
                if (left < prefix + n + suffix)
                    return tornTail();
                Digest next;
                if (!win::read(log, record.subspan(prefix, n + suffix)) ||
                    !digest(record.first(prefix+n), next) ||
                    !std::ranges::equal(next, record.subspan(prefix+n,32)) ||
                    get(buffer.data()+prefix+n+32) != footer)
                    return false;
                std::copy_n(buffer.data()+prefix, n, image.data()+offset);
                chain = next;
                ++sequence;
                length += prefix + n + suffix;
            }
            return true;
        }

    public:
        bool attach(const std::filesystem::path &base, const File &lock, std::span<uint8_t> image, bool create)
        {
            name = base.wstring() + L".wal";
            Digest baseHash;
            if (!digest(image, baseHash))
                return false;
            if (create)
            {
                if (win::size(lock) != 0 || BCryptGenRandom(nullptr, id.data(), 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ||
                    !win::write(lock, id) || !win::write(lock, baseHash))
                    return false;
            }
            else
            {
                Digest expected, actual;
                auto origin = win::file(base.wstring()+L".original", OPEN_EXISTING, GENERIC_READ);
                std::vector<uint8_t> first(iop::nand::imageSize);
                if (win::size(lock) != static_cast<int64_t>(id.size()+expected.size()) ||
                    !win::read(lock, id) || !win::read(lock, expected) ||
                    win::size(origin) != iop::nand::imageSize || !win::read(origin, first) ||
                    !digest(first, actual) || actual != expected)
                    return false;
            }
            log = win::file(name, create ? CREATE_NEW : OPEN_EXISTING);
            if (!log)
                return false;
            std::array<uint8_t, headerSize> header{};
            put(header.data(), 0x31434D52);
            std::ranges::copy(id, header.begin()+4);
            std::ranges::copy(baseHash, header.begin()+20);
            original = baseHash;
            if (create)
            {
                if (BCryptGenRandom(nullptr, header.data()+52, 12, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ||
                    !digest(std::span(header).first(64), chain))
                    return false;
                std::ranges::copy(chain, header.begin()+64);
                if (!win::write(log, header))
                    return false;
            }
            else
            {
                auto actual = header;
                if (!win::read(log, actual) || !std::equal(header.begin(), header.begin()+52, actual.begin()) ||
                    !digest(std::span(actual).first(64), chain) ||
                    !std::ranges::equal(chain, std::span(actual).last(32)))
                    return false;
            }
            length = headerSize;
            return replay(image);
        }

        bool dirty() const noexcept { return sequence != 0; }
        const Digest &baseDigest() const noexcept { return original; }

        bool transition(std::span<const uint8_t> image)
        {
            // A successor log without any records also serves as the transition
            // manifest. Its nonce binds the last verified chain (including sequence).
            std::array<uint8_t, headerSize> header{};
            put(header.data(), 0x31434D52);
            std::ranges::copy(id, header.begin()+4);
            Digest hash;
            if (!digest(image, hash))
                return false;
            std::ranges::copy(hash, header.begin()+20);
            std::copy_n(chain.begin(), 12, header.begin()+52);
            if (!digest(std::span(header).first(64), hash))
                return false;
            std::ranges::copy(hash, header.begin()+64);
            const auto next = name.wstring()+L".next";
            auto temp = win::file(next, CREATE_NEW);
            if (!temp)
            {
                temp = win::file(next, OPEN_EXISTING, GENERIC_READ);
                auto actual = header;
                return win::size(temp) == headerSize && win::read(temp, actual) && actual == header;
            }
            return win::write(temp, header);
        }

        bool install()
        {
            log.reset();
            return MoveFileExW((name.wstring()+L".next").c_str(), name.c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
        }

        bool append(uint32_t offset, std::span<const uint8_t> after) noexcept
        {
            std::array<uint8_t, prefix + iop::nand::blockSize + suffix> buffer;
            const auto n = static_cast<uint32_t>(after.size());
            if (n > iop::nand::blockSize || length + prefix + n + suffix > limit)
                return false;
            put(buffer.data(), n);
            put(buffer.data()+4, offset);
            put(buffer.data()+8, static_cast<uint32_t>(sequence + 1));
            put(buffer.data()+12, ~n);
            std::ranges::copy(chain, buffer.begin()+16);
            std::ranges::copy(after, buffer.begin()+prefix);
            Digest next;
            if (!digest(std::span(buffer).first(prefix+n), next))
                return false;
            std::ranges::copy(next, buffer.begin()+prefix+n);
            put(buffer.data()+prefix+n+32, footer);
            if (!win::write(log, std::span(buffer).first(prefix+n+suffix)))
                return false;
            chain = next;
            length += prefix + n + suffix;
            ++sequence;
            return true;
        }
    };
}
