// Offline check of the IPU model (ps2xRuntime/include/runtime/ps2_ipu.h) against an independent MPEG decoder.
//
//   ps2_ipu_reference_test <stream.m2v|.m1v> <decoded.yuv> [--raster-matrix]
//
// <stream> is an intra-only MPEG-1 / MPEG-2 video elementary stream and <decoded.yuv> the same stream decoded
// to raw yuv420p by FFmpeg (ps2xTest/reference/ipu_reference.py makes both from a synthetic picture, so no game
// data is involved). The test walks the stream's headers itself and hands every macroblock to the IPU model
// with a BDEC command, the way a game does, then compares the samples with FFmpeg's. It also decodes every
// slice with one IDEC command and checks that against BDEC + CSC.
//
// --raster-matrix loads the quantiser matrix in raster order instead of the stream's zig-zag order. That is
// wrong on purpose: with a non-default matrix the test must then FAIL, which shows it can.

#include "runtime/ps2_ipu.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
    using ps2x::ipu::Ipu;

    constexpr uint8_t kDefaultIntraZigZag[64] = {
        8, 16, 16, 19, 16, 19, 22, 22, 22, 22, 22, 22, 26, 24, 26, 27, 27, 27, 26, 26, 26, 26,
        27, 27, 27, 29, 29, 29, 34, 34, 34, 29, 29, 29, 27, 27, 29, 29, 32, 32, 34, 34, 37, 38,
        37, 35, 35, 34, 35, 38, 38, 40, 40, 40, 48, 48, 46, 46, 56, 56, 58, 69, 69, 83};

    struct Bits
    {
        const std::vector<uint8_t> &data;
        size_t pos;
        uint32_t peek(unsigned count) const
        {
            uint32_t value = 0u;
            for (unsigned i = 0; i < count; ++i)
            {
                const size_t bit = pos + i;
                const uint32_t b = (bit >> 3) < data.size() ? (data[bit >> 3] >> (7u - (bit & 7u))) & 1u : 0u;
                value = (value << 1) | b;
            }
            return value;
        }
        uint32_t get(unsigned count)
        {
            const uint32_t value = peek(count);
            pos += count;
            return value;
        }
    };

    std::vector<uint8_t> readFile(const char *path)
    {
        std::ifstream in(path, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    struct Picture
    {
        bool mpeg1 = true;
        uint32_t dcPrecision = 0u, qScaleType = 0u, intraVlcFormat = 0u, alternateScan = 0u;
        bool framePredFrameDct = true;
    };

    int fail(const char *message)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        return 1;
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return fail("usage: ps2_ipu_reference_test <stream> <decoded.yuv> [--raster-matrix]");
    const bool rasterMatrix = argc > 3 && std::strcmp(argv[3], "--raster-matrix") == 0;
    const std::vector<uint8_t> stream = readFile(argv[1]);
    const std::vector<uint8_t> reference = readFile(argv[2]);
    if (stream.empty() || reference.empty())
        return fail("could not read the stream or the reference");

    if (!ps2x::ipu::detail::tableB14().prefixFree || !ps2x::ipu::detail::tableB15().prefixFree ||
        !ps2x::ipu::detail::tableDcLuma().prefixFree || !ps2x::ipu::detail::tableDcChroma().prefixFree ||
        !ps2x::ipu::detail::tableAddressIncrement().prefixFree)
        return fail("a code table is not prefix-free (two codes overlap)");

    // "Guest memory": the stream at 0x100000 (so the model's DMA can fetch it), output buffers after it.
    constexpr uint32_t kStreamBase = 0x00100000u;
    constexpr uint32_t kOutBase = 0x00800000u;
    constexpr uint32_t kRamSize = 0x01000000u;
    std::vector<uint8_t> ram(kRamSize);
    if (stream.size() + 64u > kOutBase - kStreamBase)
        return fail("stream too large for the test");
    std::memcpy(ram.data() + kStreamBase, stream.data(), stream.size());

    std::vector<uint8_t> coverage(131072u);
    Ipu bdec, idec, csc;
    bdec.coverage = &coverage;

    uint32_t width = 0u, height = 0u;
    uint8_t intraZigZag[64];
    std::memcpy(intraZigZag, kDefaultIntraZigZag, 64u);
    Picture picture;
    int pictureIndex = -1;
    uint64_t samples = 0u, differing = 0u, beyondTolerance = 0u, macroblocks = 0u, idecMismatches = 0u;
    int worst = 0;
    uint64_t fieldDctMacroblocks = 0u;
    uint32_t lowestScale = 99u, highestScale = 0u;
    constexpr int kTolerance = 2; // two independent inverse DCTs may round differently

    const auto loadMatrix = [&](Ipu &ipu)
    {
        uint8_t loaded[64];
        if (rasterMatrix)
            for (int i = 0; i < 64; ++i)
                loaded[ps2x::ipu::detail::kZigZag[i]] = intraZigZag[i];
        else
            std::memcpy(loaded, intraZigZag, 64u);
        ipu.writeControl(0x40000000u);
        ipu.writeCommand(0u);
        for (int i = 0; i < 4; ++i)
            ipu.pushInput(loaded + 16 * i);
        ipu.writeCommand(0x50000000u);
        ipu.run(ram.data(), kRamSize);
        ipu.interrupts.clear();
    };

    size_t at = 0u;
    while (at + 4u <= stream.size())
    {
        if (!(stream[at] == 0u && stream[at + 1] == 0u && stream[at + 2] == 1u))
        {
            ++at;
            continue;
        }
        const uint8_t code = stream[at + 3];
        Bits bits{stream, (at + 4u) * 8u};
        at += 4u;
        if (code == 0xB3u)
        {
            width = bits.get(12);
            height = bits.get(12);
            bits.get(4 + 4 + 18 + 1 + 10 + 1);
            std::memcpy(intraZigZag, kDefaultIntraZigZag, 64u);
            if (bits.get(1))
                for (uint8_t &value : intraZigZag)
                    value = static_cast<uint8_t>(bits.get(8));
            picture = Picture{};
        }
        else if (code == 0xB5u)
        {
            const uint32_t id = bits.get(4);
            if (id == 1u)
                picture.mpeg1 = false;
            else if (id == 3u)
            {
                if (bits.get(1))
                    for (uint8_t &value : intraZigZag)
                        value = static_cast<uint8_t>(bits.get(8));
            }
            else if (id == 8u)
            {
                bits.get(16);
                picture.dcPrecision = bits.get(2);
                bits.get(2 + 1);
                picture.framePredFrameDct = bits.get(1) != 0u;
                bits.get(1);
                picture.qScaleType = bits.get(1);
                picture.intraVlcFormat = bits.get(1);
                picture.alternateScan = bits.get(1);
            }
        }
        else if (code == 0x00u)
        {
            ++pictureIndex;
            bits.get(10);
            if (bits.get(3) != 1u)
                return fail("the stream has a picture that is not intra-coded");
        }
        else if (code >= 0x01u && code <= 0xAFu)
        {
            if (width == 0u || (width & 15u) || (height & 15u))
                return fail("picture size missing or not a multiple of 16");
            const uint32_t mbWidth = width / 16u;
            const uint32_t row = code - 1u;
            const size_t frameBytes = static_cast<size_t>(width) * height * 3u / 2u;
            if (static_cast<size_t>(pictureIndex + 1) * frameBytes > reference.size())
                return fail("the reference has fewer pictures than the stream");
            const uint8_t *frame = reference.data() + static_cast<size_t>(pictureIndex) * frameBytes;
            const uint32_t control = (picture.dcPrecision << 16) | (picture.alternateScan << 20) |
                                     (picture.intraVlcFormat << 21) | (picture.qScaleType << 22) |
                                     (picture.mpeg1 ? 0x00800000u : 0u);
            const size_t sliceBit = bits.pos; // first bit after the start code
            const uint32_t sliceAddress = kStreamBase + static_cast<uint32_t>(sliceBit / 8u);
            const uint32_t quadwordBase = sliceAddress & ~15u;
            const uint32_t preBits = (sliceAddress - quadwordBase) * 8u;
            // Everything up to the end of the stream; past it the unit has to wait for input, as on the console.
            const uint32_t availableQwc = (kStreamBase + static_cast<uint32_t>(stream.size()) - quadwordBase + 15u) / 16u;

            // ---- BDEC, one macroblock per command ----
            loadMatrix(bdec);
            bdec.writeControl(control);
            bdec.writeCommand(preBits & 0x7Fu); // BCLR with the bit position inside the first quadword
            bdec.toIpu = {0x101u, quadwordBase, availableQwc};
            uint32_t scaleCode = bits.get(5);
            while (bits.get(1))
                bits.get(8);
            const uint32_t firstScaleCode = scaleCode;
            const size_t firstHeaderBit = bits.pos;
            std::vector<uint8_t> raw8Row(static_cast<size_t>(mbWidth) * 384u);
            int column = -1;
            bool firstInSlice = true;
            uint32_t firstMbHeaderBits = 0u;
            bool endOfSlice = false;
            while (!endOfSlice)
            {
                int increment = 0;
                for (;;)
                {
                    const auto entry = ps2x::ipu::detail::tableAddressIncrement().entries[bits.peek(16)];
                    if (entry.length == 0u)
                        return fail("bad macroblock address increment in the test stream");
                    bits.pos += entry.length;
                    if (entry.run == -2) increment += 33;
                    else if (entry.run != -3) { increment += entry.level; break; }
                }
                if (firstInSlice)
                    firstMbHeaderBits = static_cast<uint32_t>(bits.pos - firstHeaderBit);
                column += increment;
                bool quant = false;
                if (bits.peek(1)) bits.pos += 1;
                else if (bits.peek(2) == 1u) { bits.pos += 2; quant = true; }
                else return fail("bad macroblock type in the test stream");
                bool fieldDct = false;
                if (!picture.mpeg1 && !picture.framePredFrameDct)
                    fieldDct = bits.get(1) != 0u;
                if (quant)
                    scaleCode = bits.get(5);
                fieldDctMacroblocks += fieldDct ? 1u : 0u;
                lowestScale = scaleCode < lowestScale ? scaleCode : lowestScale;
                highestScale = scaleCode > highestScale ? scaleCode : highestScale;
                if (column < 0 || static_cast<uint32_t>(column) >= mbWidth)
                    return fail("macroblock column out of range in the test stream");

                const uint64_t ipuBit = bdec.streamPosition() - preBits + sliceBit;
                const uint64_t skip = bits.pos - ipuBit;
                if (skip > 63u)
                    return fail("macroblock header longer than BDEC can skip");
                bdec.fromIpu = {0x100u, kOutBase, 48u};
                bdec.writeControl(control);
                bdec.writeCommand(0x28000000u | ((firstInSlice || increment != 1) ? 0x04000000u : 0u) |
                                  (fieldDct ? 0x02000000u : 0u) | (scaleCode << 16) | static_cast<uint32_t>(skip));
                bdec.run(ram.data(), kRamSize);
                const uint32_t status = bdec.readControl();
                // The very last macroblock of a stream that does not end in a start code: the samples are
                // delivered, then the unit waits for more input (no IPU interrupt). That is not a failure.
                const bool waitingAtEnd = bdec.busy() && bdec.fromIpu.qwc == 0u && bdec.toIpu.qwc == 0u &&
                                          static_cast<uint32_t>(column) + 1u == mbWidth;
                if ((bdec.busy() && !waitingAtEnd) || (status & 0x4000u) || bdec.fromIpu.qwc != 0u)
                {
                    std::fprintf(stderr, "picture %d row %u column %d: BDEC busy=%d status=0x%08x qwc=%u\n",
                                 pictureIndex, row, column, bdec.busy() ? 1 : 0, status, bdec.fromIpu.qwc);
                    return fail("BDEC did not complete a macroblock");
                }
                bool sawDma = false, sawIpu = false;
                for (const auto &irq : bdec.interrupts)
                {
                    sawDma |= irq.dmac && irq.cause == 3u;
                    sawIpu |= !irq.dmac && irq.cause == 8u;
                }
                bdec.interrupts.clear();
                if (!sawDma || (!sawIpu && !waitingAtEnd) || (sawIpu && waitingAtEnd))
                    return fail("BDEC raised the wrong interrupts");
                firstInSlice = false;
                ++macroblocks;

                const uint8_t *out = ram.data() + kOutBase;
                uint8_t *raw8 = raw8Row.data() + static_cast<size_t>(column) * 384u;
                for (int i = 0; i < 384; ++i)
                {
                    if (out[2 * i + 1] != 0u)
                        return fail("BDEC sample outside 0..255");
                    raw8[i] = out[2 * i];
                }
                const auto compare = [&](int got, int want)
                {
                    const int d = got > want ? got - want : want - got;
                    ++samples;
                    if (d != 0) ++differing;
                    if (d > kTolerance) ++beyondTolerance;
                    if (d > worst) worst = d;
                };
                const uint8_t *yPlane = frame;
                const uint8_t *cbPlane = frame + static_cast<size_t>(width) * height;
                const uint8_t *crPlane = cbPlane + static_cast<size_t>(width) * height / 4u;
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x)
                        compare(raw8[16 * y + x], yPlane[(row * 16u + y) * width + column * 16 + x]);
                for (int y = 0; y < 8; ++y)
                    for (int x = 0; x < 8; ++x)
                    {
                        compare(raw8[256 + 8 * y + x], cbPlane[(row * 8u + y) * (width / 2u) + column * 8 + x]);
                        compare(raw8[320 + 8 * y + x], crPlane[(row * 8u + y) * (width / 2u) + column * 8 + x]);
                    }

                bits.pos = static_cast<size_t>(bdec.streamPosition() - preBits + sliceBit);
                endOfSlice = (status & 0x8000u) != 0u || waitingAtEnd; // the unit found the next start code
                if (!endOfSlice && static_cast<uint32_t>(column) + 1u >= mbWidth)
                    return fail("no start code seen after the last macroblock of a slice");
            }
            if (static_cast<uint32_t>(column) + 1u != mbWidth)
                return fail("a slice ended before the end of its row");

            // ---- the same slice with one IDEC command, against BDEC + CSC ----
            loadMatrix(idec);
            idec.writeControl(control);
            idec.writeCommand(preBits & 0x7Fu);
            idec.toIpu = {0x101u, quadwordBase, availableQwc};
            idec.fromIpu = {0x100u, kOutBase, mbWidth * 64u};
            const uint32_t idecSkip = static_cast<uint32_t>(firstHeaderBit - sliceBit) + firstMbHeaderBits;
            idec.writeCommand(0x10000000u | ((!picture.mpeg1 && !picture.framePredFrameDct) ? 0x01000000u : 0u) |
                              (firstScaleCode << 16) | idecSkip);
            idec.run(ram.data(), kRamSize);
            if ((idec.busy() && idec.toIpu.qwc != 0u) || idec.fromIpu.qwc != 0u || (idec.readControl() & 0x4000u))
                return fail("IDEC did not complete a slice");
            idec.interrupts.clear();
            std::vector<uint8_t> idecRgb(ram.begin() + kOutBase, ram.begin() + kOutBase + mbWidth * 1024u);

            constexpr uint32_t kRawBase = 0x00C00000u;
            std::memcpy(ram.data() + kRawBase, raw8Row.data(), raw8Row.size());
            csc.writeControl(0x40000000u);
            csc.writeCommand(0u);
            csc.toIpu = {0x101u, kRawBase, mbWidth * 24u};
            csc.fromIpu = {0x100u, kOutBase, mbWidth * 64u};
            csc.writeCommand(0x70000000u | mbWidth);
            csc.run(ram.data(), kRamSize);
            if (csc.busy() || csc.fromIpu.qwc != 0u)
                return fail("CSC did not complete");
            csc.interrupts.clear();
            if (std::memcmp(idecRgb.data(), ram.data() + kOutBase, idecRgb.size()) != 0)
                ++idecMismatches;
        }
    }

    const auto countCodes = [&](size_t table, const ps2x::ipu::detail::VlcCode *codes, size_t count)
    {
        size_t used = 0u;
        for (size_t i = 0; i < count; ++i)
        {
            const unsigned length = static_cast<unsigned>(std::strlen(codes[i].bits));
            uint32_t value = 0u;
            for (unsigned b = 0; b < length; ++b)
                value = (value << 1) | static_cast<uint32_t>(codes[i].bits[b] == '1');
            const uint32_t first = value << (16u - length);
            bool hit = false;
            for (uint32_t w = 0; w < (1u << (16u - length)) && !hit; ++w)
                hit = coverage[table * 65536u + first + w] != 0u;
            used += hit ? 1u : 0u;
        }
        return used;
    };
    const size_t b14 = countCodes(0u, ps2x::ipu::detail::kTableB14, std::size(ps2x::ipu::detail::kTableB14));
    const size_t b15 = countCodes(1u, ps2x::ipu::detail::kTableB15, std::size(ps2x::ipu::detail::kTableB15));

    std::printf("mpeg%d dc-precision=%u q-scale-type=%u intra-vlc-format=%u alternate-scan=%u field-dct-macroblocks=%llu "
                "scale-codes=%u..%u custom-matrix=%d\n",
                picture.mpeg1 ? 1 : 2, picture.dcPrecision, picture.qScaleType, picture.intraVlcFormat,
                picture.alternateScan, static_cast<unsigned long long>(fieldDctMacroblocks), lowestScale,
                highestScale, std::memcmp(intraZigZag, kDefaultIntraZigZag, 64u) != 0 ? 1 : 0);
    std::printf("pictures=%d macroblocks=%llu samples=%llu differing=%llu beyond+-%d=%llu worst=%d "
                "idec-slice-mismatches=%llu codes-used: B-14 %zu/%zu, B-15 %zu/%zu\n",
                pictureIndex + 1, static_cast<unsigned long long>(macroblocks),
                static_cast<unsigned long long>(samples), static_cast<unsigned long long>(differing), kTolerance,
                static_cast<unsigned long long>(beyondTolerance), worst,
                static_cast<unsigned long long>(idecMismatches), b14, std::size(ps2x::ipu::detail::kTableB14),
                b15, std::size(ps2x::ipu::detail::kTableB15));
    if (macroblocks == 0u)
        return fail("no macroblock was decoded");
    if (beyondTolerance != 0u)
        return fail("samples differ from the reference decoder by more than the tolerance");
    if (idecMismatches != 0u)
        return fail("IDEC output differs from BDEC + CSC");
    std::printf("PASS\n");
    return 0;
}

// The model declares this for the runtime; the offline test has no interrupt consumer.
std::vector<ps2x::ipu::Interrupt> ps2x::ipu::consumeInterrupts() { return {}; }
