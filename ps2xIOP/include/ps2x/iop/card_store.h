#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace ps2x::iop
{
    namespace nand
    {
        inline constexpr uint32_t dataSize = 512;
        inline constexpr uint32_t pageSize = dataSize + 16;
        inline constexpr uint32_t pageCount = 16384;
        inline constexpr uint32_t pagesPerBlock = 16;
        inline constexpr uint32_t blockSize = pageSize * pagesPerBlock;
        inline constexpr uint32_t imageSize = pageCount * pageSize;
        using Page = std::array<uint8_t, pageSize>;

        template<uint32_t Extent>
        class Index
        {
        public:
            static constexpr std::optional<Index> from(uint32_t n) noexcept
            {
                if (n >= imageSize / Extent)
                    return std::nullopt;
                return Index(n * Extent);
            }

            constexpr uint32_t offset() const noexcept { return m_offset; }

        private:
            explicit constexpr Index(uint32_t offset) : m_offset(offset) {}
            uint32_t m_offset;
        };
        using PageIndex = Index<pageSize>;
        using BlockIndex = Index<blockSize>;
    }

    class CardStore
    {
    public:
        enum class Error { None, ReadOnly, Fault };
        virtual ~CardStore() = default;
        virtual Error programPage(nand::PageIndex page, std::span<const uint8_t, nand::pageSize> after) noexcept = 0;
        virtual Error eraseBlock(nand::BlockIndex block) noexcept = 0;
        virtual Error readPage(nand::PageIndex page, std::span<uint8_t, nand::pageSize> out) noexcept = 0;
    };
}
