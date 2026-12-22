#include "card_image.h"
#include "journal.h"

#include <shlobj.h>
#include <algorithm>

namespace ps2x::cards
{
    namespace fs = std::filesystem;
    namespace nand = iop::nand;

    static bool loadFile(const fs::path &path, std::span<uint8_t> out)
    {
        auto file = win::file(path, OPEN_EXISTING, GENERIC_READ);
        return win::size(file) == static_cast<int64_t>(out.size()) && win::read(file, out);
    }

    static bool verifiedCopy(const fs::path &path, std::span<const uint8_t> bytes, bool resume)
    {
        auto temp = win::file(path, CREATE_NEW);
        if (temp ? !win::write(temp, bytes) : !resume)
            return false;
        temp.reset();
        std::vector<uint8_t> check(bytes.size());
        return loadFile(path, check) && std::ranges::equal(bytes, check);
    }

    struct CardImage::State
    {
        std::vector<win::File> directories;
        win::File lock, base;
        fs::path path;
        Journal journal;
        bool fault = false;

        bool snapshot() const
        {
            const auto backup = path.wstring()+L".backup";
            if (fs::exists(backup) && !win::file(backup, OPEN_EXISTING, GENERIC_READ))
                return false;
            const auto pending = backup+L".tmp";
            return verifiedCopy(pending, bytes, true) &&
                   MoveFileExW(pending.c_str(), backup.c_str(), MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING);
        }

        bool reload()
        {
            journal = {};
            if (!SetFilePointerEx(lock.get(), {}, nullptr, FILE_BEGIN))
                return false;
            if (!base)
                base = win::file(path, OPEN_EXISTING, GENERIC_READ);
            else if (!SetFilePointerEx(base.get(), {}, nullptr, FILE_BEGIN))
                return false;
            return win::size(base) == nand::imageSize && win::read(base, bytes) &&
                   journal.attach(path, lock, bytes, false) && snapshot();
        }

        bool commit()
        {
            const auto next = path.wstring() + L".next";
            std::vector<uint8_t> prior(nand::imageSize);
            Digest digestBefore;
            if (!loadFile(path.wstring()+L".backup", prior) || !digest(prior, digestBefore) ||
                digestBefore != journal.baseDigest() || !verifiedCopy(next, bytes, true) || !journal.transition(bytes))
                return false;
            const auto previous = path.wstring()+L".previous";
            if (fs::exists(previous) && !win::file(previous, OPEN_EXISTING, GENERIC_READ))
                return false;
            base.reset();
            if (!ReplaceFileW(path.c_str(), next.c_str(), previous.c_str(),
                              0, nullptr, nullptr))
                return false;
            std::vector<uint8_t> check(nand::imageSize);
            return loadFile(path, check) && check == bytes && journal.install() && reload();
        }

        bool recover()
        {
            // Recover either side of the image rename. The saved clean base and
            // old journal must reproduce the intended image byte for byte.
            std::vector<uint8_t> replayed(nand::imageSize);
            if (!loadFile(path.wstring()+L".backup", replayed) ||
                !journal.attach(path, lock, replayed, false) || !journal.transition(replayed))
                return false;
            if (bytes == replayed && !fs::exists(path.wstring()+L".next"))
                return journal.install() && reload();
            Digest hash;
            if (!digest(bytes, hash) || hash != journal.baseDigest())
                return false;
            bytes.swap(replayed);
            return commit();
        }

        Error apply(uint32_t offset, std::span<const uint8_t> data) noexcept
        {
            if (fault || !journal.append(offset, data))
            {
                fault = true;
                return Error::Fault;
            }
            std::ranges::copy(data, bytes.data()+offset);
            return Error::None;
        }
        std::vector<uint8_t> bytes = std::vector<uint8_t>(nand::imageSize, 0xFF);
    };

    CardImage::CardImage(LeaseKey) : m(std::make_unique<State>()) {}
    CardImage::~CardImage() = default;

    fs::path CardImage::defaultProfile()
    {
        PWSTR text = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &text)))
            return {};
        std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> buffer(text, CoTaskMemFree);
        return fs::path(text) / "reape3" / "SCUS_975.01" / "memcards";
    }

    std::unique_ptr<CardImage> CardImage::create(const fs::path &root, unsigned slot)
    {
        return acquire(root, slot, true);
    }

    std::unique_ptr<CardImage> CardImage::open(const fs::path &root, unsigned slot)
    {
        return acquire(root, slot, false);
    }

    bool CardImage::importCopy(const fs::path &selected, const fs::path &freshProfile)
    {
        std::vector<win::File> dirs;
        if (!win::simpleName(selected.filename()) || !win::simpleName(freshProfile.filename()) ||
            _wcsicmp(selected.extension().c_str(), L".ps2") ||
            !win::pin(selected.parent_path(), dirs, false) || !win::pin(freshProfile.parent_path(), dirs, false) ||
            fs::exists(freshProfile))
            return false;
        auto source = win::file(selected, OPEN_EXISTING, GENERIC_READ, FILE_SHARE_READ);
        std::vector<uint8_t> bytes(nand::imageSize);
        Digest before, after;
        if (win::size(source) != nand::imageSize || !win::read(source, bytes) || !digest(bytes, before))
            return false;
        const fs::path pending = freshProfile.wstring() + L".pending";
        if (!CreateDirectoryW(pending.c_str(), nullptr))
            return false;
        {
            auto copy = acquire(pending, 0, true, bytes);
            if (!copy || !digest(copy->m->bytes, after) || after != before ||
                !SetFilePointerEx(source.get(), {}, nullptr, FILE_BEGIN) ||
                !win::read(source, bytes) || !digest(bytes, after) || after != before)
                return false;
        }
        source.reset();
        return MoveFileExW(pending.c_str(), freshProfile.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
    }

    std::unique_ptr<CardImage> CardImage::acquire(const fs::path &root, unsigned slot, bool create,
                                                  std::span<const uint8_t> seed)
    {
        auto image = std::make_unique<CardImage>(LeaseKey{});
        auto &state = *image->m;
        if (slot >= 2 || !win::pin(root, state.directories, create))
            return {};
        state.path = root / (slot ? "slot2.ps2" : "slot1.ps2");
        if (create)
        {
            for (const auto *suffix : {L"", L".wal", L".wal.next", L".wal.torn", L".next", L".original",
                                       L".previous", L".backup", L".backup.tmp"})
                if (GetFileAttributesW((state.path.wstring() + suffix).c_str()) != INVALID_FILE_ATTRIBUTES ||
                    GetLastError() != ERROR_FILE_NOT_FOUND)
                    return {};
            if (!seed.empty())
            {
                if (seed.size() != state.bytes.size())
                    return {};
                std::ranges::copy(seed, state.bytes.begin());
            }
        }
        state.lock = win::file(state.path.wstring() + L".lock", create ? CREATE_NEW : OPEN_EXISTING);
        if (!state.lock)
            return {};
        if (create)
        {
            auto blank = win::file(state.path, CREATE_NEW);
            if (!blank || !win::write(blank, state.bytes))
                return {};
        }
        state.base = win::file(state.path, OPEN_EXISTING, GENERIC_READ);
        if (win::size(state.base) != nand::imageSize || !win::read(state.base, state.bytes))
            return {};
        if (!create && fs::exists(state.path.wstring()+L".wal.next"))
            return state.recover() ? std::move(image) : nullptr;
        if (!state.journal.attach(state.path, state.lock, state.bytes, create))
            return {};
        if (!state.journal.dirty())
        {
            // Preserve an immutable first-generation copy and the latest clean base.
            const auto first = state.path.wstring()+L".original";
            if (create && !verifiedCopy(first, state.bytes, false))
                return {};
            if (!state.snapshot())
                return {};
        }
        return image;
    }

    bool CardImage::checkpoint()
    {
        if (!m->fault && m->journal.dirty())
            m->fault = !m->commit();
        return !m->fault;
    }

    bool CardImage::exportCopy(const fs::path &destination) const
    {
        std::vector<win::File> dirs;
        return !m->fault && !m->journal.dirty() && win::pin(destination.parent_path(), dirs, false) &&
               win::simpleName(destination.filename()) &&
               verifiedCopy(destination, m->bytes, false);
    }

    CardImage::Error CardImage::readPage(nand::PageIndex page, std::span<uint8_t, nand::pageSize> out) noexcept
    {
        if (m->fault)
            return Error::Fault;
        std::copy_n(m->bytes.data() + page.offset(), out.size(), out.data());
        return Error::None;
    }

    CardImage::Error CardImage::programPage(nand::PageIndex page, std::span<const uint8_t, nand::pageSize> after) noexcept
    {
        for (size_t i = 0; i < after.size(); ++i)
            if ((m->bytes[page.offset()+i] & after[i]) != after[i])
                return Error::Fault;
        return m->apply(page.offset(), after);
    }

    CardImage::Error CardImage::eraseBlock(nand::BlockIndex block) noexcept
    {
        std::array<uint8_t, nand::blockSize> erased;
        erased.fill(0xFF);
        return m->apply(block.offset(), erased);
    }
}
