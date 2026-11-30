#include "MiniTest.h"
#include "../../ps2xIOP/src/emulator/devices/iop_spu2.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"

#include <cstdint>
#include <string>
#include <vector>

using ps2x::iop::detail::IopMemory;
using ps2x::iop::detail::IopSpu2;

namespace
{
    // Core 0 register addresses (KSEG1 form, as IOP code uses them).
    constexpr uint32_t kCore0 = 0xBF900000u;
    constexpr uint32_t voicePitch(uint32_t voice) { return kCore0 + voice * 0x10u + 0x4u; }
    constexpr uint32_t voiceAddr(uint32_t voice, uint32_t field) { return kCore0 + 0x1C0u + voice * 0xCu + field; }
    constexpr uint32_t kKeyOn = kCore0 + 0x1A0u;
    constexpr uint32_t kTsaHi = kCore0 + 0x1A8u;
    constexpr uint32_t kTsaLo = kCore0 + 0x1AAu;
    constexpr uint32_t kData = kCore0 + 0x1ACu;
    constexpr uint32_t kEndx = kCore0 + 0x340u;
    constexpr uint32_t kStatus = kCore0 + 0x344u;
    constexpr uint64_t kBlockCycles = 28u * 768u; // one ADPCM block at pitch 0x1000 (48 kHz)

    uint32_t phys(uint32_t address) { return address & 0x1FFFFFFFu; }

    void setAddress(IopSpu2 &spu, uint32_t hiRegister, uint32_t address)
    {
        spu.write16(phys(hiRegister), static_cast<uint16_t>(address >> 16u));
        spu.write16(phys(hiRegister + 2u), static_cast<uint16_t>(address & 0xFFFFu));
    }

    uint32_t readAddress(IopSpu2 &spu, uint32_t hiRegister)
    {
        return (static_cast<uint32_t>(spu.read16(phys(hiRegister))) << 16u) | spu.read16(phys(hiRegister + 2u));
    }

    // Write one 16-byte ADPCM block (flags in byte 1) through the manual transfer port.
    void writeBlock(IopSpu2 &spu, uint32_t address, uint8_t flags)
    {
        setAddress(spu, kTsaHi, address);
        spu.write16(phys(kData), static_cast<uint16_t>(flags) << 8u);
        for (int i = 1; i < 8; ++i)
            spu.write16(phys(kData), 0u);
    }

    // Routing used by the audio tests: voice 0 of core 0 to both dry outputs, core 0 into core 1, all masters open.
    constexpr uint32_t kCore1 = 0xBF900400u;
    void openMix(IopSpu2 &spu, uint16_t voiceLeft, uint16_t voiceRight)
    {
        spu.write16(phys(kCore0 + 0x000u), voiceLeft);   // VOLL voice 0
        spu.write16(phys(kCore0 + 0x002u), voiceRight);  // VOLR voice 0
        spu.write16(phys(kCore0 + 0x006u), 0x00FFu);     // ADSR1: fastest linear attack, slowest decay, sustain level 15
        spu.write16(phys(kCore0 + 0x008u), 0x1FC0u);     // ADSR2: sustain rate 0x7F (holds), release shift 0 linear
        spu.write16(phys(kCore0 + 0x188u), 0x0001u);     // VMIXL
        spu.write16(phys(kCore0 + 0x190u), 0x0001u);     // VMIXR
        spu.write16(phys(kCore0 + 0x198u), 0x0C00u);     // MMIX core 0: voices dry L+R
        spu.write16(phys(kCore1 + 0x198u), 0x000Cu);     // MMIX core 1: external (core 0) dry L+R
        spu.write16(phys(kCore0 + 0x760u), 0x3FFFu);     // MVOLL core 0
        spu.write16(phys(kCore0 + 0x762u), 0x3FFFu);     // MVOLR core 0
        spu.write16(phys(kCore0 + 0x788u), 0x3FFFu);     // MVOLL core 1
        spu.write16(phys(kCore0 + 0x78Au), 0x3FFFu);     // MVOLR core 1
        spu.write16(phys(kCore0 + 0x790u), 0x7FFEu);     // AVOLL core 1
        spu.write16(phys(kCore0 + 0x792u), 0x7FFEu);     // AVOLR core 1
    }

    // One self-looping 16-byte block: header byte, flags 7 (loop start + end + repeat), then seven data halfwords.
    void writeLoopBlock(IopSpu2 &spu, uint32_t address, uint8_t header, uint16_t firstData, uint16_t otherData)
    {
        setAddress(spu, kTsaHi, address);
        spu.write16(phys(kData), static_cast<uint16_t>(header | (0x07u << 8u)));
        spu.write16(phys(kData), firstData);
        for (int i = 2; i < 8; ++i)
            spu.write16(phys(kData), otherData);
    }
}

void register_ps2_iop_spu2_tests()
{
    MiniTest::Case("IOPSpu2", [](TestCase &tc)
    {
        tc.Run("SPU2 voice NAX advances one ADPCM block per 28 samples at pitch 0x1000", [](TestCase &t)
        {
            uint64_t clock = 1000u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            setAddress(spu, voiceAddr(0, 0), 0x2000u);   // SSA
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2000u, "key-on loads NAX from SSA");
            clock += kBlockCycles - 1u;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2000u, "NAX stays inside the first block until 28 samples played");
            clock += 1u;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2008u, "after 28 samples NAX moves to the next 16-byte block (8 halfwords)");
            clock += 3u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2020u, "three more blocks");
        });

        tc.Run("SPU2 pitch scales playback speed", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            setAddress(spu, voiceAddr(3, 0), 0x4000u);
            spu.write16(phys(voicePitch(3)), 0x2000u); // 96 kHz: twice as fast
            spu.write16(phys(kKeyOn), 1u << 3u);
            clock += 2u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(3, 8)), 0x4020u, "double pitch plays four blocks in two blocks' time");
        });

        tc.Run("SPU2 loop end with repeat jumps to the loop start and sets ENDX", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeBlock(spu, 0x3000u, 0x04u); // loop start
            writeBlock(spu, 0x3008u, 0x00u);
            writeBlock(spu, 0x3010u, 0x03u); // loop end + repeat
            setAddress(spu, voiceAddr(1, 0), 0x3000u);
            spu.write16(phys(voicePitch(1)), 0x1000u);
            spu.write16(phys(kKeyOn), 1u << 1u);
            t.Equals(readAddress(spu, voiceAddr(1, 4)), 0x3000u, "loop-start flag on the first block sets LSAX");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kEndx))), 0u, "ENDX clear after key-on");
            clock += 3u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(1, 8)), 0x3000u, "after the loop-end block NAX returns to the loop start");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kEndx))), 1u << 1u, "ENDX bit set for the voice");
            clock += kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(1, 8)), 0x3008u, "playback keeps looping");
        });

        tc.Run("SPU2 loop end without repeat stops the voice", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeBlock(spu, 0x5000u, 0x05u); // loop start + loop end, no repeat (one-shot)
            setAddress(spu, voiceAddr(0, 0), 0x5000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 1u);
            clock += 10u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x5000u, "one-shot voice parks at its loop address");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kEndx))), 1u, "ENDX set");
        });

        tc.Run("SPU2 registers are routed through IOP memory as 16-bit accesses", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            IopMemory memory;
            memory.attachSpu2(&spu);
            memory.write16(voiceAddr(2, 0), 0x0001u);    // SSA hi
            memory.write16(voiceAddr(2, 2), 0x2340u);    // SSA lo -> 0x12340
            memory.write16(voicePitch(2), 0x1000u);
            memory.write16(kKeyOn, 1u << 2u);            // one KON write, not two byte writes
            clock += kBlockCycles;
            const uint32_t nax = (static_cast<uint32_t>(memory.read16(voiceAddr(2, 8))) << 16u) | memory.read16(voiceAddr(2, 0xA));
            t.Equals(nax, 0x12348u, "NAX read through IOP memory reflects playback");
            const uint32_t viaWord = memory.read32(voiceAddr(2, 8));
            t.Equals(viaWord, (0x2348u << 16u) | 0x0001u, "a 32-bit read returns hi in the low half, lo in the high half");
        });

        tc.Run("IOP SPU DMA copies RAM into SPU2 sound RAM at the transfer address", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            IopMemory memory;
            memory.attachSpu2(&spu);
            std::vector<uint8_t> pattern(0x100u);
            for (size_t i = 0; i < pattern.size(); ++i)
                pattern[i] = static_cast<uint8_t>(i * 7u + 3u);
            t.IsTrue(memory.writeRam(0x10000u, pattern.data(), pattern.size()), "stage pattern in IOP RAM");
            memory.write16(kTsaHi, 0x0000u);
            memory.write16(kTsaLo, 0x4000u);
            memory.write32(0x1F8010C0u, 0x00010000u);            // MADR
            memory.write32(0x1F8010C4u, (1u << 16u) | 0x40u);    // 1 block of 0x40 words = 0x100 bytes
            memory.write32(0x1F8010C8u, 0x01000201u);            // start, from RAM to device
            bool same = true;
            for (uint32_t i = 0; i < 0x80u; ++i)
            {
                const uint16_t expected = static_cast<uint16_t>(pattern[2u * i] | (pattern[2u * i + 1u] << 8u));
                if (spu.ramHalfword(0x4000u + i) != expected) { same = false; break; }
            }
            t.IsTrue(same, "sound RAM holds the transferred bytes");
            t.Equals(static_cast<uint32_t>(memory.read16(kTsaLo)), 0x4080u, "TSA advanced past the transfer");
            t.IsTrue((memory.read16(kStatus) & 0x80u) != 0u, "core status keeps the existing DMA bit");
            t.IsTrue(memory.takeDmaStart().has_value(), "the completion interrupt is still scheduled");
        });

        // Expected frames below come from a separate small model of the documented SPU formulas
        // (ADPCM decode, Gaussian interpolation, envelope, volumes), not from this implementation.
        tc.Run("SPU2 voice output: decode, interpolation, envelope and the core 0 -> core 1 mix", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeLoopBlock(spu, 0x2000u, 0x00u, 0x7777u, 0x7777u); // filter 0, shift 0: every sample 0x7000
            openMix(spu, 0x3FFFu, 0x2000u);
            setAddress(spu, voiceAddr(0, 0), 0x2000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            clock += 8u * 768u;
            spu.flush();
            const std::vector<int16_t> &out = spu.pendingOutput();
            t.Equals(static_cast<uint32_t>(out.size()), 16u, "eight stereo frames for eight sample periods");
            const int expected[8][2] = {{0, 0}, {1860, 929}, {21300, 10651}, {28550, 14276},
                                        {28550, 14276}, {28550, 14276}, {28550, 14276}, {28550, 14276}};
            bool same = out.size() == 16u;
            for (size_t i = 0; same && i < 8u; ++i)
                same = out[2u * i] == expected[i][0] && out[2u * i + 1u] == expected[i][1];
            t.IsTrue(same, "frames match the reference values (attack ramp, then steady level; right at half volume)");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kCore0 + 0x00Au))), 0x7FFFu, "ENVX reads the envelope level");
        });

        tc.Run("SPU2 ADPCM prediction filter is applied", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeLoopBlock(spu, 0x2000u, 0x10u, 0x0001u, 0x0000u); // filter 1: one impulse, then the predictor decays it
            openMix(spu, 0x3FFFu, 0x3FFFu);
            setAddress(spu, voiceAddr(0, 0), 0x2000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            clock += 12u * 768u;
            spu.flush();
            const std::vector<int16_t> &out = spu.pendingOutput();
            const int expected[12] = {0, 261, 3005, 3819, 3580, 3357, 3146, 2949, 2764, 2590, 2428, 2276};
            bool same = out.size() == 24u;
            for (size_t i = 0; same && i < 12u; ++i)
                same = out[2u * i] == expected[i] && out[2u * i + 1u] == expected[i];
            t.IsTrue(same, "left and right frames match the reference values");
        });

        tc.Run("SPU2 key off releases the voice; it stops when the envelope reaches zero", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeLoopBlock(spu, 0x2000u, 0x00u, 0x7777u, 0x7777u);
            openMix(spu, 0x3FFFu, 0x3FFFu);
            setAddress(spu, voiceAddr(0, 0), 0x2000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            clock += 8u * 768u;
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kCore0 + 0x00Au))), 0x7FFFu, "sustaining at full level");
            spu.write16(phys(kCore0 + 0x1A4u), 0x0001u); // KOFF
            clock += 768u;
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kCore0 + 0x00Au))), 0x3FFFu, "linear release: one step of 0x4000");
            clock += 768u;
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kCore0 + 0x00Au))), 0u, "envelope reached zero");
            spu.flush();
            spu.clearPendingOutput();
            const uint32_t parked = readAddress(spu, voiceAddr(0, 8));
            clock += 100u * kBlockCycles;
            spu.flush();
            bool silent = true;
            for (int16_t value : spu.pendingOutput())
                silent = silent && value == 0;
            t.IsTrue(silent, "no output after the release");
            t.Equals(readAddress(spu, voiceAddr(0, 8)), parked, "the stopped voice no longer advances");
        });

        tc.Run("SPU2 voice that is not routed to the dry mix is silent", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeLoopBlock(spu, 0x2000u, 0x00u, 0x7777u, 0x7777u);
            openMix(spu, 0x3FFFu, 0x3FFFu);
            spu.write16(phys(kCore0 + 0x188u), 0x0000u); // VMIXL off
            spu.write16(phys(kCore0 + 0x190u), 0x0000u); // VMIXR off
            setAddress(spu, voiceAddr(0, 0), 0x2000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            clock += 64u * 768u;
            spu.flush();
            bool silent = spu.pendingOutput().size() == 128u;
            for (int16_t value : spu.pendingOutput())
                silent = silent && value == 0;
            t.IsTrue(silent, "64 silent frames");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kEndx))), 1u, "the voice still plays and reports its loop end");
        });

        tc.Run("SPU2 reverb: wet voice through the reverb unit, resampling filter and EVOL", [](TestCase &t)
        {
            // Expected values: ps2xTest/reference/spu2_reverb_reference.py, a model of the documented reverb formula (psx-spx) written
            // separately from this implementation. The voice goes only to the effect mix, so every output
            // frame comes from the reverb unit.
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeLoopBlock(spu, 0x2000u, 0x00u, 0x7777u, 0x7777u);
            openMix(spu, 0x3FFFu, 0x2000u);
            spu.write16(phys(kCore0 + 0x188u), 0x0000u); // VMIXL off: no dry path
            spu.write16(phys(kCore0 + 0x190u), 0x0000u); // VMIXR off
            spu.write16(phys(kCore0 + 0x18Cu), 0x0001u); // VMIXEL: voice 0 to the effect mix
            spu.write16(phys(kCore0 + 0x194u), 0x0001u); // VMIXER
            spu.write16(phys(kCore0 + 0x198u), 0x0300u); // MMIX core 0: voices wet L+R
            spu.write16(phys(kCore0 + 0x19Au), 0x0080u); // ATTR: reverb writes enabled
            setAddress(spu, kCore0 + 0x2E0u, 0x80000u);   // ESA
            spu.write16(phys(kCore0 + 0x33Cu), 0x0008u); // EEA -> 0x8FFFF
            const uint16_t addresses[22] = {3, 2, 20, 24, 18, 22, 15, 19, 17, 21, 40, 44, 37, 41, 35, 39, 38, 42, 60, 64, 70, 74};
            for (uint32_t i = 0; i < 22u; ++i)
                setAddress(spu, kCore0 + 0x2E4u + i * 4u, addresses[i]);
            const uint16_t volumes[10] = {0x6F60u, 0x4FA8u, 0xBCE0u, 0x4510u, 0xBEF0u, 0xA680u, 0x5680u, 0x52C0u, 0x8000u, 0x8000u};
            for (uint32_t i = 0; i < 10u; ++i)
                spu.write16(phys(kCore0 + 0x774u + i * 2u), volumes[i]);
            spu.write16(phys(kCore0 + 0x764u), 0x7FFFu); // EVOLL
            spu.write16(phys(kCore0 + 0x766u), 0x7FFFu); // EVOLR
            setAddress(spu, voiceAddr(0, 0), 0x2000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            clock += 400u * 768u;
            spu.flush();
            const std::vector<int16_t> &out = spu.pendingOutput();
            t.Equals(static_cast<uint32_t>(out.size()), 800u, "400 stereo frames");
            uint32_t checksum = 0u;
            for (size_t i = 0; i + 1u < out.size(); i += 2u)
                checksum = checksum * 31u + static_cast<uint32_t>(static_cast<uint16_t>(out[i])) * 65536u +
                           static_cast<uint16_t>(out[i + 1u]);
            const auto frame = [&](size_t index, int left, int right)
            {
                return out.size() == 800u && out[2u * index] == left && out[2u * index + 1u] == right;
            };
            t.IsTrue(frame(40, 15, -509) && frame(41, 228, -225), "first reflections match the reference");
            t.IsTrue(frame(100, -2903, 25372) && frame(101, -4351, 25410), "frames 100 and 101 match the reference");
            t.IsTrue(frame(250, -2670, 24888) && frame(399, -2670, 24884), "frames 250 and 399 match the reference");
            t.Equals(checksum, 0x857AD5F3u, "all 400 frames match the reference (checksum)");
        });

        tc.Run("SPU2 reverb unit keeps reading but does not write while ATTR bit 7 is clear", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeLoopBlock(spu, 0x2000u, 0x00u, 0x7777u, 0x7777u);
            openMix(spu, 0x3FFFu, 0x3FFFu);
            spu.write16(phys(kCore0 + 0x18Cu), 0x0001u);
            spu.write16(phys(kCore0 + 0x194u), 0x0001u);
            spu.write16(phys(kCore0 + 0x198u), 0x0F00u); // voices dry and wet
            setAddress(spu, kCore0 + 0x2E0u, 0x80000u);
            spu.write16(phys(kCore0 + 0x33Cu), 0x0008u);
            for (uint32_t i = 0; i < 10u; ++i)
                spu.write16(phys(kCore0 + 0x774u + i * 2u), 0x4000u);
            setAddress(spu, voiceAddr(0, 0), 0x2000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            clock += 200u * 768u;
            spu.flush();
            bool untouched = true;
            for (uint32_t i = 0; i < 0x400u; ++i)
                untouched = untouched && spu.ramHalfword(0x80000u + i) == 0u;
            t.IsTrue(untouched, "the effect area stays as it was");
        });
    });
}
