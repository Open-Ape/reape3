#pragma once
#include "bus.hpp"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace iop {
using Bytes = std::span<const unsigned char>;

enum class Digest { sha256, sha1 };

inline void verify(Bytes data, std::string_view expected, Digest algorithm = Digest::sha256) {
    unsigned char hash[32]{};
    const auto handle = algorithm == Digest::sha1 ? BCRYPT_SHA1_ALG_HANDLE : BCRYPT_SHA256_ALG_HANDLE;
    const ULONG length = algorithm == Digest::sha1 ? 20 : 32;
    if (data.size() > UINT32_MAX ||
        BCryptHash(handle, nullptr, 0, const_cast<PUCHAR>(data.data()),
                   static_cast<ULONG>(data.size()), hash, length) != 0)
        throw std::runtime_error("input hash failure");
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (const auto c : Bytes(hash, length)) {
        result += digits[c >> 4];
        result += digits[c & 15];
    }
    if (result != expected)
        throw std::runtime_error("input digest mismatch");
}

class Lease {
    struct Close {
        void operator()(HANDLE h) const { CloseHandle(h); }
    };
    struct Unmap {
        void operator()(void* p) const { UnmapViewOfFile(p); }
    };
    std::unique_ptr<void, Close> file, mapping;
    std::unique_ptr<void, Unmap> view;
    Bytes bytes;

  public:
    Lease(const wchar_t* name, std::size_t size, std::string_view digest, Digest algorithm = Digest::sha256) {
        auto handle = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            throw std::runtime_error("read-only lease failed");
        file.reset(handle);
        LARGE_INTEGER length{};
        if (!GetFileSizeEx(handle, &length) || length.QuadPart != static_cast<LONGLONG>(size))
            throw std::runtime_error("input size mismatch");
        mapping.reset(CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr));
        if (!mapping)
            throw std::runtime_error("input mapping failed");
        view.reset(MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, size));
        if (!view)
            throw std::runtime_error("input view failed");
        bytes = Bytes(static_cast<const unsigned char*>(view.get()), size);
        verify(bytes, digest, algorithm);
    }
    Bytes image() const { return bytes; }
    Bytes slice(std::size_t start, std::size_t count) const {
        if (start > bytes.size() || count > bytes.size() - start)
            throw std::runtime_error("input extent");
        return bytes.subspan(start, count);
    }
};

// Whole-chip identities from No-Intro. ROM0 has already passed its build-specific
// SHA-256 check on the handle that stays open for the run.
struct FirmwarePair {
    std::string_view rom0Sha256;
    Word size;
    std::string_view digest;
    Digest algorithm;
    std::string_view description;
};
inline constexpr FirmwarePair us39001{
    "f4c948e61a291d4b3f92a141e550cf8357204287a31ff784caccbedaef910c9d",
    smallDvdSize, "d1a60da85dfcb5354f53b716fbcb5747ab4a1e56", Digest::sha1,
    "2097152-byte US SCPH-39001 DVD ROM 2.12U"};
inline constexpr FirmwarePair us77001{
    "c7628a01da23d7d38851aec8403e535581d0f2a781fee5b86b1c648b13a9970d",
    largeDvdSize, "98da02e0b2d264a438b4c3a918dd533641dcd9363e902413d1f424b0dbd2deb9",
    Digest::sha256, "4194304-byte US SCPH-77001 DVD ROM 3.11"};

inline Lease leaseRom1(const wchar_t* name, std::string_view verifiedRom0) {
    for (const auto& pair : {us39001, us77001}) {
        if (verifiedRom0 != pair.rom0Sha256)
            continue;
        std::string reason;
        try {
            return Lease(name, pair.size, pair.digest, pair.algorithm);
        } catch (const std::runtime_error& e) {
            reason = e.what();
        }
        throw std::runtime_error("ROM1 " + reason + ". Select your own complete " +
                                 std::string(pair.description) + " and matching ROM0.");
    }
    throw std::runtime_error("ROM1 unsupported ROM0 family");
}
} // namespace iop
