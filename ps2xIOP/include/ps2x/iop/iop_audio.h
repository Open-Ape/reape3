#pragma once

#include <cstddef>
#include <cstdint>

namespace ps2x::iop
{
    // Output of the emulated SPU2: interleaved stereo frames (left, right), 16-bit, at kAudioSampleRate
    // of emulated time. The sink is called on the thread that runs the IOP, a few milliseconds of audio
    // at a time. Set it before the IOP starts producing sound; nullptr removes it.
    inline constexpr uint32_t kAudioSampleRate = 48000u;
    using AudioSink = void (*)(void *user, const int16_t *frames, size_t frameCount);
    void setAudioSink(AudioSink sink, void *user) noexcept;
}
