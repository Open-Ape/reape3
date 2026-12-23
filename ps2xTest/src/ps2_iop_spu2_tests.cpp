#include "MiniTest.h"
#include "ps2_spu2_playback.h"
#include "../../ps2xIOP/src/emulator/devices/iop_spu2.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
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
        tc.Run("SPU2 playback sustains stereo pitch at half and quarter guest speed", [](TestCase &t)
        {
            ps2x::audio::Spu2PlaybackBuffer playback;
            // 500 Hz square wave with opposite polarity on the two channels.
            std::vector<int16_t> tone(4800 * 2);
            for (size_t i = 0; i < 4800; ++i)
            {
                tone[2 * i] = (i / 48) % 2 ? -10000 : 10000;
                tone[2 * i + 1] = -tone[2 * i];
            }
            playback.push(tone.data(), 4800);
            for (unsigned slowdown : {2u, 4u})
            {
                unsigned crossings = 0;
                bool continuous = true;
                int16_t previous = 0;
                for (unsigned callback = 0; callback < 200; ++callback)
                {
                    // Deliver 10 ms of guest audio in bursts against a steady device clock.
                    if (callback % slowdown == 0)
                        playback.push(tone.data(), 480);
                    int16_t out[480 * 2];
                    playback.pull(out, 480);
                    for (size_t i = 0; i < 480; ++i)
                    {
                        continuous &= out[2 * i] != 0 && out[2 * i] == -out[2 * i + 1];
                        crossings += previous < 0 && out[2 * i] > 0;
                        previous = out[2 * i];
                    }
                }
                t.IsTrue(continuous, "no silence or channel separation after initial buffering");
                t.IsTrue(crossings >= 995 && crossings <= 1005, "two seconds should contain 1000 periods");
            }
        });

        tc.Run("SPU2 stretch preserves continuous bass tones across ring wrap", [](TestCase &t)
        {
            for (double frequency : {80.0, 110.0, 500.0})
            {
                ps2x::audio::Spu2PlaybackBuffer sink;
                const double phase = 2.0 * 3.141592653589793 * frequency / 48000.0;
                size_t sample = 0;
                auto append = [&](size_t count) {
                    std::vector<int16_t> pcm(2 * count);
                    for (size_t i = 0; i < count; ++i, ++sample)
                    {
                        pcm[2 * i] = static_cast<int16_t>(std::lround(10000.0 * std::sin(phase * sample)));
                        pcm[2 * i + 1] = -pcm[2 * i];
                    }
                    sink.push(pcm.data(), count);
                };
                append(4800);
                double real = 0, imag = 0;
                size_t frames = 0;
                bool stereo = true;
                for (size_t block = 0; block < 600; ++block)
                {
                    if (block % 4 == 0)
                        append(480);
                    int16_t pcm[960];
                    sink.pull(pcm, 137);
                    sink.pull(pcm + 274, 343);
                    if (block < 200)
                        continue;
                    for (unsigned i = 0; i < 480; ++i, ++frames)
                    {
                        stereo &= pcm[2 * i] == -pcm[2 * i + 1];
                        real += pcm[2 * i] * std::cos(phase * frames);
                        imag += pcm[2 * i] * std::sin(phase * frames);
                    }
                }
                t.IsTrue(stereo && sink.stats().underruns == 0, "continuous stereo output");
                t.IsTrue(2.0 * std::hypot(real, imag) / frames > 7500.0, "lost energy at " + std::to_string(frequency));
            }
        });

        tc.Run("SPU2 playback keeps its delay with a sound device that runs fast or slow", [](TestCase &t)
        {
            // Five minutes each. The game delivers 800 frames for every field and sometimes two fields together, the device takes 10 or 30 ms at a
            // time.
            constexpr double kTone = 2.0 * 3.141592653589793 * 220.0 / 48000.0, kLoudness = 10000.0;
            for (const size_t piece : {size_t{480u}, size_t{1440u}})
            for (const double rate : {0.998, 0.9995, 1.0, 1.0005, 1.002})
            {
                ps2x::audio::Spu2PlaybackBuffer sink;
                uint64_t made = 0u, taken = 0u, field = 0u;
                const auto deliver = [&](size_t frames)
                {
                    std::vector<int16_t> pcm(2 * frames);
                    for (size_t i = 0; i < frames; ++i, ++made)
                        pcm[2 * i] = pcm[2 * i + 1] = static_cast<int16_t>(std::lround(kLoudness * std::sin(kTone * static_cast<double>(made))));
                    sink.push(pcm.data(), frames);
                };
                size_t lowest = SIZE_MAX, highest = 0u;
                double largestStep = 0.0;
                int previous = 0;
                bool playing = false, silence = false;
                uint64_t adjusted = 0u; // blocks played slower or faster after the first ten seconds
                std::vector<int16_t> out(2 * piece);
                for (uint64_t block = 0u; block < 300u * 48000u / piece; ++block)
                {
                    const double now = static_cast<double>(block * piece) / 48000.0 / rate;
                    while (static_cast<double>(field + 1u) / 60.0 <= now)
                    {
                        ++field;
                        if (field % 7u != 3u)
                            deliver(field % 7u == 4u ? 1600u : 800u);
                    }
                    if (now > 10.0)
                    {
                        lowest = std::min(lowest, sink.level());
                        highest = std::max(highest, sink.level());
                    }
                    else
                        adjusted = sink.stats().stretched + sink.stats().squeezed;
                    sink.pull(out.data(), piece);
                    playing |= sink.stats().blocks != 0u;
                    for (size_t i = 0; playing && i < piece; ++i, ++taken)
                    {
                        if (taken != 0u)
                            largestStep = std::max(largestStep, std::abs(static_cast<double>(out[2 * i] - previous)));
                        previous = out[2 * i];
                    }
                    silence |= playing && std::all_of(out.begin(), out.end(), [](int16_t x) { return x == 0; });
                }
                const auto stats = sink.stats();
                adjusted = stats.stretched + stats.squeezed - adjusted;
                const std::string name = "device at " + std::to_string(rate) + " of its speed, " + std::to_string(piece) + " frames at a time";
                t.IsTrue(stats.underruns == 0u && stats.dropped == 0u && !silence, name + ": no gap and nothing thrown away");
                t.IsTrue(lowest >= 1440u && highest <= 9600u, name + ": the delay stays between 30 and 200 ms, was " + std::to_string(lowest / 48u) + " to " +
                                                                  std::to_string(highest / 48u));
                // The steepest place of the tone itself, and a little more for the crossfades.
                t.IsTrue(largestStep <= 1.35 * kLoudness * kTone, name + ": no crackle, largest step " + std::to_string(largestStep));
                if (rate == 1.0)
                    t.IsTrue(adjusted < 20u, name + ": nearly every sample is played as it is, " + std::to_string(adjusted) + " blocks were not");
            }
        });

        tc.Run("SPU2 stretch discards the old crossfade after ring overflow", [](TestCase &t)
        {
            ps2x::audio::Spu2PlaybackBuffer sink;
            std::vector<int16_t> input(2 * 48000, 10000);
            int16_t out[960]{};
            sink.push(input.data(), 4799);
            sink.pull(out, 480);
            t.Equals(sink.stats().blocks, 0u, "must buffer until 4800");
            sink.push(input.data(), 1);
            sink.pull(out, 480);
            for (int i = 0; i < 4; ++i)
                sink.pull(out, 480);
            t.Equals(sink.stats().stretched, 1u, "3360 is still direct playback");
            std::fill(input.begin(), input.end(), -10000);
            sink.push(input.data(), 48000);
            sink.pull(out, 480);
            t.IsTrue(std::all_of(std::begin(out), std::end(out), [](int16_t x) { return x == -10000; }),
                     "pending tail leaked across dropped input");
        });

        tc.Run("SPU2 stretch boundaries and restart after an underrun", [](TestCase &t)
        {
            ps2x::audio::Spu2PlaybackBuffer sink;
            std::vector<int16_t> input(2 * 4800, 1234);
            int16_t out[960]{};
            for (unsigned queued : {959u, 960u, 3359u, 3360u})
            {
                sink.reset();
                sink.push(input.data(), 4800);
                // Four direct pulls, then 45 stretch steps leave 958 frames.
                for (int block = 0; block < 49; ++block)
                    sink.pull(out, 480);
                const auto before = sink.stats();
                sink.push(input.data(), queued - 958);
                sink.pull(out, 480);
                const bool stretch = queued >= 960 && queued < 3360;
                t.Equals(sink.stats().stretched, before.stretched + (stretch ? 1u : 0u), "stretch boundary");
                t.IsTrue(std::all_of(std::begin(out), std::end(out), [](int16_t x) { return x == 1234; }),
                         "missing samples at stretch boundary");
            }
            for (int block = 0; block < 100; ++block)
                sink.pull(out, 480);
            t.Equals(sink.stats().underruns, 1u, "one underrun during pause");
            std::fill(input.begin(), input.end(), 0);
            input.front() = 30000;
            sink.push(input.data(), 4799);
            sink.pull(out, 1);
            t.Equals(out[0], 0, "silence before restart");
            sink.push(input.data() + 2, 1);
            sink.pull(out, 480);
            t.Equals(out[0], 30000, "restart preserves leading transient");
            t.IsTrue(std::all_of(out + 1, std::end(out), [](int16_t x) { return x == 0; }), "stale audio after restart");
        });

        tc.Run("SPU2 playback covers a delayed guest field then drains on a real pause", [](TestCase &t)
        {
            ps2x::audio::Spu2PlaybackBuffer playback;
            std::vector<int16_t> input(4800 * 2, 1234);
            playback.push(input.data(), 4800);
            int16_t out[480 * 2];
            // 800 frames per field at 15 fields/sec, with one 150 ms gap between deliveries.
            for (unsigned tick = 0, next = 0; tick < 48000; tick += 480)
            {
                if (tick >= next)
                {
                    playback.push(input.data(), 800);
                    next += next == 19200 ? 7200 : 3200;
                }
                playback.pull(out, 480);
                t.IsTrue(std::all_of(std::begin(out), std::end(out), [](int16_t x) { return x == 1234; }),
                         "a late field should not mute the stream");
            }
            for (unsigned i = 0; i < 100; ++i)
                playback.pull(out, 480);
            t.IsTrue(std::all_of(std::begin(out), std::end(out), [](int16_t x) { return x == 0; }),
                     "a stopped guest should not loop stale audio");
            t.Equals(playback.stats().underruns, 1u, "only the sustained pause should empty the ring");
        });

        tc.Run("SPU2 playback bridges repeated gaps between paired fields", [](TestCase &t)
        {
            ps2x::audio::Spu2PlaybackBuffer playback;
            const std::vector<int16_t> input(4800 * 2, 1234);
            playback.push(input.data(), 4800);
            // Two fields can arrive together in six mixer pushes, then leave 24 device blocks to cover.
            int16_t out[480 * 2];
            bool continuous = true;
            for (unsigned burst = 0; burst < 10; ++burst)
            {
                for (unsigned push = 0; push < 6; ++push)
                    playback.push(input.data(), 256);
                for (unsigned block = 0; block < 24; ++block)
                {
                    playback.pull(out, 480);
                    continuous &= std::all_of(std::begin(out), std::end(out), [](int16_t x) { return x == 1234; });
                }
            }
            t.IsTrue(continuous, "paired fields should play without gaps after startup");
            t.Equals(playback.stats().underruns, 0u, "bursty delivery should not restart buffering");
        });

        tc.Run("SPU2 playback is sample exact at full speed across ring and callback boundaries", [](TestCase &t)
        {
            ps2x::audio::Spu2PlaybackBuffer playback;
            std::vector<int16_t> source(2 * (4800 + 512 * 128));
            for (size_t i = 0; i < source.size(); ++i)
                source[i] = static_cast<int16_t>(i * 7919u);

            playback.push(source.data(), 4800);
            bool exact = true;
            for (size_t offset = 0; offset < 512 * 128; offset += 512)
            {
                int16_t out[512 * 2];
                playback.pull(out, 512);
                exact &= std::equal(std::begin(out), std::end(out), source.data() + 2 * offset);
                const auto *next = source.data() + 2 * (4800 + offset);
                playback.push(next, 256);
                playback.push(next + 512, 256);
            }
            t.IsTrue(exact, "full-speed playback should preserve every sample in order");
        });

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
