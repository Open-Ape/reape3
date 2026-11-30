#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace ps2x::iop::detail
{
    // SPU2 model: the register window of both cores, 2 MiB of sound RAM and 24 voices per core.
    //
    // Time comes from the IOP cycle counter: one output sample per 768 IOP cycles (48 kHz). Each sample,
    // every keyed voice decodes its SPU-ADPCM stream, is resampled by its pitch counter through the
    // 4-point Gaussian filter, shaped by its ADSR envelope and its left/right volume, and summed into its
    // core's dry mix. Core 0's output enters core 1 as the external input; core 1's output is the result.
    // Voices advance lazily: register reads that depend on playback (NAX, LSAX, ENDX, ENVX) and flush()
    // first run the samples that are due.
    //
    // Sample decoding, the Gaussian table, the pitch counter, the envelope generator and the noise
    // generator follow the published hardware behaviour of the PlayStation SPU (psx-spx documentation),
    // which the SPU2's voices share.
    //
    // Reverb: voices routed to the effect ("wet") mix, and on core 1 the external input, feed each core's
    // reverb unit, which works in the core's effect area of sound RAM (ESA..EEA) at half the sample rate,
    // left and right on alternating samples, with the 39-tap resampling filter on its input and output.
    // The formula and the filter are the documented ones (psx-spx, "SPU Reverb Formula"); the SPU2 uses the
    // same unit with 20-bit sample addresses.
    //
    // Not modelled (each is reported once on stderr the first time the guest asks for it):
    // core sound-data input (AutoDMA) and its BVOL mix, the SPU2 interrupt (IRQA), the key-on start
    // delay, the capture buffers and S/PDIF. ATTR bit 14 (mute) is not applied.
    //
    // Addresses are in 16-bit units, as on the SPU2: SSA/LSAX/NAX/TSA are 20-bit halfword addresses
    // (high register = bits 16..19, low register = bits 0..15). An ADPCM block is 16 bytes = 8 units and
    // holds 28 samples; byte 1 of a block carries the flags (bit 0 loop end, bit 1 repeat, bit 2 loop start).
    class IopSpu2
    {
    public:
        static constexpr uint32_t kBase = 0x1F900000u;
        static constexpr uint32_t kRegisterBytes = 0x800u;
        static constexpr uint32_t kCoreStride = 0x400u;
        static constexpr uint32_t kRamHalfwords = 0x100000u; // 2 MiB
        static constexpr uint32_t kAddressMask = kRamHalfwords - 1u;
        static constexpr uint32_t kVoices = 24u;
        static constexpr uint64_t kCyclesPerSample = 768u; // 36.864 MHz IOP clock / 48 kHz
        static constexpr uint32_t kSampleRate = 48000u;
        static constexpr uint32_t kSamplesPerBlock = 28u;
        static constexpr uint32_t kHalfwordsPerBlock = 8u;

        // Register offsets inside one core's 0x400-byte window.
        static constexpr uint32_t kRegVoiceVolL = 0x000u;   // + voice * 0x10
        static constexpr uint32_t kRegVoiceVolR = 0x002u;
        static constexpr uint32_t kRegVoicePitch = 0x004u;
        static constexpr uint32_t kRegVoiceAdsr1 = 0x006u;
        static constexpr uint32_t kRegVoiceAdsr2 = 0x008u;
        static constexpr uint32_t kRegVoiceEnvx = 0x00Au;
        static constexpr uint32_t kRegVoiceVolxL = 0x00Cu;
        static constexpr uint32_t kRegVoiceVolxR = 0x00Eu;
        static constexpr uint32_t kRegPmon = 0x180u;        // voices 0..15, +2 voices 16..23 (also the next four)
        static constexpr uint32_t kRegNon = 0x184u;
        static constexpr uint32_t kRegVmixL = 0x188u;
        static constexpr uint32_t kRegVmixEL = 0x18Cu;
        static constexpr uint32_t kRegVmixR = 0x190u;
        static constexpr uint32_t kRegVmixER = 0x194u;
        static constexpr uint32_t kRegMmix = 0x198u;
        static constexpr uint32_t kRegAttr = 0x19Au;
        static constexpr uint32_t kRegKeyOn = 0x1A0u;       // voices 0..15, +2 voices 16..23
        static constexpr uint32_t kRegKeyOff = 0x1A4u;      // voices 0..15, +2 voices 16..23
        static constexpr uint32_t kRegTransferAddrHi = 0x1A8u;
        static constexpr uint32_t kRegTransferAddrLo = 0x1AAu;
        static constexpr uint32_t kRegTransferData = 0x1ACu;
        static constexpr uint32_t kRegAdmas = 0x1B0u;
        static constexpr uint32_t kRegVoiceAddr = 0x1C0u;   // + voice * 0xC: SSA hi/lo, LSAX hi/lo, NAX hi/lo
        static constexpr uint32_t kRegEffectStart = 0x2E0u; // ESA hi/lo
        static constexpr uint32_t kRegReverbAddr = 0x2E4u;  // 22 hi/lo address pairs, see ReverbAddress
        static constexpr uint32_t kRegEffectEnd = 0x33Cu;   // EEA, high part only (low part reads as 0xFFFF)
        static constexpr uint32_t kRegEndx = 0x340u;        // voices 0..15, +2 voices 16..23
        static constexpr uint32_t kRegStatus = 0x344u;
        // Per-core volume block in the shared area: core 0 at 0x760, core 1 at 0x788 (absolute offsets).
        static constexpr uint32_t kRegMasterBase = 0x760u;
        static constexpr uint32_t kRegMasterStride = 0x28u;
        static constexpr uint32_t kMasterVolL = 0x0u;
        static constexpr uint32_t kMasterVolR = 0x2u;
        static constexpr uint32_t kMasterEffectVolL = 0x4u; // EVOLL: reverb output volume (plain signed 16-bit)
        static constexpr uint32_t kMasterEffectVolR = 0x6u;
        static constexpr uint32_t kMasterReverbVol = 0x14u; // vIIR, vCOMB1..4, vWALL, vAPF1, vAPF2, vLIN, vRIN
        static constexpr uint32_t kMasterExtVolL = 0x8u;    // AVOLL: external (core 0 -> core 1) input volume
        static constexpr uint32_t kMasterExtVolR = 0xAu;
        static constexpr uint32_t kMasterVolxL = 0x10u;
        static constexpr uint32_t kMasterVolxR = 0x12u;

        // MMIX bits used here.
        static constexpr uint16_t kMmixVoiceDryL = 0x800u;
        static constexpr uint16_t kMmixVoiceDryR = 0x400u;
        static constexpr uint16_t kMmixVoiceWetL = 0x200u;
        static constexpr uint16_t kMmixVoiceWetR = 0x100u;
        static constexpr uint16_t kMmixExtDryL = 0x008u;
        static constexpr uint16_t kMmixExtDryR = 0x004u;
        static constexpr uint16_t kMmixExtWetL = 0x002u;
        static constexpr uint16_t kMmixExtWetR = 0x001u;

        // Receives interleaved stereo frames (left, right) at kSampleRate.
        using AudioSink = void (*)(void *user, const int16_t *frames, size_t frameCount);

        IopSpu2();
        ~IopSpu2();

        void reset();
        void attachClock(const uint64_t *cycles) noexcept;

        [[nodiscard]] static bool owns(uint32_t physicalAddress) noexcept
        {
            return physicalAddress >= kBase && physicalAddress < kBase + kRegisterBytes;
        }

        // Halfword register access. Reads are not const: playback-dependent registers first run the due samples.
        [[nodiscard]] uint16_t read16(uint32_t physicalAddress);
        void write16(uint32_t physicalAddress, uint16_t value);

        // IOP DMA into sound RAM at the core's transfer address (channel 4 = core 0, channel 7 = core 1).
        void dmaWrite(uint32_t core, const uint8_t *data, uint32_t bytes, uint32_t sourceAddress = 0xFFFFFFFFu);
        void setStatusBits(uint32_t core, uint16_t bits);

        [[nodiscard]] uint16_t ramHalfword(uint32_t halfwordAddress) const noexcept
        {
            return m_ram[halfwordAddress & kAddressMask];
        }

        // Runs the samples that are due and hands the produced frames to the sink (this instance's, else the
        // process-wide one from ps2x/iop/iop_audio.h) and to the WAV dump (PS2X_AUDIO_WAV=<file>).
        // With neither, the frames stay in pendingOutput() (bounded) for tests.
        void flush();
        void setAudioSink(AudioSink sink, void *user) noexcept;
        // Diagnostics (PS2X_SPU2_TRACE): returns (IOP thread id << 32) | pc of the code touching a register.
        using TraceContext = uint64_t (*)(void *user);
        void setTraceContext(TraceContext context, void *user) noexcept
        {
            m_traceContext = context;
            m_traceContextUser = user;
        }
        [[nodiscard]] const std::vector<int16_t> &pendingOutput() const noexcept { return m_pending; }
        void clearPendingOutput() noexcept { m_pending.clear(); }

    private:
        enum class EnvelopePhase : uint8_t
        {
            Off,
            Attack,
            Decay,
            Sustain,
            Release,
        };

        // A direct or sweeping volume (voice VOLL/VOLR, core MVOLL/MVOLR).
        struct Volume
        {
            uint16_t reg = 0u;
            int32_t level = 0;
            uint32_t counter = 0u;
        };

        struct Voice
        {
            uint32_t startAddress = 0u;
            uint32_t loopAddress = 0u;
            uint32_t nextAddress = 0u;
            uint16_t pitch = 0u;
            bool active = false;
            bool needDecode = false;
            uint32_t counter = 0u; // pitch counter: bits 12.. = sample inside the block, bits 4..11 = interpolation index
            std::array<int16_t, 3u + kSamplesPerBlock> samples{}; // [0..2] last three of the previous block
            int32_t history1 = 0;
            int32_t history2 = 0;
            EnvelopePhase phase = EnvelopePhase::Off;
            int32_t envelope = 0;
            uint32_t envelopeCounter = 0u;
            uint16_t adsr1 = 0u;
            uint16_t adsr2 = 0u;
            Volume volumeLeft;
            Volume volumeRight;
            int32_t lastOutput = 0; // envelope-scaled output of the previous sample (pitch modulation source)
        };

        struct Core
        {
            std::array<Voice, kVoices> voices{};
            uint32_t endx = 0u;
            Volume masterLeft;
            Volume masterRight;
            int32_t noiseTimer = 0;
            uint16_t noiseLevel = 0u;
            // Reverb unit: position in the effect area (advances every second sample), which side this
            // sample computes, and the input / output histories for the resampling filter.
            uint32_t reverbPosition = 0u;
            bool reverbRight = false;
            uint32_t reverbHistoryIndex = 0u;
            std::array<std::array<int16_t, 64>, 2> reverbInput{};
            std::array<std::array<int16_t, 64>, 2> reverbOutput{};
        };

        [[nodiscard]] uint64_t now() const noexcept { return m_clock ? *m_clock : 0u; }
        [[nodiscard]] uint16_t &reg(uint32_t core, uint32_t offset) noexcept;
        [[nodiscard]] uint32_t reg32(uint32_t core, uint32_t offset) noexcept;
        [[nodiscard]] uint32_t composedAddress(uint32_t core, uint32_t hiOffset) noexcept;
        void storeAddress(uint32_t core, uint32_t hiOffset, uint32_t address) noexcept;
        [[nodiscard]] uint8_t blockFlags(uint32_t halfwordAddress) const noexcept;

        void advance();
        void runSample();
        void mixCore(uint32_t coreIndex, int32_t externalLeft, int32_t externalRight, int32_t &outLeft, int32_t &outRight);
        [[nodiscard]] int32_t stepVoice(uint32_t coreIndex, uint32_t voiceIndex, int32_t previousVoiceOutput, bool noise);
        void decodeBlock(Voice &voice);
        void finishBlock(Core &state, uint32_t voiceIndex);
        void tickAdsr(Voice &voice);
        void stepNoise(uint32_t coreIndex);
        void stepReverb(uint32_t coreIndex, int32_t inputLeft, int32_t inputRight, int32_t &outLeft, int32_t &outRight);
        static void tickVolume(Volume &volume);
        static void writeVolume(Volume &volume, uint16_t value);
        static bool tickEnvelope(int32_t &level, uint32_t &counter, uint32_t rate, bool exponential, bool decreasing,
                                 bool phaseNegative, bool neverSteps);
        void keyOn(uint32_t core, uint32_t mask);
        void keyOff(uint32_t core, uint32_t mask);
        void noteUnmodelled(uint32_t feature, const char *text);
        bool writeWav(const int16_t *frames, size_t frameCount);

        std::vector<uint16_t> m_regs;
        std::vector<uint16_t> m_ram;
        std::array<Core, 2> m_cores{};
        const uint64_t *m_clock = nullptr;
        uint64_t m_lastCycle = 0u; // cycle of the last sample boundary that was run
        std::vector<int16_t> m_pending;
        AudioSink m_sink = nullptr;
        void *m_sinkUser = nullptr;
        uint32_t m_notedFeatures = 0u;
        TraceContext m_traceContext = nullptr;
        void *m_traceContextUser = nullptr;
        [[nodiscard]] uint64_t traceContext() const { return m_traceContext ? m_traceContext(m_traceContextUser) : 0u; }
        std::FILE *m_wav = nullptr;
        uint64_t m_wavFrames = 0u;
        bool m_wavChecked = false;
    };
}
