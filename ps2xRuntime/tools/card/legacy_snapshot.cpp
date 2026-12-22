#include "legacy_snapshot.h"
#include "cards/journal.h"

#include <sstream>
#include <stdexcept>

namespace ps2x::cards
{
    namespace fs = std::filesystem;

    fs::path secondSlot(const fs::path &first)
    {
        const auto leaf = first.filename();
        if (leaf.empty())
            return first / "mc1";
        if (!_wcsicmp(leaf.c_str(), L"mc0"))
            return first.parent_path() / "mc1";
        return first.parent_path() / (leaf.wstring() + L"_slot1");
    }

    namespace
    {
        std::string hex(std::span<const uint8_t> input)
        {
            constexpr char digits[] = "0123456789abcdef";
            std::string out;
            for (auto c : input)
            {
                out += digits[c >> 4];
                out += digits[c & 15];
            }
            return out;
        }

        std::string encoded(const fs::path &name)
        {
            const auto &w = name.native();
            if (w.empty() || w.size() > 31 || w.find_first_of(L"\\/:*?\"<>|") != w.npos ||
                w.back() == L'.' || w.back() == L' ' || !_wcsicmp(name.extension().c_str(), L".ps2"))
                throw std::runtime_error("invalid save name");
            char bytes[31];
            BOOL substituted = FALSE;
            const int n = WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, w.data(), static_cast<int>(w.size()),
                                              bytes, sizeof(bytes), nullptr, &substituted);
            wchar_t back[31];
            if (!n || substituted || MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, bytes, n, back, 31) !=
                static_cast<int>(w.size()) || !std::equal(w.begin(), w.end(), back))
                throw std::runtime_error("ambiguous save name");
            return hex({reinterpret_cast<const uint8_t *>(bytes), static_cast<size_t>(n)});
        }

        struct Entry
        {
            fs::path relative;
            std::string name;
            bool directory;
        };

        using Pins = std::vector<win::File>;

        void list(const fs::path &base, const fs::path &relative, const std::string &prefix,
                  Pins &pins, std::vector<Entry> &entries)
        {
            if (!win::pin(relative.empty() ? base : base / relative, pins, false))
                throw std::runtime_error("unsafe source directory");
            std::vector<fs::path> names;
            for (const auto &item : fs::directory_iterator(base / relative))
            {
                if (entries.size() + names.size() >= 8192)
                    throw std::runtime_error("too many entries");
                names.push_back(item.path().filename());
            }
            std::ranges::sort(names, [](const auto &a, const auto &b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
            fs::path last;
            for (const auto &leaf : names)
            {
                if (!_wcsicmp(leaf.c_str(), last.c_str()))
                    throw std::runtime_error("name collision");
                last = leaf;
                const auto path = relative / leaf;
                const auto name = prefix + encoded(leaf);
                auto attributes = GetFileAttributesW((base / path).c_str());
                if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                    path.native().size() > 255 || entries.size() >= 8192)
                    throw std::runtime_error("unsupported source entry");
                const bool dir = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                entries.push_back({path, name, dir});
                if (dir)
                    list(base, path, name + "/", pins, entries);
            }
        }

        struct Inventory
        {
            Pins pins;
            std::vector<std::vector<uint8_t>> files;
            std::ostringstream manifest;

            void scan(const fs::path &root, unsigned slot)
            {
                std::vector<Entry> entries;
                if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES)
                    list(root, {}, {}, pins, entries);
                else if (GetLastError() != ERROR_FILE_NOT_FOUND)
                    throw std::runtime_error("inaccessible slot");
                if (entries.empty())
                    manifest << slot << "\tempty\n";
                size_t used = 0;
                for (const auto &entry : entries)
                {
                    const auto path = root / entry.relative;
                    uint64_t created = 0, written = 0;
                    WIN32_FILE_ATTRIBUTE_DATA info{};
                    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info))
                        throw std::runtime_error("metadata unavailable");
                    std::memcpy(&created, &info.ftCreationTime, 8);
                    std::memcpy(&written, &info.ftLastWriteTime, 8);
                    files.emplace_back();
                    auto &data = files.back();
                    if (!entry.directory)
                    {
                        auto &file = pins.emplace_back(win::file(path, OPEN_EXISTING, GENERIC_READ, FILE_SHARE_READ));
                        const auto n = win::size(file);
                        if (n < 0 || n > 8388608 || (used += static_cast<size_t>(n)) > 8388608)
                            throw std::runtime_error("busy, linked or oversized file");
                        data.resize(static_cast<size_t>(n));
                        if (!data.empty() && !win::read(file, data))
                            throw std::runtime_error("read failed");
                    }
                    Digest hash;
                    if (!digest(data, hash))
                        throw std::runtime_error("hash failed");
                    manifest << slot << (entry.directory ? "\tD\t" : "\tF\t") << entry.name << '\t'
                             << files.size()-1 << '\t' << data.size() << '\t' << hex(hash) << '\t'
                             << created << '\t' << written << '\n';
                }
            }
        };

        bool save(const fs::path &path, std::span<const uint8_t> bytes)
        {
            auto output = win::file(path, CREATE_NEW);
            if (!output || !win::write(output, bytes))
                return false;
            output.reset();
            auto check = win::file(path, OPEN_EXISTING, GENERIC_READ);
            std::vector<uint8_t> copy(bytes.size());
            if (win::size(check) != static_cast<int64_t>(bytes.size()) ||
                (!copy.empty() && !win::read(check, copy)) || !std::ranges::equal(copy, bytes))
                return false;
            check.reset();
            return SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY) != FALSE;
        }
    }

    bool snapshotLegacy(const fs::path &first, const fs::path &destination) try
    {
        const auto second = secondSlot(first);
        Pins pins;
        if (first.filename().empty() || destination.filename().empty() ||
            !win::simpleName(destination.filename()) ||
            !win::pin(first.parent_path(), pins, false) || !win::pin(destination.parent_path(), pins, false) ||
            fs::exists(destination))
            return false;
        for (const auto &source : {first, second})
        {
            if (!win::simpleName(source.filename()) ||
                !_wcsicmp(source.c_str(), destination.c_str()) ||
                !_wcsicmp(source.c_str(), (destination.wstring() + L".pending").c_str()))
                return false;
            if (fs::exists(source))
                for (auto p = destination.parent_path(); p != p.root_path(); p = p.parent_path())
                    if (fs::equivalent(p, source))
                        return false;
        }
        Inventory original;
        original.scan(first, 1);
        original.scan(second, 2);
        const auto pending = fs::path(destination.wstring() + L".pending");
        if (!CreateDirectoryW(pending.c_str(), nullptr))
            return false;
        {
            Pins hold;
            if (!win::pin(pending, hold, false))
                return false;
            for (size_t i = 0; i < original.files.size(); ++i)
                if (!save(pending / (std::to_string(i) + ".bin"), original.files[i]))
                    return false;
            Inventory recheck;
            recheck.scan(first, 1);
            recheck.scan(second, 2);
            const auto manifest = original.manifest.str();
            if (manifest != recheck.manifest.str() || original.files != recheck.files ||
                !save(pending / "inventory.tsv", {reinterpret_cast<const uint8_t *>(manifest.data()), manifest.size()}))
                return false;
        }
        return MoveFileExW(pending.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
    }
    catch (const std::exception &)
    {
        return false;
    }
}
