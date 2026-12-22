#pragma once

#include "runtime/gs/gs_display_layout.h"
#include "runtime/gs/gs_frontend.h"

#include <raylib.h>
#include <vector>

#if defined(_WIN32) && defined(PLATFORM_DESKTOP) && defined(GRAPHICS_API_OPENGL_33) && \
    !defined(USE_LIBTYPE_SHARED) && __has_include("external/glad.h")
#include "external/glad.h"
#define PS2X_HAS_FRAME_PBO
#endif

namespace GSWindow
{
    constexpr size_t textureBytes = GSDisplay::kHostFrameWidth * GSDisplay::kHostFrameHeight * 4u;

#ifdef PS2X_HAS_FRAME_PBO
    // The window thread owns the GL context. Submit this very field from fresh
    // storage. GL keeps the storage alive until its queued texture update ends.
    class UnpackBuffer
    {
    public:
        UnpackBuffer()
        {
            glGenBuffers(1, &id);
            if (id != 0)
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, id);
        }

        ~UnpackBuffer()
        {
            if (id != 0)
            {
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                glDeleteBuffers(1, &id);
            }
        }

        UnpackBuffer(const UnpackBuffer &) = delete;
        UnpackBuffer &operator=(const UnpackBuffer &) = delete;

        bool submit(Texture2D tex, const GS &gs, GSHostFrameInfo &frame) const
        {
            if (id == 0)
                return false;
            glBufferData(GL_PIXEL_UNPACK_BUFFER, textureBytes, nullptr, GL_STREAM_DRAW);
            auto *data = static_cast<uint8_t *>(glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, textureBytes, GL_MAP_WRITE_BIT));
            if (!data)
                return false;
            const bool valid = gs.copyLatchedHostTexture({data, textureBytes}, frame);
            if (!glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER) || !valid)
                return false;
            // With a pixel unpack buffer bound, nullptr is byte offset zero.
            UpdateTexture(tex, nullptr);
            return true;
        }

    private:
        GLuint id = 0;
    };
#endif

    inline bool upload(Texture2D tex, const GS &gs, GSHostFrameInfo &frame)
    {
#ifdef PS2X_HAS_FRAME_PBO
        if (GLAD_GL_VERSION_3_0 && glGenBuffers && glBindBuffer && glBufferData && glMapBufferRange &&
            glUnmapBuffer && glDeleteBuffers && UnpackBuffer{}.submit(tex, gs, frame))
            return true;
#endif
        // No GL entry points, or the driver could not supply staging memory.
        static thread_local std::vector<uint8_t> pixels(textureBytes);
        if (!gs.copyLatchedHostTexture(pixels, frame))
            return false;
        UpdateTexture(tex, pixels.data());
        return true;
    }
}

#undef PS2X_HAS_FRAME_PBO
