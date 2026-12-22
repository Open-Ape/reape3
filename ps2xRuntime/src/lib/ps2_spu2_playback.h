#pragma once

#include "ps2x/iop/iop_audio.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <mutex>

namespace ps2x::audio
{
    // One IOP producer and one device callback. All sizes and offsets count stereo frames.
    class Spu2PlaybackBuffer
    {
    public:
        void push(const int16_t *input, size_t count)
        {
            if (count == 0)
                return;
            std::lock_guard lock(m_mutex);
            // Keep the most recent second during fast-forward, even for a single large push.
            if (count > kCapacity)
            {
                input += 2 * (count - kCapacity);
                count = kCapacity;
            }
            if (m_frames + count > kCapacity)
            {
                consume(m_frames + count - kCapacity);
                m_discontinuity = true;
            }
            const size_t write = (m_read + m_frames) % kCapacity;
            const size_t first = std::min(count, kCapacity - write);
            std::copy_n(input, 2 * first, m_ring.data() + 2 * write);
            std::copy_n(input + 2 * first, 2 * (count - first), m_ring.data());
            m_frames += count;
        }

        void pull(int16_t *output, size_t count)
        {
            while (count != 0)
            {
                if (m_cursor == m_length && !renderBlock())
                {
                    std::fill_n(output, 2 * count, 0);
                    return;
                }
                const size_t n = std::min(count, m_length - m_cursor);
                std::copy_n(m_output.data() + 2 * m_cursor, 2 * n, output);
                output += 2 * n;
                count -= n;
                m_cursor += n;
            }
        }

        struct Stats
        {
            uint64_t blocks = 0;
            uint64_t stretched = 0;
            uint64_t underruns = 0;
        };

        Stats stats() const
        {
            std::lock_guard lock(m_mutex);
            return m_stats;
        }

        // Called only after the sink and device callback are detached.
        void reset()
        {
            m_read = m_frames = m_cursor = m_length = 0;
            m_playing = m_blend = m_discontinuity = false;
            m_stats = {};
        }

    private:
        static constexpr size_t kCapacity = iop::kAudioSampleRate;
        static constexpr size_t kStart = kCapacity / 10; // 100 ms of guest audio
        static constexpr size_t kBlock = kCapacity / 100; // 10 ms of device audio
        static constexpr size_t kOverlap = kBlock / 2;
        static constexpr size_t kWindow = 2 * kBlock; // minimum stretch input including overlap
        static constexpr size_t kReserve = kWindow + kBlock; // 10 ms margin above the search window
        // Spread the last 10 ms above the window across 300 ms of device time.
        // Paired guest fields can leave a gap longer than 20 device blocks.
        static constexpr size_t kMinAdvance = (kReserve - kWindow) / 30;
        static_assert(kMinAdvance > 0);
        static constexpr size_t kUnity = 7 * kBlock; // tolerate 30 ms of scheduling jitter

        void consume(size_t n)
        {
            m_read = (m_read + n) % kCapacity;
            m_frames -= n;
        }

        // Return one search window when stretching, up to one block for direct
        // playback, or zero while buffering. Match outside the IOP's lock.
        size_t readBlock()
        {
            std::lock_guard lock(m_mutex);
            if (!m_playing && m_frames < kStart)
                return 0;
            if (m_frames == 0)
            {
                m_playing = false;
                ++m_stats.underruns;
                return 0;
            }
            m_playing = true;
            ++m_stats.blocks;
            const bool stretch = m_frames >= kWindow && m_frames < kUnity;
            // At the normal reserve search up to 720 offsets, enough for a
            // full 80 Hz period. Shorten the search instead of raising the
            // buffering threshold as input runs low.
            const size_t n = std::min(stretch ? kReserve : kBlock, m_frames);
            if (m_discontinuity)
            {
                m_blend = false;
                m_discontinuity = false;
            }
            const size_t first = std::min(n, kCapacity - m_read);
            std::copy_n(m_ring.data() + 2 * m_read, 2 * first, m_window.data());
            std::copy_n(m_ring.data(), 2 * (n - first), m_window.data() + 2 * first);
            if (stretch)
            {
                // As the reserve shrinks, advance less for each output block. Always
                // make progress so a stopped guest drains to silence in bounded time.
                const size_t available = std::max(m_frames, kReserve) - kReserve;
                const size_t step = kBlock * available / (kUnity - kReserve);
                consume(std::max(kMinAdvance, step));
                ++m_stats.stretched;
            }
            else
                consume(n);
            return n;
        }

        // Choose a common offset for both channels. Minimize the absolute error
        // against the previous block's continuation, then crossfade at native pitch.
        size_t matchOffset(size_t frames) const
        {
            int best = std::numeric_limits<int>::max();
            size_t offset = 0;
            for (size_t start = 0; start + kBlock + kOverlap <= frames && best != 0; ++start)
            {
                int error = 0;
                for (size_t i = 0; i < 2 * kOverlap && error < best; ++i)
                    error += std::abs(m_window[2 * start + i] - m_tail[i]);
                if (error < best)
                {
                    best = error;
                    offset = start;
                }
            }
            return offset;
        }

        bool renderBlock()
        {
            const size_t n = readBlock();
            if (n == 0)
                return false;
            const bool stretch = n >= kWindow;
            const auto *input = m_window.data() + (stretch && m_blend ? 2 * matchOffset(n) : 0);
            m_cursor = 0;
            m_length = std::min(kBlock, n);
            std::copy_n(input, 2 * m_length, m_output.data());
            if (m_blend)
            {
                const int overlap = static_cast<int>(std::min(m_length, kOverlap));
                for (int i = 0; i < 2 * overlap; ++i)
                {
                    const int weight = i / 2 + 1;
                    m_output[i] = static_cast<int16_t>((m_tail[i] * (overlap - weight) + input[i] * weight) / overlap);
                }
            }
            if (stretch)
                std::copy_n(input + 2 * kBlock, m_tail.size(), m_tail.data());
            m_blend = stretch;
            return true;
        }

        mutable std::mutex m_mutex;
        std::array<int16_t, 2 * kCapacity> m_ring{};
        size_t m_read = 0, m_frames = 0;
        bool m_playing = false;
        bool m_discontinuity = false;
        Stats m_stats;

        // Callback-owned scratch space. No allocations or host clock reads during playback.
        std::array<int16_t, 2 * kReserve> m_window{};
        std::array<int16_t, 2 * kBlock> m_output{};
        std::array<int16_t, 2 * kOverlap> m_tail{};
        size_t m_cursor = 0, m_length = 0;
        bool m_blend = false;
    };
}
