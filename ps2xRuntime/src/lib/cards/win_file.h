#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace ps2x::cards::win
{
    namespace fs = std::filesystem;

    struct Close
    {
        void operator()(HANDLE h) const noexcept { CloseHandle(h); }
    };
    using File = std::unique_ptr<void, Close>;

    inline bool simpleName(const fs::path &name)
    {
        const auto &s = name.native();
        return !s.empty() && s.back() != L'.' && s.back() != L' ' &&
               s.find_first_of(L":/\\") == s.npos && s.find(wchar_t{}) == s.npos;
    }

    inline File file(const fs::path &path, DWORD mode, DWORD access = GENERIC_READ | GENERIC_WRITE,
                     DWORD sharing = 0) noexcept
    {
        HANDLE h = CreateFileW(path.c_str(), access, sharing, nullptr, mode,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return {};
        File lease(h);
        BY_HANDLE_FILE_INFORMATION info{};
        if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
            info.nNumberOfLinks != 1)
            return {};
        return lease;
    }

    // Pin each existing path component against rename while the slot is live.
    inline bool pin(const fs::path &root, std::vector<File> &dirs, bool create)
    {
        if (!root.is_absolute() || root.root_name().native().size() != 2)
            return false;
        auto path = root.root_path();
        for (const auto &part : root.relative_path())
        {
            if (!simpleName(part))
                return false;
            path /= part;
            if (create && !CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                return false;
            HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return false;
            File lease(h);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(h, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return false;
            dirs.push_back(std::move(lease));
        }
        return !dirs.empty();
    }

    inline int64_t size(const File &f) noexcept
    {
        LARGE_INTEGER n{};
        return f && GetFileSizeEx(f.get(), &n) ? n.QuadPart : -1;
    }

    inline bool read(const File &f, std::span<uint8_t> data) noexcept
    {
        DWORD n = 0;
        return data.size() <= MAXDWORD && ReadFile(f.get(), data.data(), static_cast<DWORD>(data.size()), &n, nullptr)
               && n == data.size();
    }

    inline bool write(const File &f, std::span<const uint8_t> data) noexcept
    {
        DWORD n = 0;
        return data.size() <= MAXDWORD && WriteFile(f.get(), data.data(), static_cast<DWORD>(data.size()), &n, nullptr)
               && n == data.size() && FlushFileBuffers(f.get());
    }
}
