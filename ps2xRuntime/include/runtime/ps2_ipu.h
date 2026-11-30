#pragma once

// Model of the PS2 Image Processing Unit (IPU): the MPEG-2 block decoder / colour converter the EE reaches
// through IPU_CMD (0x10002000), IPU_CTRL (0x10002010), IPU_BP (0x10002020), IPU_TOP (0x10002030), the two
// FIFOs (0x10007000 out, 0x10007010 in) and DMA channels 3 (fromIPU) and 4 (toIPU).
//
// Self-contained and header-only so the runtime (ps2_memory.cpp) and the offline test compile the same code.
//
// Written from the MPEG-2 video specification (ISO/IEC 13818-2: tables B-1, B-12 .. B-15, the scans, intra
// dequantisation, mismatch control) and from the public description of the IPU's registers and commands.
// What is modelled: BCLR, IDEC, BDEC (intra macroblocks), FDEC, SETIQ, SETVQ, CSC, SETTH.
// Not modelled (reported once on stderr, the command ends with the error flag): VDEC, PACK, non-intra BDEC,
// dithering, transfers to / from the scratchpad.
//
// Nothing here was checked against a console. The behaviour was compared (2026-11-30) with a description of
// what the PCSX2 emulator does; no PCSX2 code was copied. Where the two agree: the command set and bit fields,
// the IDEC / BDEC bit sequences, the end-of-command zero-byte / start-code check, DC prediction, the quantiser
// scale tables, saturation, the MPEG-1 variant, the colour conversion constants and chroma sampling, the
// threshold and SGN rules, the output formats, and that every finished command, BCLR and a reset raise INTC 8.
// Where this model deliberately differs from PCSX2 (neither side is proven against hardware):
//  - inverse DCT: the double-precision reference transform here, a fixed-point one there (results can differ
//    by 1);
//  - mismatch control (ISO/IEC 13818-2 7.4.4) is applied here for MPEG-2 streams and not there (changes the
//    lowest bit of one coefficient);
//  - with alternate scan the weighting matrix is applied by raster position here (the specification's rule)
//    and by scan index there; identical for the usual zig-zag scan;
//  - IDEC's initial quantiser scale is mapped like every other scale code here and used raw there; identical
//    for the usual value 0.
// Still unknown: the RGB16 alpha bit, dithering, and timing (the unit is run to completion at once, so a
// command never overlaps the EE code that follows it).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2x::ipu
{
    struct DmaChannel
    {
        uint32_t chcr = 0u;
        uint32_t madr = 0u;
        uint32_t qwc = 0u;
        [[nodiscard]] bool active() const noexcept { return (chcr & 0x100u) != 0u && qwc != 0u; }
    };

    struct Interrupt
    {
        bool dmac;      // true: DMAC cause (3 = fromIPU, 4 = toIPU); false: INTC cause (8 = IPU)
        uint32_t cause;
    };

    namespace detail
    {
        struct VlcCode
        {
            const char *bits;
            int run;   // -1: end of block, -2: escape
            int level;
        };

        // ISO/IEC 13818-2 table B-14 (DCT coefficients table zero), without the sign bit.
        inline constexpr VlcCode kTableB14[] = {
            {"10", -1, 0}, {"11", 0, 1}, {"011", 1, 1}, {"0100", 0, 2}, {"0101", 2, 1}, {"00101", 0, 3},
            {"00111", 3, 1}, {"00110", 4, 1}, {"000110", 1, 2}, {"000111", 5, 1}, {"000101", 6, 1},
            {"000100", 7, 1}, {"0000110", 0, 4}, {"0000100", 2, 2}, {"0000111", 8, 1}, {"0000101", 9, 1},
            {"000001", -2, 0}, {"00100110", 0, 5}, {"00100001", 0, 6}, {"00100101", 1, 3}, {"00100100", 3, 2},
            {"00100111", 10, 1}, {"00100011", 11, 1}, {"00100010", 12, 1}, {"00100000", 13, 1},
            {"0000001010", 0, 7}, {"0000001100", 1, 4}, {"0000001011", 2, 3}, {"0000001111", 4, 2},
            {"0000001001", 5, 2}, {"0000001110", 14, 1}, {"0000001101", 15, 1}, {"0000001000", 16, 1},
            {"000000011101", 0, 8}, {"000000011000", 0, 9}, {"000000010011", 0, 10}, {"000000010000", 0, 11},
            {"000000011011", 1, 5}, {"000000010100", 2, 4}, {"000000011100", 3, 3}, {"000000010010", 4, 3},
            {"000000011110", 6, 2}, {"000000010101", 7, 2}, {"000000010001", 8, 2}, {"000000011111", 17, 1},
            {"000000011010", 18, 1}, {"000000011001", 19, 1}, {"000000010111", 20, 1}, {"000000010110", 21, 1},
            {"0000000011010", 0, 12}, {"0000000011001", 0, 13}, {"0000000011000", 0, 14},
            {"0000000010111", 0, 15}, {"0000000010110", 1, 6}, {"0000000010101", 1, 7},
            {"0000000010100", 2, 5}, {"0000000010011", 3, 4}, {"0000000010010", 5, 3},
            {"0000000010001", 9, 2}, {"0000000010000", 10, 2}, {"0000000011111", 22, 1},
            {"0000000011110", 23, 1}, {"0000000011101", 24, 1}, {"0000000011100", 25, 1},
            {"0000000011011", 26, 1},
            {"00000000011111", 0, 16}, {"00000000011110", 0, 17}, {"00000000011101", 0, 18},
            {"00000000011100", 0, 19}, {"00000000011011", 0, 20}, {"00000000011010", 0, 21},
            {"00000000011001", 0, 22}, {"00000000011000", 0, 23}, {"00000000010111", 0, 24},
            {"00000000010110", 0, 25}, {"00000000010101", 0, 26}, {"00000000010100", 0, 27},
            {"00000000010011", 0, 28}, {"00000000010010", 0, 29}, {"00000000010001", 0, 30},
            {"00000000010000", 0, 31},
            {"000000000011000", 0, 32}, {"000000000010111", 0, 33}, {"000000000010110", 0, 34},
            {"000000000010101", 0, 35}, {"000000000010100", 0, 36}, {"000000000010011", 0, 37},
            {"000000000010010", 0, 38}, {"000000000010001", 0, 39}, {"000000000010000", 0, 40},
            {"000000000011111", 1, 8}, {"000000000011110", 1, 9}, {"000000000011101", 1, 10},
            {"000000000011100", 1, 11}, {"000000000011011", 1, 12}, {"000000000011010", 1, 13},
            {"000000000011001", 1, 14},
            {"0000000000010011", 1, 15}, {"0000000000010010", 1, 16}, {"0000000000010001", 1, 17},
            {"0000000000010000", 1, 18}, {"0000000000010100", 6, 3}, {"0000000000011010", 11, 2},
            {"0000000000011001", 12, 2}, {"0000000000011000", 13, 2}, {"0000000000010111", 14, 2},
            {"0000000000010110", 15, 2}, {"0000000000010101", 16, 2}, {"0000000000011111", 27, 1},
            {"0000000000011110", 28, 1}, {"0000000000011101", 29, 1}, {"0000000000011100", 30, 1},
            {"0000000000011011", 31, 1},
        };

        // ISO/IEC 13818-2 table B-15 (DCT coefficients table one, intra_vlc_format = 1), without the sign bit.
        inline constexpr VlcCode kTableB15[] = {
            {"0110", -1, 0}, {"10", 0, 1}, {"010", 1, 1}, {"110", 0, 2}, {"00101", 2, 1}, {"0111", 0, 3},
            {"00111", 3, 1}, {"000110", 4, 1}, {"00110", 1, 2}, {"000111", 5, 1}, {"0000110", 6, 1},
            {"0000100", 7, 1}, {"11100", 0, 4}, {"0000111", 2, 2}, {"0000101", 8, 1}, {"1111000", 9, 1},
            {"000001", -2, 0}, {"11101", 0, 5}, {"000101", 0, 6}, {"1111001", 1, 3}, {"00100110", 3, 2},
            {"1111010", 10, 1}, {"00100001", 11, 1}, {"00100101", 12, 1}, {"00100100", 13, 1},
            {"000100", 0, 7}, {"00100111", 1, 4}, {"11111100", 2, 3}, {"11111101", 4, 2},
            {"000000100", 5, 2}, {"000000101", 14, 1}, {"000000111", 15, 1}, {"0000001101", 16, 1},
            {"1111011", 0, 8}, {"1111100", 0, 9}, {"00100011", 0, 10}, {"00100010", 0, 11},
            {"00100000", 1, 5}, {"0000001100", 2, 4}, {"000000011100", 3, 3}, {"000000010010", 4, 3},
            {"000000011110", 6, 2}, {"000000010101", 7, 2}, {"000000010001", 8, 2}, {"000000011111", 17, 1},
            {"000000011010", 18, 1}, {"000000011001", 19, 1}, {"000000010111", 20, 1}, {"000000010110", 21, 1},
            {"11111010", 0, 12}, {"11111011", 0, 13}, {"11111110", 0, 14}, {"11111111", 0, 15},
            {"0000000010110", 1, 6}, {"0000000010101", 1, 7}, {"0000000010100", 2, 5},
            {"0000000010011", 3, 4}, {"0000000010010", 5, 3}, {"0000000010001", 9, 2},
            {"0000000010000", 10, 2}, {"0000000011111", 22, 1}, {"0000000011110", 23, 1},
            {"0000000011101", 24, 1}, {"0000000011100", 25, 1}, {"0000000011011", 26, 1},
            {"00000000011111", 0, 16}, {"00000000011110", 0, 17}, {"00000000011101", 0, 18},
            {"00000000011100", 0, 19}, {"00000000011011", 0, 20}, {"00000000011010", 0, 21},
            {"00000000011001", 0, 22}, {"00000000011000", 0, 23}, {"00000000010111", 0, 24},
            {"00000000010110", 0, 25}, {"00000000010101", 0, 26}, {"00000000010100", 0, 27},
            {"00000000010011", 0, 28}, {"00000000010010", 0, 29}, {"00000000010001", 0, 30},
            {"00000000010000", 0, 31},
            {"000000000011000", 0, 32}, {"000000000010111", 0, 33}, {"000000000010110", 0, 34},
            {"000000000010101", 0, 35}, {"000000000010100", 0, 36}, {"000000000010011", 0, 37},
            {"000000000010010", 0, 38}, {"000000000010001", 0, 39}, {"000000000010000", 0, 40},
            {"000000000011111", 1, 8}, {"000000000011110", 1, 9}, {"000000000011101", 1, 10},
            {"000000000011100", 1, 11}, {"000000000011011", 1, 12}, {"000000000011010", 1, 13},
            {"000000000011001", 1, 14},
            {"0000000000010011", 1, 15}, {"0000000000010010", 1, 16}, {"0000000000010001", 1, 17},
            {"0000000000010000", 1, 18}, {"0000000000010100", 6, 3}, {"0000000000011010", 11, 2},
            {"0000000000011001", 12, 2}, {"0000000000011000", 13, 2}, {"0000000000010111", 14, 2},
            {"0000000000010110", 15, 2}, {"0000000000010101", 16, 2}, {"0000000000011111", 27, 1},
            {"0000000000011110", 28, 1}, {"0000000000011101", 29, 1}, {"0000000000011100", 30, 1},
            {"0000000000011011", 31, 1},
        };

        // Tables B-12 / B-13: dct_dc_size_luminance / dct_dc_size_chrominance. `level` is the size.
        inline constexpr VlcCode kDcSizeLuma[] = {
            {"100", 0, 0}, {"00", 0, 1}, {"01", 0, 2}, {"101", 0, 3}, {"110", 0, 4}, {"1110", 0, 5},
            {"11110", 0, 6}, {"111110", 0, 7}, {"1111110", 0, 8}, {"11111110", 0, 9}, {"111111110", 0, 10},
            {"111111111", 0, 11},
        };
        inline constexpr VlcCode kDcSizeChroma[] = {
            {"00", 0, 0}, {"01", 0, 1}, {"10", 0, 2}, {"110", 0, 3}, {"1110", 0, 4}, {"11110", 0, 5},
            {"111110", 0, 6}, {"1111110", 0, 7}, {"11111110", 0, 8}, {"111111110", 0, 9},
            {"1111111110", 0, 10}, {"1111111111", 0, 11},
        };

        // Table B-1: macroblock_address_increment. `level` is the increment; run -2 = escape, -3 = stuffing.
        inline constexpr VlcCode kAddressIncrement[] = {
            {"1", 0, 1}, {"011", 0, 2}, {"010", 0, 3}, {"0011", 0, 4}, {"0010", 0, 5}, {"00011", 0, 6},
            {"00010", 0, 7}, {"0000111", 0, 8}, {"0000110", 0, 9}, {"00001011", 0, 10}, {"00001010", 0, 11},
            {"00001001", 0, 12}, {"00001000", 0, 13}, {"00000111", 0, 14}, {"00000110", 0, 15},
            {"0000010111", 0, 16}, {"0000010110", 0, 17}, {"0000010101", 0, 18}, {"0000010100", 0, 19},
            {"0000010011", 0, 20}, {"0000010010", 0, 21}, {"00000100011", 0, 22}, {"00000100010", 0, 23},
            {"00000100001", 0, 24}, {"00000100000", 0, 25}, {"00000011111", 0, 26}, {"00000011110", 0, 27},
            {"00000011101", 0, 28}, {"00000011100", 0, 29}, {"00000011011", 0, 30}, {"00000011010", 0, 31},
            {"00000011001", 0, 32}, {"00000011000", 0, 33}, {"00000001000", -2, 0}, {"00000001111", -3, 0},
        };

        struct VlcEntry
        {
            uint8_t length = 0u; // 0: no such code
            int8_t run = 0;
            int16_t level = 0;
        };

        // Lookup by the next 16 bits of the stream.
        struct VlcTable
        {
            std::vector<VlcEntry> entries;
            bool prefixFree = true;

            template <size_t N>
            explicit VlcTable(const VlcCode (&codes)[N]) : entries(65536u)
            {
                for (const VlcCode &code : codes)
                {
                    const unsigned length = static_cast<unsigned>(std::strlen(code.bits));
                    uint32_t value = 0u;
                    for (unsigned i = 0; i < length; ++i)
                        value = (value << 1) | static_cast<uint32_t>(code.bits[i] == '1');
                    const uint32_t first = value << (16u - length);
                    const uint32_t count = 1u << (16u - length);
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        VlcEntry &entry = entries[first + i];
                        if (entry.length != 0u)
                            prefixFree = false;
                        entry.length = static_cast<uint8_t>(length);
                        entry.run = static_cast<int8_t>(code.run);
                        entry.level = static_cast<int16_t>(code.level);
                    }
                }
            }
        };

        inline const VlcTable &tableB14() { static const VlcTable t(kTableB14); return t; }
        inline const VlcTable &tableB15() { static const VlcTable t(kTableB15); return t; }
        inline const VlcTable &tableDcLuma() { static const VlcTable t(kDcSizeLuma); return t; }
        inline const VlcTable &tableDcChroma() { static const VlcTable t(kDcSizeChroma); return t; }
        inline const VlcTable &tableAddressIncrement() { static const VlcTable t(kAddressIncrement); return t; }

        inline constexpr uint8_t kZigZag[64] = {
            0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
            41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
            30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
        inline constexpr uint8_t kAlternate[64] = {
            0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11,
            4, 12, 19, 27, 34, 42, 50, 58, 35, 43, 51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44,
            52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63};
        inline constexpr uint8_t kNonLinearScale[32] = {
            0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22,
            24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

        // Double-precision reference inverse DCT (the transform the specification's accuracy rules refer to).
        inline void inverseDct(const int16_t *in, int *out)
        {
            static const struct Basis
            {
                double c[8][8];
                Basis()
                {
                    const double pi = 3.14159265358979323846;
                    for (int freq = 0; freq < 8; ++freq)
                    {
                        const double scale = freq == 0 ? std::sqrt(0.125) : 0.5;
                        for (int time = 0; time < 8; ++time)
                            c[freq][time] = scale * std::cos((pi / 8.0) * freq * (time + 0.5));
                    }
                }
            } basis;
            double tmp[64];
            for (int i = 0; i < 8; ++i)
                for (int j = 0; j < 8; ++j)
                {
                    double partial = 0.0;
                    for (int k = 0; k < 8; ++k)
                        partial += basis.c[k][j] * in[8 * i + k];
                    tmp[8 * i + j] = partial;
                }
            for (int j = 0; j < 8; ++j)
                for (int i = 0; i < 8; ++i)
                {
                    double partial = 0.0;
                    for (int k = 0; k < 8; ++k)
                        partial += basis.c[k][i] * tmp[8 * k + j];
                    const int v = static_cast<int>(std::floor(partial + 0.5));
                    out[8 * i + j] = v < -256 ? -256 : v > 255 ? 255 : v;
                }
        }
    }

    class Ipu
    {
    public:
        // DMA channel registers; the owner mirrors the guest-visible registers into / out of these.
        DmaChannel toIpu;   // channel 4
        DmaChannel fromIpu; // channel 3
        // Interrupts raised since the owner last cleared this, in order.
        std::vector<Interrupt> interrupts;
        // Diagnostics.
        bool trace = false;
        uint64_t commandsStarted = 0u;
        uint64_t macroblocksDecoded = 0u;
        uint64_t startCodesSeen = 0u;
        uint64_t errors = 0u;
        // Coverage of the coefficient tables, for the offline test: [table][entry index in the 16-bit lookup].
        std::vector<uint8_t> *coverage = nullptr;

        Ipu() { reset(); }

        void reset()
        {
            m_in.clear();
            m_bitPos = 0u;
            m_droppedBits = 0u;
            m_out.clear();
            m_outPos = 0u;
            m_phase = Phase::Idle;
            m_command = 0u;
            m_busy = false;
            m_ecd = false;
            m_scd = false;
            m_ctrl = 0u;
            m_data = 0u;
            m_cbp = 0u;
            m_th0 = m_th1 = 0u;
            m_dcPred[0] = m_dcPred[1] = m_dcPred[2] = 128;
            m_skipPending = 0u;
            for (int i = 0; i < 64; ++i)
                m_intraMatrix[i] = m_nonIntraMatrix[i] = 16u;
            m_vq.fill(0u);
        }

        // ---- registers -------------------------------------------------------------------------------

        void writeControl(uint32_t value)
        {
            if ((value & 0x40000000u) != 0u)
            {
                // RST: stop whatever is running, empty both FIFOs, clear the thresholds. Matrices survive.
                m_in.clear();
                m_bitPos = 0u;
                m_droppedBits = 0u;
                m_out.clear();
                m_outPos = 0u;
                m_phase = Phase::Idle;
                m_busy = false;
                m_ecd = m_scd = false;
                m_skipPending = 0u;
                m_th0 = m_th1 = 0u;
                interrupts.push_back({false, 8u});
            }
            m_ctrl = value & 0x07F30000u; // IDP 16-17, AS 20, IVF 21, QST 22, MP1 23, PCT 24-26
            if (trace)
                std::fprintf(stderr, "[ipu] CTRL=0x%08x\n", value);
        }

        [[nodiscard]] uint32_t readControl() const
        {
            return std::min<uint32_t>(8u, static_cast<uint32_t>(unreadInputBits() / 128u)) |
                   (std::min<uint32_t>(8u, static_cast<uint32_t>(pendingOutput() / 16u)) << 4) |
                   (m_cbp << 8) | (m_ecd ? 0x4000u : 0u) | (m_scd ? 0x8000u : 0u) | m_ctrl |
                   (m_busy ? 0x80000000u : 0u);
        }

        // IPU_CMD read: low word = result of FDEC / VDEC, bit 63 = busy.
        [[nodiscard]] uint64_t readCommand() const
        {
            return static_cast<uint64_t>(m_data) | (m_busy ? 0x8000000000000000ull : 0ull);
        }

        // IPU_BP: bit position inside the current quadword, quadwords waiting in the FIFO.
        [[nodiscard]] uint32_t readBitPosition() const
        {
            const uint32_t fifo = std::min<uint32_t>(8u, static_cast<uint32_t>(unreadInputBits() / 128u));
            return static_cast<uint32_t>(m_bitPos % 128u) | (fifo << 8);
        }

        // IPU_TOP: the next 32 bits of the stream (bit 63 set while they are not available).
        [[nodiscard]] uint64_t readTop()
        {
            Reader reader{this, m_bitPos};
            const uint32_t bits = reader.peek(32);
            return reader.has(32) ? static_cast<uint64_t>(bits) : 0x8000000000000000ull;
        }

        void writeCommand(uint32_t value)
        {
            ++commandsStarted;
            m_command = value;
            const uint32_t code = value >> 28;
            if (trace)
                std::fprintf(stderr, "[ipu] CMD=0x%08x ctrl=0x%08x in(madr=0x%x qwc=%u chcr=0x%x) out(madr=0x%x qwc=%u chcr=0x%x) unread=%zu bits pendingOut=%zu\n",
                             value, m_ctrl, toIpu.madr, toIpu.qwc, toIpu.chcr, fromIpu.madr, fromIpu.qwc,
                             fromIpu.chcr, unreadInputBits(), pendingOutput());
            if (code == 0u)
            {
                // BCLR: empty the input FIFO, set the bit position, drop the running command.
                if (trace && pendingOutput() != 0u)
                    std::fprintf(stderr, "[ipu] BCLR with %zu output bytes still undelivered\n", pendingOutput());
                m_in.clear();
                m_bitPos = value & 0x7Fu;
                m_droppedBits = 0u;
                m_phase = Phase::Idle;
                m_busy = false;
                m_skipPending = 0u;
                interrupts.push_back({false, 8u});
                return;
            }
            m_busy = true;
            m_ecd = false;
            m_scd = false;
            m_phase = Phase::Start;
            m_first = true;
            m_skipPending = (code == 1u || code == 2u || code == 3u || code == 4u || code == 5u) ? (value & 0x3Fu) : 0u;
            m_remaining = code == 7u ? (value & 0x7FFu) : 0u;
        }

        // ---- FIFOs -----------------------------------------------------------------------------------

        void pushInput(const uint8_t *quadword) { m_in.insert(m_in.end(), quadword, quadword + 16); }

        bool popOutput(uint8_t *quadword)
        {
            if (pendingOutput() < 16u)
                return false;
            std::memcpy(quadword, m_out.data() + m_outPos, 16u);
            m_outPos += 16u;
            return true;
        }

        // ---- execution -------------------------------------------------------------------------------

        // Runs the current command as far as the input and output allow. `ram` is guest main memory.
        void run(uint8_t *ram, uint32_t ramSize)
        {
            m_ram = ram;
            m_ramSize = ramSize;
            for (int guard = 0; guard < 1 << 20; ++guard)
            {
                drainOutput();
                if (m_phase == Phase::Idle)
                    break;
                if (m_phase == Phase::Output)
                {
                    if (pendingOutput() > 8u * 16u)
                        break; // the output FIFO is full and nobody is taking the data
                    m_phase = m_afterOutput;
                    continue;
                }
                if (!step())
                    break;
            }
            // Keep the input FIFO topped up the way the DMA channel would.
            while (unreadInputBits() / 128u < 8u && pullQuadword())
            {
            }
            compact();
            m_ram = nullptr;
        }

        [[nodiscard]] bool busy() const noexcept { return m_busy; }
        [[nodiscard]] size_t pendingOutput() const noexcept { return m_out.size() - m_outPos; }
        [[nodiscard]] const uint8_t *intraMatrix() const noexcept { return m_intraMatrix; }
        // Bits consumed since the last BCLR / reset (diagnostic; the test uses it to follow the stream).
        [[nodiscard]] uint64_t streamPosition() const noexcept { return m_droppedBits + m_bitPos; }

    private:
        enum class Phase { Idle, Start, Output, Tail };

        struct Reader
        {
            Ipu *ipu;
            size_t pos;
            bool starved = false;

            // True when `count` more bits are really there (pulling from the DMA channel if needed).
            bool has(unsigned count) { return ipu->ensureBits(pos + count); }
            // The next `count` bits; bits past the end of the available input read as zero.
            uint32_t peek(unsigned count)
            {
                (void)ipu->ensureBits(pos + count);
                uint64_t value = 0u;
                const size_t first = pos >> 3;
                const size_t last = (pos + count + 7u) >> 3;
                for (size_t i = first; i < last; ++i)
                    value = (value << 8) | (i < ipu->m_in.size() ? ipu->m_in[i] : 0u);
                const unsigned spare = static_cast<unsigned>((last << 3) - (pos + count));
                return static_cast<uint32_t>((value >> spare) & ((count >= 32u) ? 0xFFFFFFFFull : ((1ull << count) - 1ull)));
            }
            // Consuming bits that are not there yet marks the reader starved: the caller retries later.
            void skip(unsigned count)
            {
                if (!has(count))
                    starved = true;
                pos += count;
            }
            uint32_t get(unsigned count)
            {
                const uint32_t value = peek(count);
                skip(count);
                return value;
            }
            // A table lookup found no code: an error if 16 real bits were looked at, otherwise "not yet".
            bool noCode()
            {
                if (!has(16))
                    starved = true;
                return starved;
            }
        };

        [[nodiscard]] size_t unreadInputBits() const noexcept
        {
            const size_t total = m_in.size() * 8u;
            return total > m_bitPos ? total - m_bitPos : 0u;
        }

        bool pullQuadword()
        {
            if (!toIpu.active() || m_ram == nullptr)
                return false;
            if ((toIpu.madr & 0x80000000u) != 0u)
            {
                unsupported("toIPU transfer from the scratchpad");
                return false;
            }
            const uint32_t address = toIpu.madr & 0x1FFFFFF0u;
            if (static_cast<uint64_t>(address) + 16u > m_ramSize)
                return false;
            m_in.insert(m_in.end(), m_ram + address, m_ram + address + 16u);
            toIpu.madr += 16u;
            if (--toIpu.qwc == 0u)
            {
                toIpu.chcr &= ~0x100u;
                interrupts.push_back({true, 4u});
            }
            return true;
        }

        bool ensureBits(size_t endBit)
        {
            while (m_in.size() * 8u < endBit)
                if (!pullQuadword())
                    return false;
            return true;
        }

        void drainOutput()
        {
            while (pendingOutput() >= 16u && fromIpu.active() && m_ram != nullptr)
            {
                if ((fromIpu.madr & 0x80000000u) != 0u)
                {
                    unsupported("fromIPU transfer to the scratchpad");
                    return;
                }
                const uint32_t address = fromIpu.madr & 0x1FFFFFF0u;
                if (static_cast<uint64_t>(address) + 16u > m_ramSize)
                    return;
                std::memcpy(m_ram + address, m_out.data() + m_outPos, 16u);
                m_outPos += 16u;
                fromIpu.madr += 16u;
                if (--fromIpu.qwc == 0u)
                {
                    fromIpu.chcr &= ~0x100u;
                    interrupts.push_back({true, 3u});
                }
            }
            if (m_outPos != 0u && m_outPos == m_out.size())
            {
                m_out.clear();
                m_outPos = 0u;
            }
        }

        void compact()
        {
            const size_t quadwords = m_bitPos / 128u;
            if (quadwords != 0u && quadwords * 16u <= m_in.size())
            {
                m_in.erase(m_in.begin(), m_in.begin() + static_cast<std::ptrdiff_t>(quadwords * 16u));
                m_bitPos -= quadwords * 128u;
                m_droppedBits += quadwords * 128u;
            }
        }

        void unsupported(const char *what)
        {
            static bool reported[8] = {};
            const unsigned slot = static_cast<unsigned>(std::strlen(what)) & 7u;
            if (!reported[slot] || trace)
            {
                reported[slot] = true;
                std::fprintf(stderr, "[ipu] NOT MODELLED: %s (command 0x%08x)\n", what, m_command);
            }
        }

        void finish(bool error)
        {
            if (error)
            {
                m_ecd = true;
                ++errors;
                if (trace)
                    std::fprintf(stderr, "[ipu] command 0x%08x ended with an error\n", m_command);
            }
            m_phase = Phase::Idle;
            m_busy = false;
            interrupts.push_back({false, 8u});
        }

        void emitThenTail()
        {
            m_phase = Phase::Output;
            m_afterOutput = Phase::Tail;
        }

        // One step of the current command. Returns false when it cannot continue yet (waiting for input).
        bool step()
        {
            if (m_skipPending != 0u)
            {
                Reader reader{this, m_bitPos};
                if (!reader.has(m_skipPending))
                    return false;
                m_bitPos += m_skipPending;
                m_skipPending = 0u;
            }
            const uint32_t code = m_command >> 28;
            if (m_phase == Phase::Tail)
                return code == 7u ? cscNext() : tail(code == 1u);
            switch (code)
            {
            case 1u: return idecMacroblock();
            case 2u: return bdecMacroblock();
            case 3u:
                unsupported("VDEC");
                finish(true);
                return true;
            case 4u: return fdec();
            case 5u: return setIq();
            case 6u: return setVq();
            case 7u: return cscMacroblock();
            case 8u:
                unsupported("PACK");
                finish(true);
                return true;
            case 9u:
                m_th0 = m_command & 0x1FFu;
                m_th1 = (m_command >> 16) & 0x1FFu;
                finish(false);
                return true;
            default:
                unsupported("reserved command");
                finish(true);
                return true;
            }
        }

        bool fdec()
        {
            Reader reader{this, m_bitPos};
            const uint32_t bits = reader.peek(32);
            if (!reader.has(32))
                return false;
            m_data = bits;
            finish(false);
            return true;
        }

        bool setIq()
        {
            Reader reader{this, m_bitPos};
            uint8_t values[64];
            for (uint8_t &value : values)
                value = static_cast<uint8_t>(reader.get(8));
            if (reader.starved)
                return false;
            m_bitPos = reader.pos;
            std::memcpy((m_command & 0x08000000u) ? m_nonIntraMatrix : m_intraMatrix, values, 64u);
            finish(false);
            return true;
        }

        bool setVq()
        {
            Reader reader{this, m_bitPos};
            std::array<uint16_t, 16> values{};
            for (uint16_t &value : values)
            {
                const uint32_t low = reader.get(8);
                value = static_cast<uint16_t>(low | (reader.get(8) << 8));
            }
            if (reader.starved)
                return false;
            m_bitPos = reader.pos;
            m_vq = values;
            finish(false);
            return true;
        }

        [[nodiscard]] int quantiserScale(uint32_t scaleCode) const
        {
            return (m_ctrl & 0x00400000u) ? detail::kNonLinearScale[scaleCode & 31u] : static_cast<int>((scaleCode & 31u) << 1);
        }

        void resetDcPrediction()
        {
            const int precision = static_cast<int>((m_ctrl >> 16) & 3u);
            m_dcPred[0] = m_dcPred[1] = m_dcPred[2] = 128 << precision;
        }

        // Decodes one intra block into `coefficients` (raster order, already dequantised). False: bad code.
        bool intraBlock(Reader &reader, int component, int scale, int16_t *coefficients)
        {
            std::memset(coefficients, 0, 64u * sizeof(int16_t));
            const detail::VlcTable &dcTable = component == 0 ? detail::tableDcLuma() : detail::tableDcChroma();
            const detail::VlcEntry dc = dcTable.entries[reader.peek(16)];
            if (dc.length == 0u)
                return reader.noCode();
            reader.skip(dc.length);
            int difference = 0;
            if (dc.level != 0)
            {
                const int raw = static_cast<int>(reader.get(static_cast<unsigned>(dc.level)));
                difference = (raw & (1 << (dc.level - 1))) ? raw : raw - ((1 << dc.level) - 1);
            }
            m_dcPred[component] += difference;
            const int precision = static_cast<int>((m_ctrl >> 16) & 3u);
            const bool mpeg1 = (m_ctrl & 0x00800000u) != 0u;
            coefficients[0] = static_cast<int16_t>(m_dcPred[component] << (3 - precision));
            int sum = coefficients[0];

            const bool tableOne = (m_ctrl & 0x00200000u) != 0u && !mpeg1;
            const detail::VlcTable &acTable = tableOne ? detail::tableB15() : detail::tableB14();
            const uint8_t *scan = (m_ctrl & 0x00100000u) ? detail::kAlternate : detail::kZigZag;
            int index = 0;
            for (;;)
            {
                const uint32_t window = reader.peek(16);
                const detail::VlcEntry entry = acTable.entries[window];
                if (entry.length == 0u)
                    return reader.noCode();
                if (coverage != nullptr)
                    (*coverage)[(tableOne ? 65536u : 0u) + window] = 1u;
                reader.skip(entry.length);
                int run;
                int level;
                bool negative;
                if (entry.run == -1)
                    break; // end of block
                if (entry.run == -2)
                {
                    run = static_cast<int>(reader.get(6));
                    if (mpeg1)
                    {
                        level = static_cast<int>(reader.get(8));
                        if (level == 0)
                            level = static_cast<int>(reader.get(8));
                        else if (level == 128)
                            level = static_cast<int>(reader.get(8)) - 256;
                        else if (level > 128)
                            level -= 256;
                    }
                    else
                    {
                        level = static_cast<int>(reader.get(12));
                        if (level & 0x800)
                            level -= 0x1000;
                    }
                    negative = level < 0;
                    if (negative)
                        level = -level;
                }
                else
                {
                    run = entry.run;
                    level = entry.level;
                    negative = reader.get(1) != 0u;
                }
                if (reader.starved)
                    return true;
                index += run + 1;
                if (index > 63)
                    return false;
                const int position = scan[index];
                int value = (level * scale * m_weightIntraRaster[position]) >> 4;
                if (mpeg1 && value != 0)
                    value = (value - 1) | 1;
                if (negative)
                    value = -value;
                value = value < -2048 ? -2048 : value > 2047 ? 2047 : value;
                coefficients[position] = static_cast<int16_t>(value);
                sum += value;
            }
            if (!mpeg1 && (sum & 1) == 0)
                coefficients[63] ^= 1; // mismatch control
            return true;
        }

        // Decodes the six intra blocks of a macroblock into pixels (Y 16x16, Cb 8x8, Cr 8x8, each 0..255).
        bool intraMacroblock(Reader &reader, int scale, bool fieldDct, uint8_t *y, uint8_t *cb, uint8_t *cr)
        {
            for (int i = 0; i < 64; ++i)
                m_weightIntraRaster[detail::kZigZag[i]] = m_intraMatrix[i];
            int16_t coefficients[64];
            int samples[64];
            for (int block = 0; block < 6; ++block)
            {
                const int component = block < 4 ? 0 : block - 3;
                if (!intraBlock(reader, component, scale, coefficients))
                    return false;
                if (reader.starved)
                    return true;
                detail::inverseDct(coefficients, samples);
                for (int row = 0; row < 8; ++row)
                    for (int column = 0; column < 8; ++column)
                    {
                        const int v = samples[8 * row + column];
                        const uint8_t pixel = static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v);
                        if (block < 4)
                        {
                            const int x = (block & 1) * 8 + column;
                            const int line = fieldDct ? (block >> 1) + 2 * row : (block >> 1) * 8 + row;
                            y[16 * line + x] = pixel;
                        }
                        else
                            (block == 4 ? cb : cr)[8 * row + column] = pixel;
                    }
            }
            return true;
        }

        bool bdecMacroblock()
        {
            if ((m_command & 0x08000000u) == 0u)
            {
                unsupported("BDEC of a non-intra macroblock");
                finish(true);
                return true;
            }
            const int savedPrediction[3] = {m_dcPred[0], m_dcPred[1], m_dcPred[2]};
            if ((m_command & 0x04000000u) != 0u)
                resetDcPrediction();
            Reader reader{this, m_bitPos};
            uint8_t y[256], cb[64], cr[64];
            const bool ok = intraMacroblock(reader, quantiserScale((m_command >> 16) & 31u),
                                            (m_command & 0x02000000u) != 0u, y, cb, cr);
            if (reader.starved)
            {
                std::memcpy(m_dcPred, savedPrediction, sizeof(savedPrediction));
                return false;
            }
            if (!ok)
            {
                finish(true);
                return true;
            }
            m_bitPos = reader.pos;
            m_cbp = 0x3Fu;
            ++macroblocksDecoded;
            // Output: 384 signed 16-bit samples (Y 16x16, Cb 8x8, Cr 8x8).
            const size_t base = m_out.size();
            m_out.resize(base + 768u);
            uint8_t *out = m_out.data() + base;
            for (int i = 0; i < 256; ++i) { out[2 * i] = y[i]; out[2 * i + 1] = 0u; }
            for (int i = 0; i < 64; ++i) { out[512 + 2 * i] = cb[i]; out[513 + 2 * i] = 0u; }
            for (int i = 0; i < 64; ++i) { out[640 + 2 * i] = cr[i]; out[641 + 2 * i] = 0u; }
            emitThenTail();
            return true;
        }

        void colourConvert(const uint8_t *y, const uint8_t *cb, const uint8_t *cr)
        {
            const bool rgb16 = (m_command & 0x08000000u) != 0u;
            if ((m_command & 0x04000000u) != 0u)
                unsupported("dithering (DTE); converted without it");
            const size_t base = m_out.size();
            m_out.resize(base + (rgb16 ? 512u : 1024u));
            uint8_t *out = m_out.data() + base;
            for (int line = 0; line < 16; ++line)
                for (int x = 0; x < 16; ++x)
                {
                    const int luma = (0x95 * std::max(0, static_cast<int>(y[16 * line + x]) - 16)) >> 6;
                    const int u = static_cast<int>(cb[8 * (line >> 1) + (x >> 1)]) - 128;
                    const int v = static_cast<int>(cr[8 * (line >> 1) + (x >> 1)]) - 128;
                    const auto clamp = [](int value) { return value < 0 ? 0 : value > 255 ? 255 : value; };
                    int r = clamp((luma + ((0xCC * v) >> 6) + 1) >> 1);
                    int g = clamp((luma + ((-0x68 * v) >> 6) + ((-0x32 * u) >> 6) + 1) >> 1);
                    int b = clamp((luma + ((0x102 * u) >> 6) + 1) >> 1);
                    const auto below = [&](uint32_t threshold)
                    {
                        return static_cast<uint32_t>(r) < threshold && static_cast<uint32_t>(g) < threshold &&
                               static_cast<uint32_t>(b) < threshold;
                    };
                    // Below TH0 the whole pixel becomes zero (transparent black); below TH1 it is translucent.
                    int alpha = 0x80;
                    if (below(m_th0))
                        r = g = b = alpha = 0;
                    else if (below(m_th1))
                        alpha = 0x40;
                    if (m_signedOutput)
                    {
                        r ^= 0x80;
                        g ^= 0x80;
                        b ^= 0x80;
                    }
                    if (rgb16)
                    {
                        const uint16_t pixel = static_cast<uint16_t>((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) |
                                                                     (alpha == 0x40 ? 0x8000 : 0));
                        out[2 * (16 * line + x)] = static_cast<uint8_t>(pixel);
                        out[2 * (16 * line + x) + 1] = static_cast<uint8_t>(pixel >> 8);
                    }
                    else
                    {
                        uint8_t *pixel = out + 4 * (16 * line + x);
                        pixel[0] = static_cast<uint8_t>(r);
                        pixel[1] = static_cast<uint8_t>(g);
                        pixel[2] = static_cast<uint8_t>(b);
                        pixel[3] = static_cast<uint8_t>(alpha);
                    }
                }
        }

        bool idecMacroblock()
        {
            if (m_first)
            {
                resetDcPrediction();
                m_idecScale = quantiserScale((m_command >> 16) & 31u);
                m_first = false;
            }
            m_signedOutput = (m_command & 0x02000000u) != 0u; // SGN
            const int savedPrediction[3] = {m_dcPred[0], m_dcPred[1], m_dcPred[2]};
            Reader reader{this, m_bitPos};
            // macroblock_type for an I picture: '1' intra, '01' intra + quantiser.
            const uint32_t type = reader.peek(2);
            if (!reader.has(2))
                return false;
            if (type == 0u)
            {
                finish(true);
                return true;
            }
            const bool withQuantiser = (type & 2u) == 0u;
            reader.skip(withQuantiser ? 2u : 1u);
            bool fieldDct = false;
            if ((m_command & 0x01000000u) != 0u) // DTD: a dct_type bit is present
                fieldDct = reader.get(1) != 0u;
            int scale = m_idecScale;
            if (withQuantiser)
                scale = quantiserScale(reader.get(5));
            uint8_t y[256], cb[64], cr[64];
            const bool ok = intraMacroblock(reader, scale, fieldDct, y, cb, cr);
            if (reader.starved)
            {
                std::memcpy(m_dcPred, savedPrediction, sizeof(savedPrediction));
                return false;
            }
            if (!ok)
            {
                finish(true);
                return true;
            }
            m_idecScale = scale;
            m_bitPos = reader.pos;
            m_cbp = 0x3Fu;
            ++macroblocksDecoded;
            colourConvert(y, cb, cr);
            emitThenTail();
            return true;
        }

        // After a macroblock: a zero byte means "align and look for a start code"; IDEC otherwise reads the
        // address increment of the next macroblock.
        bool tail(bool idec)
        {
            Reader reader{this, m_bitPos};
            const uint32_t next = reader.peek(8);
            if (!reader.has(8))
                return false;
            if (next == 0u)
            {
                reader.pos = (reader.pos + 7u) & ~static_cast<size_t>(7u);
                for (;;)
                {
                    const uint32_t code = reader.peek(24);
                    if (!reader.has(24))
                        return false;
                    if (code != 0u)
                    {
                        if (code == 1u)
                        {
                            m_scd = true;
                            ++startCodesSeen;
                            if (trace)
                                std::fprintf(stderr, "[ipu] start code after a macroblock\n");
                        }
                        else
                            m_ecd = true;
                        break;
                    }
                    reader.skip(8);
                }
                m_bitPos = reader.pos;
                finish(false);
                return true;
            }
            if (!idec)
            {
                finish(false);
                return true;
            }
            int increment = 0;
            for (;;)
            {
                const detail::VlcEntry entry = detail::tableAddressIncrement().entries[reader.peek(16)];
                if (!reader.has(11)) // the longest code is 11 bits
                    return false;
                if (entry.length == 0u)
                {
                    // Not an address increment: end of the slice.
                    m_bitPos = reader.pos;
                    finish(false);
                    return true;
                }
                reader.skip(entry.length);
                if (entry.run == -2)
                    increment += 33;
                else if (entry.run != -3)
                {
                    increment += entry.level;
                    break;
                }
            }
            m_bitPos = reader.pos;
            if (increment != 1)
                resetDcPrediction();
            m_phase = Phase::Start;
            return true;
        }

        bool cscMacroblock()
        {
            if (m_remaining == 0u)
            {
                finish(false);
                return true;
            }
            Reader reader{this, m_bitPos};
            uint8_t raw[384];
            for (uint8_t &value : raw)
                value = static_cast<uint8_t>(reader.get(8));
            if (reader.starved)
                return false;
            m_bitPos = reader.pos;
            m_signedOutput = false;
            colourConvert(raw, raw + 256, raw + 320);
            --m_remaining;
            m_phase = Phase::Output;
            m_afterOutput = Phase::Tail;
            return true;
        }

        bool cscNext()
        {
            m_phase = Phase::Start;
            return true;
        }

        std::vector<uint8_t> m_in; // input FIFO contents plus what the unit has already taken in
        size_t m_bitPos = 0u;
        uint64_t m_droppedBits = 0u;
        std::vector<uint8_t> m_out; // output FIFO contents plus output the unit could not deliver yet
        size_t m_outPos = 0u;
        Phase m_phase = Phase::Idle;
        Phase m_afterOutput = Phase::Idle;
        uint32_t m_command = 0u;
        uint32_t m_ctrl = 0u;
        uint32_t m_data = 0u;
        uint32_t m_cbp = 0u;
        uint32_t m_th0 = 0u, m_th1 = 0u;
        uint32_t m_skipPending = 0u;
        uint32_t m_remaining = 0u;
        bool m_busy = false, m_ecd = false, m_scd = false, m_first = false, m_signedOutput = false;
        int m_dcPred[3] = {128, 128, 128};
        int m_idecScale = 0;
        uint8_t m_intraMatrix[64] = {};
        uint8_t m_nonIntraMatrix[64] = {};
        int m_weightIntraRaster[64] = {};
        std::array<uint16_t, 16> m_vq{};
        uint8_t *m_ram = nullptr;
        uint32_t m_ramSize = 0u;
    };

    // Interrupts the IPU raised through the memory layer since the last call, in order
    // (defined in ps2_memory.cpp; the runtime dispatches them to the guest's handlers).
    std::vector<Interrupt> consumeInterrupts();
}
