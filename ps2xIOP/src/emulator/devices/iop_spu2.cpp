#include "iop_spu2.h"
#include "ps2x/iop/iop_audio.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2x::iop
{
    namespace
    {
        // Host sink used by every SPU2 instance that has no sink of its own.
        std::atomic<AudioSink> g_audioSink{nullptr};
        std::atomic<void *> g_audioSinkUser{nullptr};
    }

    void setAudioSink(AudioSink sink, void *user) noexcept
    {
        g_audioSink.store(nullptr);
        g_audioSinkUser.store(user);
        g_audioSink.store(sink);
    }
}

namespace ps2x::iop::detail
{
    namespace
    {
#include "iop_spu2_gauss.inc"

        constexpr uint32_t kVoiceAddrStride = 0xCu;
        constexpr uint32_t kVoiceAddrEnd = IopSpu2::kRegVoiceAddr + IopSpu2::kVoices * kVoiceAddrStride;
        constexpr uint32_t kVoiceParamEnd = IopSpu2::kVoices * 0x10u;
        constexpr uint32_t kMasterEnd = IopSpu2::kRegMasterBase + 2u * IopSpu2::kRegMasterStride;
        constexpr uint8_t kFlagLoopEnd = 0x01u;
        constexpr uint8_t kFlagRepeat = 0x02u;
        constexpr uint8_t kFlagLoopStart = 0x04u;
        constexpr uint32_t kBlockCounter = IopSpu2::kSamplesPerBlock << 12u;
        // Upper bound on samples run by one advance (ten minutes); only guards against a runaway clock.
        constexpr uint64_t kMaxSamplesPerAdvance = 48000ull * 600ull;
        // Frames kept when nobody collects the output.
        constexpr size_t kMaxPendingValues = 2u * 48000u * 8u;

        constexpr uint32_t kNoteIrq = 1u << 1u;
        constexpr uint32_t kNoteAutoDma = 1u << 2u;

        // Reverb address registers, in register order (each a 20-bit sample offset; psx-spx names).
        enum ReverbAddress : uint32_t
        {
            dAPF1, dAPF2, mLSAME, mRSAME, mLCOMB1, mRCOMB1, mLCOMB2, mRCOMB2, dLSAME, dRSAME, mLDIFF, mRDIFF,
            mLCOMB3, mRCOMB3, mLCOMB4, mRCOMB4, dLDIFF, dRDIFF, mLAPF1, mRAPF1, mLAPF2, mRAPF2,
        };
        // Reverb volume registers, in register order from kMasterReverbVol.
        enum ReverbVolume : uint32_t
        {
            vIIR, vCOMB1, vCOMB2, vCOMB3, vCOMB4, vWALL, vAPF1, vAPF2, vLIN, vRIN,
        };
        // 39-tap FIR used to resample the reverb unit's input and output (psx-spx, "Reverb Buffer Resampling").
        constexpr int32_t kReverbFir[39] = {
            -0x0001, 0x0000, 0x0002, 0x0000, -0x000A, 0x0000, 0x0023, 0x0000,
            -0x0067, 0x0000, 0x010A, 0x0000, -0x0268, 0x0000, 0x0534, 0x0000,
            -0x0B90, 0x0000, 0x2806, 0x4000, 0x2806, 0x0000, -0x0B90, 0x0000,
            0x0534, 0x0000, -0x0268, 0x0000, 0x010A, 0x0000, -0x0067, 0x0000,
            0x0023, 0x0000, -0x000A, 0x0000, 0x0002, 0x0000, -0x0001,
        };

        // SPU-ADPCM prediction filters (fixed point, 6 fractional bits).
        constexpr int32_t kFilter0[5] = {0, 60, 115, 98, 122};
        constexpr int32_t kFilter1[5] = {0, 0, -52, -55, -60};

        constexpr int32_t clamp16(int32_t value) noexcept
        {
            return value < -0x8000 ? -0x8000 : (value > 0x7FFF ? 0x7FFF : value);
        }

        // Opt-in diagnostic: PS2X_SPU2_TRACE=1 logs voice setup, key on/off, transfers, loop events and
        // changes of the NAX/ENDX values the IOP reads back (capped so a long run stays readable).
        bool spu2TraceEnabled()
        {
            static const bool enabled = std::getenv("PS2X_SPU2_TRACE") != nullptr;
            return enabled;
        }
        template <typename... Args>
        void spu2Trace(const char *format, Args... args)
        {
            static unsigned lines = 0u;
            if (!spu2TraceEnabled() || lines >= 6000u)
                return;
            ++lines;
            std::fprintf(stderr, "[spu2] ");
            std::fprintf(stderr, format, args...);
            std::fputc(10, stderr);
        }

        void putLe32(uint8_t *out, uint32_t value)
        {
            out[0] = static_cast<uint8_t>(value);
            out[1] = static_cast<uint8_t>(value >> 8u);
            out[2] = static_cast<uint8_t>(value >> 16u);
            out[3] = static_cast<uint8_t>(value >> 24u);
        }

        void writeWavHeader(std::FILE *file, uint64_t frames)
        {
            const uint32_t dataBytes = static_cast<uint32_t>(std::min<uint64_t>(frames * 4u, 0xFFFFFF00u));
            uint8_t header[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                                  16, 0, 0, 0, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0,
                                  'd', 'a', 't', 'a', 0, 0, 0, 0};
            putLe32(header + 4, dataBytes + 36u);
            putLe32(header + 24, IopSpu2::kSampleRate);
            putLe32(header + 28, IopSpu2::kSampleRate * 4u);
            putLe32(header + 40, dataBytes);
            std::fseek(file, 0, SEEK_SET);
            std::fwrite(header, 1, sizeof(header), file);
            std::fseek(file, 0, SEEK_END);
        }
    }

    IopSpu2::IopSpu2()
        : m_regs(kRegisterBytes / 2u), m_ram(kRamHalfwords)
    {
        reset();
    }

    IopSpu2::~IopSpu2()
    {
        if (m_wav)
        {
            writeWavHeader(m_wav, m_wavFrames);
            std::fclose(m_wav);
        }
    }

    void IopSpu2::reset()
    {
        std::fill(m_regs.begin(), m_regs.end(), uint16_t{0});
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        for (Core &core : m_cores)
        {
            core = Core{};
            core.noiseLevel = 1u;
        }
        m_lastCycle = now();
        m_pending.clear();
    }

    void IopSpu2::attachClock(const uint64_t *cycles) noexcept
    {
        m_clock = cycles;
        m_lastCycle = now();
    }

    void IopSpu2::setAudioSink(AudioSink sink, void *user) noexcept
    {
        m_sink = sink;
        m_sinkUser = user;
    }

    uint16_t &IopSpu2::reg(uint32_t core, uint32_t offset) noexcept
    {
        return m_regs[((core * kCoreStride) + offset) / 2u];
    }

    uint32_t IopSpu2::reg32(uint32_t core, uint32_t offset) noexcept
    {
        return static_cast<uint32_t>(reg(core, offset)) | (static_cast<uint32_t>(reg(core, offset + 2u)) << 16u);
    }

    uint32_t IopSpu2::composedAddress(uint32_t core, uint32_t hiOffset) noexcept
    {
        const uint32_t hi = reg(core, hiOffset) & 0xFu;
        const uint32_t lo = reg(core, hiOffset + 2u);
        return ((hi << 16u) | lo) & kAddressMask;
    }

    void IopSpu2::storeAddress(uint32_t core, uint32_t hiOffset, uint32_t address) noexcept
    {
        address &= kAddressMask;
        reg(core, hiOffset) = static_cast<uint16_t>(address >> 16u);
        reg(core, hiOffset + 2u) = static_cast<uint16_t>(address & 0xFFFFu);
    }

    uint8_t IopSpu2::blockFlags(uint32_t halfwordAddress) const noexcept
    {
        // Byte 0 of a block is shift/filter, byte 1 the flags; sound RAM is little-endian.
        return static_cast<uint8_t>(m_ram[halfwordAddress & kAddressMask] >> 8u);
    }

    void IopSpu2::noteUnmodelled(uint32_t feature, const char *text)
    {
        if (m_notedFeatures & feature)
            return;
        m_notedFeatures |= feature;
        std::fprintf(stderr, "[spu2] not modelled: %s\n", text);
    }

    uint16_t IopSpu2::read16(uint32_t physicalAddress)
    {
        const uint32_t rel = (physicalAddress - kBase) & ~1u;
        const uint32_t core = rel / kCoreStride;
        const uint32_t offset = rel % kCoreStride;

        if (rel >= kRegMasterBase && rel < kMasterEnd)
        {
            const uint32_t masterCore = (rel - kRegMasterBase) / kRegMasterStride;
            const uint32_t field = (rel - kRegMasterBase) % kRegMasterStride;
            if (field == kMasterVolxL || field == kMasterVolxR)
            {
                advance();
                const Core &state = m_cores[masterCore];
                spu2Trace("read MVOLX c%u +0x%02x", masterCore, field);
                return static_cast<uint16_t>(field == kMasterVolxL ? state.masterLeft.level : state.masterRight.level);
            }
            if (spu2TraceEnabled())
            {
                const uint64_t context = traceContext();
                spu2Trace("read MASTER c%u +0x%02x = 0x%04x thread=%u pc=0x%x", masterCore, field, m_regs[rel / 2u],
                          static_cast<unsigned>(context >> 32u), static_cast<unsigned>(context));
            }
            return m_regs[rel / 2u];
        }
        if (offset < kVoiceParamEnd)
        {
            const uint32_t field = offset & 0xFu;
            if (field == kRegVoiceEnvx || field == kRegVoiceVolxL || field == kRegVoiceVolxR)
            {
                advance();
                const Voice &voice = m_cores[core].voices[offset / 0x10u];
                if (field == kRegVoiceEnvx)
                    return static_cast<uint16_t>(voice.envelope);
                return static_cast<uint16_t>(field == kRegVoiceVolxL ? voice.volumeLeft.level : voice.volumeRight.level);
            }
            return m_regs[rel / 2u];
        }
        if (offset >= kRegVoiceAddr && offset < kVoiceAddrEnd)
        {
            const uint32_t voice = (offset - kRegVoiceAddr) / kVoiceAddrStride;
            const uint32_t field = (offset - kRegVoiceAddr) % kVoiceAddrStride;
            if (field == 8u || field == 0xAu)
            {
                advance();
                const uint32_t nax = m_cores[core].voices[voice].nextAddress;
                if (spu2TraceEnabled() && field == 0xAu)
                {
                    static uint32_t lastNax[2][kVoices] = {};
                    if (lastNax[core][voice] != nax)
                    {
                        lastNax[core][voice] = nax;
                        spu2Trace("read NAX c%u v%u = 0x%05x active=%d t=%llu", core, voice, nax,
                                  m_cores[core].voices[voice].active ? 1 : 0, static_cast<unsigned long long>(now()));
                    }
                }
                return field == 8u ? static_cast<uint16_t>(nax >> 16u) : static_cast<uint16_t>(nax & 0xFFFFu);
            }
            if (field == 4u || field == 6u)
            {
                // The loop address follows loop-start flags met during playback.
                advance();
                const uint32_t lsa = m_cores[core].voices[voice].loopAddress;
                return field == 4u ? static_cast<uint16_t>(lsa >> 16u) : static_cast<uint16_t>(lsa & 0xFFFFu);
            }
        }
        if (offset == kRegEndx || offset == kRegEndx + 2u)
        {
            advance();
            const uint32_t endx = m_cores[core].endx;
            if (spu2TraceEnabled())
            {
                static uint32_t lastEndx[2] = {};
                if (lastEndx[core] != endx)
                {
                    lastEndx[core] = endx;
                    spu2Trace("read ENDX c%u = 0x%06x t=%llu", core, endx, static_cast<unsigned long long>(now()));
                }
            }
            return offset == kRegEndx ? static_cast<uint16_t>(endx & 0xFFFFu) : static_cast<uint16_t>((endx >> 16u) & 0xFFu);
        }
        return m_regs[rel / 2u];
    }

    void IopSpu2::write16(uint32_t physicalAddress, uint16_t value)
    {
        const uint32_t rel = (physicalAddress - kBase) & ~1u;
        const uint32_t core = rel / kCoreStride;
        const uint32_t offset = rel % kCoreStride;

        // Samples up to now were produced with the old register values.
        advance();

        if (rel >= kRegMasterBase && rel < kMasterEnd)
        {
            const uint32_t masterCore = (rel - kRegMasterBase) / kRegMasterStride;
            const uint32_t field = (rel - kRegMasterBase) % kRegMasterStride;
            m_regs[rel / 2u] = value;
            if (field == kMasterVolL)
                writeVolume(m_cores[masterCore].masterLeft, value);
            else if (field == kMasterVolR)
                writeVolume(m_cores[masterCore].masterRight, value);
            if (spu2TraceEnabled())
            {
                const uint64_t context = traceContext();
                spu2Trace("set MASTER c%u +0x%02x = 0x%04x thread=%u pc=0x%x", masterCore, field, value,
                          static_cast<unsigned>(context >> 32u), static_cast<unsigned>(context));
            }
            return;
        }
        if (offset < kVoiceParamEnd)
        {
            const uint32_t voiceIndex = offset / 0x10u;
            Voice &voice = m_cores[core].voices[voiceIndex];
            m_regs[rel / 2u] = value;
            switch (offset & 0xFu)
            {
            case kRegVoiceVolL:
                writeVolume(voice.volumeLeft, value);
                break;
            case kRegVoiceVolR:
                writeVolume(voice.volumeRight, value);
                break;
            case kRegVoicePitch:
                voice.pitch = value;
                spu2Trace("set PITCH c%u v%u = 0x%04x", core, voiceIndex, value);
                break;
            case kRegVoiceAdsr1:
                voice.adsr1 = value;
                break;
            case kRegVoiceAdsr2:
                voice.adsr2 = value;
                break;
            case kRegVoiceEnvx:
                voice.envelope = static_cast<int16_t>(value);
                break;
            default:
                break;
            }
            return;
        }
        if (offset >= kRegVoiceAddr && offset < kVoiceAddrEnd)
        {
            const uint32_t voiceIndex = (offset - kRegVoiceAddr) / kVoiceAddrStride;
            const uint32_t field = (offset - kRegVoiceAddr) % kVoiceAddrStride;
            const uint32_t fieldBase = kRegVoiceAddr + voiceIndex * kVoiceAddrStride + (field & ~2u);
            m_regs[rel / 2u] = value;
            Voice &voice = m_cores[core].voices[voiceIndex];
            const uint32_t address = composedAddress(core, fieldBase);
            if (field < 4u)
                voice.startAddress = address;
            else if (field < 8u)
                voice.loopAddress = address;
            else
            {
                voice.nextAddress = address;
                voice.counter = 0u;
                voice.needDecode = true;
            }
            if (field & 2u)
                spu2Trace("set %s c%u v%u = 0x%05x", field < 4u ? "SSA" : (field < 8u ? "LSAX" : "NAX"), core, voiceIndex, address);
            return;
        }

        switch (offset)
        {
        case kRegKeyOn:
            m_regs[rel / 2u] = value;
            keyOn(core, value);
            return;
        case kRegKeyOn + 2u:
            m_regs[rel / 2u] = value;
            keyOn(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            return;
        case kRegKeyOff:
            m_regs[rel / 2u] = value;
            keyOff(core, value);
            return;
        case kRegKeyOff + 2u:
            m_regs[rel / 2u] = value;
            keyOff(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            return;
        case kRegTransferData:
        {
            // Manual transfer: each write stores one halfword at the transfer address and advances it.
            const uint32_t address = composedAddress(core, kRegTransferAddrHi);
            m_ram[address] = value;
            storeAddress(core, kRegTransferAddrHi, address + 1u);
            return;
        }
        case kRegAttr:
            m_regs[rel / 2u] = value;
            if (value & 0x0040u)
                noteUnmodelled(kNoteIrq, "SPU2 interrupt (ATTR bit 6 set)");
            spu2Trace("set ATTR c%u = 0x%04x thread=%u t=%llu", core, value, static_cast<unsigned>(traceContext() >> 32u),
                      static_cast<unsigned long long>(now()));
            return;
        case kRegEffectStart:
        case kRegEffectStart + 2u:
            // Writing ESA also moves the reverb unit to the start of the effect area.
            m_regs[rel / 2u] = value;
            m_cores[core].reverbPosition = 0u;
            spu2Trace("set ESA c%u = 0x%05x", core, composedAddress(core, kRegEffectStart));
            return;
        case kRegAdmas:
            m_regs[rel / 2u] = value;
            if (value & 0x3u)
                noteUnmodelled(kNoteAutoDma, "core sound-data input (AutoDMA, ADMAS set)");
            return;
        case kRegMmix:
            m_regs[rel / 2u] = value;
            spu2Trace("set MMIX c%u = 0x%04x", core, value);
            return;
        default:
            m_regs[rel / 2u] = value;
            return;
        }
    }

    void IopSpu2::dmaWrite(uint32_t core, const uint8_t *data, uint32_t bytes, uint32_t sourceAddress)
    {
        if (!data || core > 1u)
            return;
        advance(); // playing voices heard the old contents up to now
        uint32_t address = composedAddress(core, kRegTransferAddrHi);
        const uint32_t halfwords = bytes / 2u;
        spu2Trace("DMA c%u TSA=0x%05x bytes=0x%x firstFlags=0x%02x lastFlags=0x%02x from=0x%x thread=%u", core, address, bytes,
                  bytes >= 2u ? data[1] : 0u, bytes >= 16u ? data[bytes - 15u] : 0u, sourceAddress,
                  static_cast<unsigned>(traceContext() >> 32u));
        if (spu2TraceEnabled() && bytes >= 48u)
        {
            char text[3u * 48u + 1u];
            for (uint32_t i = 0; i < 48u; ++i)
                std::snprintf(text + 3u * i, 4u, "%02x ", data[i]);
            spu2Trace("  first 3 blocks: %s", text);
        }
        for (uint32_t i = 0; i < halfwords; ++i)
        {
            m_ram[address] = static_cast<uint16_t>(data[2u * i] | (static_cast<uint16_t>(data[2u * i + 1u]) << 8u));
            address = (address + 1u) & kAddressMask;
        }
        storeAddress(core, kRegTransferAddrHi, address);
    }

    void IopSpu2::setStatusBits(uint32_t core, uint16_t bits)
    {
        if (core > 1u)
            return;
        reg(core, kRegStatus) |= bits;
    }

    void IopSpu2::keyOn(uint32_t core, uint32_t mask)
    {
        if (mask != 0u)
            spu2Trace("KON c%u mask=0x%06x t=%llu thread=%u", core, mask, static_cast<unsigned long long>(now()),
                      static_cast<unsigned>(traceContext() >> 32u));
        Core &state = m_cores[core];
        for (uint32_t v = 0; v < kVoices; ++v)
        {
            if ((mask & (1u << v)) == 0u)
                continue;
            Voice &voice = state.voices[v];
            voice.active = true;
            voice.nextAddress = voice.startAddress;
            voice.counter = 0u;
            voice.needDecode = true;
            voice.samples.fill(0);
            voice.history1 = 0;
            voice.history2 = 0;
            voice.phase = EnvelopePhase::Attack;
            voice.envelope = 0;
            voice.envelopeCounter = 0u;
            voice.lastOutput = 0;
            state.endx &= ~(1u << v);
            if (blockFlags(voice.nextAddress) & kFlagLoopStart)
                voice.loopAddress = voice.nextAddress;
            spu2Trace("  voice c%u v%u SSA=0x%05x pitch=0x%04x VOLL=0x%04x VOLR=0x%04x ADSR1=0x%04x ADSR2=0x%04x header=0x%04x "
                      "VMIXL=0x%06x VMIXR=0x%06x MMIX=0x%04x MVOL=0x%04x/0x%04x",
                      core, v, voice.startAddress, voice.pitch, voice.volumeLeft.reg, voice.volumeRight.reg, voice.adsr1,
                      voice.adsr2, m_ram[voice.startAddress & kAddressMask], reg32(core, kRegVmixL), reg32(core, kRegVmixR),
                      reg(core, kRegMmix), state.masterLeft.reg, state.masterRight.reg);
        }
    }

    void IopSpu2::keyOff(uint32_t core, uint32_t mask)
    {
        if (mask != 0u)
            spu2Trace("KOFF c%u mask=0x%06x t=%llu thread=%u", core, mask, static_cast<unsigned long long>(now()),
                      static_cast<unsigned>(traceContext() >> 32u));
        Core &state = m_cores[core];
        for (uint32_t v = 0; v < kVoices; ++v)
        {
            Voice &voice = state.voices[v];
            if ((mask & (1u << v)) == 0u || !voice.active || voice.phase == EnvelopePhase::Release)
                continue;
            // Key off starts the release; the voice keeps playing until its envelope reaches zero.
            voice.phase = EnvelopePhase::Release;
            voice.envelopeCounter = 0u;
        }
    }

    void IopSpu2::advance()
    {
        const uint64_t current = now();
        if (current <= m_lastCycle)
        {
            m_lastCycle = current;
            return;
        }
        uint64_t samples = (current - m_lastCycle) / kCyclesPerSample;
        if (samples == 0u)
            return;
        m_lastCycle += samples * kCyclesPerSample;
        samples = std::min(samples, kMaxSamplesPerAdvance);
        for (uint64_t i = 0; i < samples; ++i)
            runSample();
        if (m_pending.size() > kMaxPendingValues)
            m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(m_pending.size() - kMaxPendingValues / 2u));
    }

    void IopSpu2::flush()
    {
        advance();
        if (m_pending.empty())
            return;
        AudioSink sink = m_sink;
        void *user = m_sinkUser;
        if (!sink)
        {
            sink = g_audioSink.load();
            user = g_audioSinkUser.load();
        }
        const bool dumped = writeWav(m_pending.data(), m_pending.size() / 2u);
        if (sink)
            sink(user, m_pending.data(), m_pending.size() / 2u);
        if (sink || dumped)
            m_pending.clear(); // with no consumer the frames stay for pendingOutput()
    }

    bool IopSpu2::writeWav(const int16_t *frames, size_t frameCount)
    {
        if (!m_wavChecked)
        {
            m_wavChecked = true;
            if (const char *path = std::getenv("PS2X_AUDIO_WAV"); path && *path)
            {
                m_wav = std::fopen(path, "wb");
                if (m_wav)
                    writeWavHeader(m_wav, 0u);
                else
                    std::fprintf(stderr, "[spu2] cannot open PS2X_AUDIO_WAV file\n");
            }
        }
        if (!m_wav)
            return false;
        std::fwrite(frames, 4u, frameCount, m_wav);
        const uint64_t before = m_wavFrames;
        m_wavFrames += frameCount;
        if (before / kSampleRate != m_wavFrames / kSampleRate)
        {
            writeWavHeader(m_wav, m_wavFrames); // keep the file valid if the process is killed
            std::fflush(m_wav);
        }
        return true;
    }

    void IopSpu2::runSample()
    {
        int32_t left0 = 0, right0 = 0, left1 = 0, right1 = 0;
        mixCore(0u, 0, 0, left0, right0);
        mixCore(1u, left0, right0, left1, right1);
        m_pending.push_back(static_cast<int16_t>(left1));
        m_pending.push_back(static_cast<int16_t>(right1));
    }

    void IopSpu2::mixCore(uint32_t coreIndex, int32_t externalLeft, int32_t externalRight, int32_t &outLeft, int32_t &outRight)
    {
        Core &state = m_cores[coreIndex];
        stepNoise(coreIndex);
        const uint32_t pitchModulation = reg32(coreIndex, kRegPmon) & 0xFFFFFEu; // voice 0 has no source
        const uint32_t noise = reg32(coreIndex, kRegNon) & 0xFFFFFFu;
        const uint32_t dryLeftMask = reg32(coreIndex, kRegVmixL);
        const uint32_t dryRightMask = reg32(coreIndex, kRegVmixR);

        const uint32_t wetLeftMask = reg32(coreIndex, kRegVmixEL);
        const uint32_t wetRightMask = reg32(coreIndex, kRegVmixER);

        int32_t dryLeft = 0;
        int32_t dryRight = 0;
        int32_t wetLeft = 0;
        int32_t wetRight = 0;
        int32_t previous = 0;
        for (uint32_t v = 0; v < kVoices; ++v)
        {
            Voice &voice = state.voices[v];
            tickVolume(voice.volumeLeft);
            tickVolume(voice.volumeRight);
            if (!voice.active)
            {
                voice.lastOutput = 0;
                previous = 0;
                continue;
            }
            const uint32_t bit = 1u << v;
            const int32_t output = stepVoice(coreIndex, v, (pitchModulation & bit) ? previous + 0x8000 : -1, (noise & bit) != 0u);
            previous = output;
            const int32_t left = (output * voice.volumeLeft.level) >> 15;
            const int32_t right = (output * voice.volumeRight.level) >> 15;
            if (dryLeftMask & bit)
                dryLeft += left;
            if (dryRightMask & bit)
                dryRight += right;
            if (wetLeftMask & bit)
                wetLeft += left;
            if (wetRightMask & bit)
                wetRight += right;
        }

        tickVolume(state.masterLeft);
        tickVolume(state.masterRight);
        const uint16_t mmix = reg(coreIndex, kRegMmix);
        int32_t mixLeft = (mmix & kMmixVoiceDryL) ? clamp16(dryLeft) : 0;
        int32_t mixRight = (mmix & kMmixVoiceDryR) ? clamp16(dryRight) : 0;
        int32_t effectLeft = (mmix & kMmixVoiceWetL) ? clamp16(wetLeft) : 0;
        int32_t effectRight = (mmix & kMmixVoiceWetR) ? clamp16(wetRight) : 0;
        if (coreIndex == 1u)
        {
            // Core 0's output is core 1's external input, scaled by core 1's AVOL. AVOL is a plain signed
            // 16-bit volume (0x7FFF = full), unlike the voice and master volumes.
            const uint32_t master = kRegMasterBase + kRegMasterStride;
            const int32_t extVolLeft = static_cast<int16_t>(m_regs[(master + kMasterExtVolL) / 2u]);
            const int32_t extVolRight = static_cast<int16_t>(m_regs[(master + kMasterExtVolR) / 2u]);
            const int32_t extLeft = (externalLeft * extVolLeft) >> 15;
            const int32_t extRight = (externalRight * extVolRight) >> 15;
            if (mmix & kMmixExtDryL)
                mixLeft += extLeft;
            if (mmix & kMmixExtDryR)
                mixRight += extRight;
            if (mmix & kMmixExtWetL)
                effectLeft += extLeft;
            if (mmix & kMmixExtWetR)
                effectRight += extRight;
        }

        // The reverb unit's output, scaled by EVOL, joins the dry mix before the master volume.
        int32_t reverbLeft = 0;
        int32_t reverbRight = 0;
        stepReverb(coreIndex, clamp16(effectLeft), clamp16(effectRight), reverbLeft, reverbRight);
        const uint32_t masterBase = kRegMasterBase + coreIndex * kRegMasterStride;
        mixLeft += (reverbLeft * static_cast<int16_t>(m_regs[(masterBase + kMasterEffectVolL) / 2u])) >> 15;
        mixRight += (reverbRight * static_cast<int16_t>(m_regs[(masterBase + kMasterEffectVolR) / 2u])) >> 15;
        outLeft = clamp16((clamp16(mixLeft) * state.masterLeft.level) >> 15);
        outRight = clamp16((clamp16(mixRight) * state.masterRight.level) >> 15);
    }

    int32_t IopSpu2::stepVoice(uint32_t coreIndex, uint32_t voiceIndex, int32_t pitchFactor, bool noise)
    {
        Core &state = m_cores[coreIndex];
        Voice &voice = state.voices[voiceIndex];
        if (voice.needDecode)
            decodeBlock(voice);

        int32_t sample;
        if (noise)
        {
            sample = static_cast<int16_t>(state.noiseLevel);
        }
        else
        {
            const uint32_t index = voice.counter >> 12u; // newest of the four points is samples[index + 3]
            const uint32_t gauss = (voice.counter >> 4u) & 0xFFu;
            sample = (kSpuGauss[0x0FFu - gauss] * voice.samples[index]) >> 15;
            sample += (kSpuGauss[0x1FFu - gauss] * voice.samples[index + 1u]) >> 15;
            sample += (kSpuGauss[0x100u + gauss] * voice.samples[index + 2u]) >> 15;
            sample += (kSpuGauss[gauss] * voice.samples[index + 3u]) >> 15;
        }
        const int32_t output = (sample * voice.envelope) >> 15;
        voice.lastOutput = output;

        tickAdsr(voice);
        if (!voice.active)
            return output;

        uint32_t step = voice.pitch;
        if (pitchFactor >= 0)
        {
            // Pitch modulation by the previous voice's output (factor 0 .. 1.99), with the hardware's sign glitch.
            const int32_t modulated = (static_cast<int32_t>(static_cast<int16_t>(voice.pitch)) * pitchFactor) >> 15;
            step = static_cast<uint32_t>(modulated) & 0xFFFFu;
        }
        if (step > 0x3FFFu)
            step = 0x4000u;
        voice.counter += step;
        while (voice.counter >= kBlockCounter && voice.active)
        {
            voice.counter -= kBlockCounter;
            finishBlock(state, voiceIndex);
            if (voice.active)
                decodeBlock(voice);
        }
        return output;
    }

    void IopSpu2::decodeBlock(Voice &voice)
    {
        voice.needDecode = false;
        // The interpolator still needs the last three samples of the block before this one.
        voice.samples[0] = voice.samples[kSamplesPerBlock];
        voice.samples[1] = voice.samples[kSamplesPerBlock + 1u];
        voice.samples[2] = voice.samples[kSamplesPerBlock + 2u];

        const uint32_t base = voice.nextAddress;
        const uint16_t header = m_ram[base & kAddressMask];
        uint32_t shift = header & 0xFu;
        if (shift > 12u)
            shift = 9u; // hardware behaviour for the invalid shifts 13..15
        const uint32_t filter = std::min<uint32_t>((header >> 4u) & 0x7u, 4u);
        const int32_t f0 = kFilter0[filter];
        const int32_t f1 = kFilter1[filter];
        int32_t h1 = voice.history1;
        int32_t h2 = voice.history2;
        for (uint32_t i = 0; i < kSamplesPerBlock; ++i)
        {
            // Data bytes 2..15: two samples per byte, low nibble first.
            const uint16_t halfword = m_ram[(base + 1u + i / 4u) & kAddressMask];
            const uint32_t nibble = (halfword >> (((i / 2u) & 1u) * 8u + (i & 1u) * 4u)) & 0xFu;
            int32_t value = static_cast<int16_t>(nibble << 12u) >> shift;
            value += (h1 * f0 + h2 * f1 + 32) >> 6;
            value = clamp16(value);
            h2 = h1;
            h1 = value;
            voice.samples[3u + i] = static_cast<int16_t>(value);
        }
        voice.history1 = h1;
        voice.history2 = h2;
    }

    void IopSpu2::finishBlock(Core &state, uint32_t voiceIndex)
    {
        Voice &voice = state.voices[voiceIndex];
        // Finished the block at NAX: its flags decide where playback continues.
        const uint8_t flags = blockFlags(voice.nextAddress);
        if (flags & kFlagLoopEnd)
        {
            spu2Trace("loop-end v%u at 0x%05x flags=0x%02x -> 0x%05x%s", voiceIndex, voice.nextAddress, flags,
                      voice.loopAddress, (flags & kFlagRepeat) ? "" : " (stop)");
            state.endx |= 1u << voiceIndex;
            voice.nextAddress = voice.loopAddress;
            if ((flags & kFlagRepeat) == 0u)
            {
                // End + mute: the envelope is forced to zero and the voice falls silent.
                voice.active = false;
                voice.phase = EnvelopePhase::Off;
                voice.envelope = 0;
                voice.counter = 0u;
            }
        }
        else
        {
            voice.nextAddress = (voice.nextAddress + kHalfwordsPerBlock) & kAddressMask;
        }

        if (blockFlags(voice.nextAddress) & kFlagLoopStart)
            voice.loopAddress = voice.nextAddress;
    }

    bool IopSpu2::tickEnvelope(int32_t &level, uint32_t &counter, uint32_t rate, bool exponential, bool decreasing,
                               bool phaseNegative, bool neverSteps)
    {
        const int32_t shift = static_cast<int32_t>(rate >> 2u);
        int32_t step = 7 - static_cast<int32_t>(rate & 3u);
        if (decreasing != phaseNegative)
            step = ~step; // +7,+6,+5,+4 => -8,-7,-6,-5
        step *= 1 << std::max(0, 11 - shift);
        uint32_t increment = 0x8000u >> std::max(0, shift - 11);
        if (exponential && !decreasing && level > 0x6000)
        {
            if (shift < 10)
                step >>= 2;
            else if (shift >= 11)
                increment >>= 2u;
            else
            {
                step >>= 1;
                increment >>= 1u;
            }
        }
        else if (exponential && decreasing)
        {
            step = (step * level) >> 15;
        }
        if (!neverSteps)
            increment = std::max<uint32_t>(increment, 1u);

        counter += increment;
        if ((counter & 0x8000u) == 0u)
            return false;
        counter = 0u;

        level += step;
        if (!decreasing)
            level = std::clamp(level, -0x8000, 0x7FFF);
        else if (phaseNegative)
            level = std::clamp(level, -0x8000, 0);
        else
            level = std::max(level, 0);
        return true;
    }

    void IopSpu2::tickAdsr(Voice &voice)
    {
        switch (voice.phase)
        {
        case EnvelopePhase::Attack:
        {
            const uint32_t rate = (voice.adsr1 >> 8u) & 0x7Fu;
            tickEnvelope(voice.envelope, voice.envelopeCounter, rate, (voice.adsr1 & 0x8000u) != 0u, false, false, rate == 0x7Fu);
            if (voice.envelope >= 0x7FFF)
            {
                voice.phase = EnvelopePhase::Decay;
                voice.envelopeCounter = 0u;
            }
            break;
        }
        case EnvelopePhase::Decay:
        {
            const uint32_t rate = ((voice.adsr1 >> 4u) & 0xFu) << 2u;
            tickEnvelope(voice.envelope, voice.envelopeCounter, rate, true, true, false, false);
            const int32_t sustainLevel = std::min<int32_t>(static_cast<int32_t>((voice.adsr1 & 0xFu) + 1u) * 0x800, 0x7FFF);
            if (voice.envelope <= sustainLevel)
            {
                voice.phase = EnvelopePhase::Sustain;
                voice.envelopeCounter = 0u;
            }
            break;
        }
        case EnvelopePhase::Sustain:
        {
            const uint32_t rate = (voice.adsr2 >> 6u) & 0x7Fu;
            tickEnvelope(voice.envelope, voice.envelopeCounter, rate, (voice.adsr2 & 0x8000u) != 0u,
                         (voice.adsr2 & 0x4000u) != 0u, false, rate == 0x7Fu);
            break;
        }
        case EnvelopePhase::Release:
        {
            const uint32_t shift = voice.adsr2 & 0x1Fu;
            tickEnvelope(voice.envelope, voice.envelopeCounter, shift << 2u, (voice.adsr2 & 0x20u) != 0u, true, false, shift == 0x1Fu);
            if (voice.envelope <= 0)
            {
                voice.envelope = 0;
                voice.phase = EnvelopePhase::Off;
                voice.active = false;
            }
            break;
        }
        case EnvelopePhase::Off:
            break;
        }
    }

    void IopSpu2::writeVolume(Volume &volume, uint16_t value)
    {
        volume.reg = value;
        if ((value & 0x8000u) == 0u)
            volume.level = static_cast<int16_t>(value << 1u); // direct mode: bits 0..14 hold volume / 2
    }

    void IopSpu2::tickVolume(Volume &volume)
    {
        if ((volume.reg & 0x8000u) == 0u)
            return;
        const uint32_t rate = volume.reg & 0x7Fu;
        tickEnvelope(volume.level, volume.counter, rate, (volume.reg & 0x4000u) != 0u, (volume.reg & 0x2000u) != 0u,
                     (volume.reg & 0x1000u) != 0u, rate == 0x7Fu);
    }

    void IopSpu2::stepReverb(uint32_t coreIndex, int32_t inputLeft, int32_t inputRight, int32_t &outLeft, int32_t &outRight)
    {
        Core &state = m_cores[coreIndex];
        const uint32_t history = state.reverbHistoryIndex;
        state.reverbInput[0][history] = static_cast<int16_t>(inputLeft);
        state.reverbInput[1][history] = static_cast<int16_t>(inputRight);

        const uint32_t start = composedAddress(coreIndex, kRegEffectStart);
        const uint32_t end = ((static_cast<uint32_t>(reg(coreIndex, kRegEffectEnd)) & 0xFu) << 16u) | 0xFFFFu;
        const uint32_t side = state.reverbRight ? 1u : 0u;
        int32_t result = 0;
        if (end >= start)
        {
            const uint32_t size = end - start + 1u;
            if (state.reverbPosition >= size)
                state.reverbPosition = 0u;
            const auto address = [&](uint32_t which, int32_t adjust = 0) -> uint32_t
            {
                const uint32_t offset = composedAddress(coreIndex, kRegReverbAddr + which * 4u);
                return start + (state.reverbPosition + offset + static_cast<uint32_t>(static_cast<int32_t>(size) + adjust)) % size;
            };
            const auto sample = [&](uint32_t halfword) -> int32_t { return static_cast<int16_t>(m_ram[halfword & kAddressMask]); };
            const auto volume = [&](uint32_t which) -> int32_t
            {
                const uint32_t base = kRegMasterBase + coreIndex * kRegMasterStride + kMasterReverbVol;
                return static_cast<int16_t>(m_regs[(base + which * 2u) / 2u]);
            };
            const auto scale = [](int32_t value, int32_t factor) -> int32_t { return (value * factor) >> 15; };

            // Input of this side, low-pass filtered because the unit runs at half the sample rate.
            int32_t filtered = 0;
            for (uint32_t i = 0; i < 39u; ++i)
                filtered += kReverbFir[i] * state.reverbInput[side][(history + 64u - 38u + i) & 63u];
            const int32_t input = scale(clamp16(filtered >> 15), volume(side ? vRIN : vLIN));

            const uint32_t sameDest = address(side ? mRSAME : mLSAME);
            const uint32_t samePrevious = address(side ? mRSAME : mLSAME, -1);
            const uint32_t diffDest = address(side ? mRDIFF : mLDIFF);
            const uint32_t diffPrevious = address(side ? mRDIFF : mLDIFF, -1);
            const int32_t apf1Offset = static_cast<int32_t>(composedAddress(coreIndex, kRegReverbAddr + dAPF1 * 4u));
            const int32_t apf2Offset = static_cast<int32_t>(composedAddress(coreIndex, kRegReverbAddr + dAPF2 * 4u));
            const uint32_t apf1Dest = address(side ? mRAPF1 : mLAPF1);
            const uint32_t apf1Source = address(side ? mRAPF1 : mLAPF1, -(apf1Offset % static_cast<int32_t>(size)));
            const uint32_t apf2Dest = address(side ? mRAPF2 : mLAPF2);
            const uint32_t apf2Source = address(side ? mRAPF2 : mLAPF2, -(apf2Offset % static_cast<int32_t>(size)));

            // Same-side and different-side reflections (the different-side one reads the other side's data).
            const int32_t same = scale(input + scale(sample(address(side ? dRSAME : dLSAME)), volume(vWALL)) - sample(samePrevious),
                                       volume(vIIR)) + sample(samePrevious);
            const int32_t diff = scale(input + scale(sample(address(side ? dLDIFF : dRDIFF)), volume(vWALL)) - sample(diffPrevious),
                                       volume(vIIR)) + sample(diffPrevious);
            // Early echo: four comb taps, then two all-pass filters.
            int32_t out = scale(sample(address(side ? mRCOMB1 : mLCOMB1)), volume(vCOMB1)) +
                          scale(sample(address(side ? mRCOMB2 : mLCOMB2)), volume(vCOMB2)) +
                          scale(sample(address(side ? mRCOMB3 : mLCOMB3)), volume(vCOMB3)) +
                          scale(sample(address(side ? mRCOMB4 : mLCOMB4)), volume(vCOMB4));
            const int32_t apf1 = out - scale(sample(apf1Source), volume(vAPF1));
            out = sample(apf1Source) + scale(apf1, volume(vAPF1));
            const int32_t apf2 = out - scale(sample(apf2Source), volume(vAPF2));
            out = sample(apf2Source) + scale(apf2, volume(vAPF2));

            // ATTR bit 7 only gates the writes; the unit keeps reading and producing output.
            if (reg(coreIndex, kRegAttr) & 0x0080u)
            {
                m_ram[sameDest & kAddressMask] = static_cast<uint16_t>(clamp16(same));
                m_ram[diffDest & kAddressMask] = static_cast<uint16_t>(clamp16(diff));
                m_ram[apf1Dest & kAddressMask] = static_cast<uint16_t>(clamp16(apf1));
                m_ram[apf2Dest & kAddressMask] = static_cast<uint16_t>(clamp16(apf2));
            }
            result = clamp16(out);
        }

        // Back to the full rate: this side's new value, a zero for the other side, through the same filter.
        state.reverbOutput[side][history] = static_cast<int16_t>(result);
        state.reverbOutput[side ^ 1u][history] = 0;
        int32_t left = 0;
        int32_t right = 0;
        for (uint32_t i = 0; i < 39u; ++i)
        {
            const uint32_t at = (history + 64u - 38u + i) & 63u;
            left += kReverbFir[i] * state.reverbOutput[0][at];
            right += kReverbFir[i] * state.reverbOutput[1][at];
        }
        outLeft = clamp16(left >> 14);
        outRight = clamp16(right >> 14);

        state.reverbHistoryIndex = (history + 1u) & 63u;
        if (state.reverbRight)
            ++state.reverbPosition; // one step per left + right pair
        state.reverbRight = !state.reverbRight;
    }

    void IopSpu2::stepNoise(uint32_t coreIndex)
    {
        Core &state = m_cores[coreIndex];
        const uint16_t attr = reg(coreIndex, kRegAttr);
        const int32_t reload = 0x20000 >> ((attr >> 10u) & 0xFu);
        state.noiseTimer -= 4 + static_cast<int32_t>((attr >> 8u) & 3u);
        const uint32_t level = state.noiseLevel;
        const uint32_t parity = ((level >> 15u) ^ (level >> 12u) ^ (level >> 11u) ^ (level >> 10u) ^ 1u) & 1u;
        if (state.noiseTimer < 0)
        {
            state.noiseLevel = static_cast<uint16_t>(level * 2u + parity);
            state.noiseTimer += reload;
            if (state.noiseTimer < 0)
                state.noiseTimer += reload;
        }
    }
}
