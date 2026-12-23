#include "runtime/ps2_health.h"
#include "ps2_runtime.h"
#ifdef _WIN32
#include "cards/card_session.h"
#endif
#include "ps2_log.h"
#include "runtime/ps2_reference.h"
#include "ps2_stubs.h"
#include "Kernel/Stubs/SIF.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_frontend.h"
#include "gs/gs_window_upload.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2x/iop/iop_audio.h"
#if !defined(PLATFORM_VITA)
#include "ps2_spu2_playback.h"
#endif
#include "runtime/ps2_vu1_capture.h"
#include "runtime/ps2_slow_log.h"
#include "runtime/ps2_ipu.h"
#include "ps2_vif1_deferred.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <mutex>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#if !defined(PLATFORM_VITA)
// PS2X_AUDIO_OUT=0 disables host playback. The SPU2 mixer and WAV dump stay on guest time.
// PS2X_AUDIO_OUT=null (diagnostic): no device, but everything up to it. A thread takes the samples as a device would, by the PC's clock or
// PS2X_AUDIO_NULL_RATE times as fast (0.999: a slow device), and says every ten seconds how the buffer does.
namespace
{
    struct Spu2Playback
    {
        ps2x::audio::Spu2PlaybackBuffer buffer;
        AudioStream stream{};
        bool started = false;
        std::jthread nullDevice;
    };
    Spu2Playback s_spu2Playback;

    void spu2PlaybackPush(void *, const int16_t *frames, size_t frameCount)
    {
        s_spu2Playback.buffer.push(frames, frameCount);
    }

    void spu2PlaybackPull(void *buffer, unsigned int frameCount)
    {
        s_spu2Playback.buffer.pull(static_cast<int16_t *>(buffer), frameCount);
    }

    void runNullDevice(const std::stop_token &stop)
    {
        const char *setting = std::getenv("PS2X_AUDIO_NULL_RATE");
        const double rate = setting && std::atof(setting) > 0.0 ? std::atof(setting) : 1.0;
        constexpr size_t kFrames = 3u * ps2x::iop::kAudioSampleRate / 100u; // 30 ms at a time, as Windows does it
        std::array<int16_t, 2u * kFrames> frames{};
        ps2x::audio::Spu2PlaybackBuffer &buffer = s_spu2Playback.buffer;
        size_t lowest = SIZE_MAX, highest = 0u, silent = 0u;
        const auto start = std::chrono::steady_clock::now();
        for (uint64_t block = 0u; !stop.stop_requested(); ++block)
        {
            std::this_thread::sleep_until(start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                      std::chrono::duration<double>(static_cast<double>(block) * 0.03 / rate)));
            const uint64_t played = buffer.stats().blocks;
            const size_t level = buffer.level();
            buffer.pull(frames.data(), kFrames);
            if (played == 0u)
                continue;
            lowest = std::min(lowest, level);
            highest = std::max(highest, level);
            silent += buffer.stats().blocks == played;
            if (block % 334u == 333u)
            {
                const auto s = buffer.stats();
                std::fprintf(stderr, "[audio] %llu s: %llu blocks of 10 ms, %llu slower, %llu faster, %llu gaps, %llu silent, %llu frames dropped, delay %.0f to %.0f ms\n",
                             static_cast<unsigned long long>((block + 1u) * 3u / 100u), static_cast<unsigned long long>(s.blocks),
                             static_cast<unsigned long long>(s.stretched), static_cast<unsigned long long>(s.squeezed),
                             static_cast<unsigned long long>(s.underruns), static_cast<unsigned long long>(silent),
                             static_cast<unsigned long long>(s.dropped), static_cast<double>(lowest) / 48.0, static_cast<double>(highest) / 48.0);
                lowest = SIZE_MAX, highest = 0u;
            }
        }
    }

    void startSpu2Playback()
    {
        const char *setting = std::getenv("PS2X_AUDIO_OUT");
        if (setting && std::strcmp(setting, "null") == 0 && !s_spu2Playback.started)
        {
            s_spu2Playback.started = true;
            s_spu2Playback.nullDevice = std::jthread(runNullDevice);
            ps2x::iop::setAudioSink(spu2PlaybackPush, nullptr);
            return;
        }
        if ((setting && setting[0] == '0') || !IsAudioDeviceReady() || s_spu2Playback.started)
            return;
        s_spu2Playback.stream = LoadAudioStream(ps2x::iop::kAudioSampleRate, 16, 2);
        SetAudioStreamCallback(s_spu2Playback.stream, spu2PlaybackPull);
        PlayAudioStream(s_spu2Playback.stream);
        s_spu2Playback.started = true;
        ps2x::iop::setAudioSink(spu2PlaybackPush, nullptr);
    }

    void stopSpu2Playback()
    {
        ps2x::iop::setAudioSink(nullptr, nullptr);
        if (!s_spu2Playback.started)
            return;
        if (s_spu2Playback.nullDevice.joinable())
        {
            s_spu2Playback.nullDevice.request_stop();
            s_spu2Playback.nullDevice.join();
        }
        else
        {
            StopAudioStream(s_spu2Playback.stream);
            UnloadAudioStream(s_spu2Playback.stream);
        }
        s_spu2Playback.started = false;
        s_spu2Playback.buffer.reset();
    }
}
#endif

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;
    // Kernel RAM below the game image. The first 16 KiB belong to SIF,
    // leaving 23 disjoint 16 KiB stacks for concurrent callbacks.
    constexpr uint32_t kAsyncCallbackArenaFloor = ps2_stubs::kRawRpcScratch + ps2_stubs::kRawRpcCapacity;
    constexpr uint32_t kAsyncCallbackArenaTop = 0x00100000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    DispatchHistory g_dispatchHistory; // for error messages; only the EE executor dispatches

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (exceptionCode == EXCEPTION_RESERVED_INSTRUCTION)
            ps2x::health::hit("ee.reserved", ctx->pc);
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// Diagnostic PNG of the presented picture only (the frame texture is 640x512 and its unused area is
// transparent). Pixels stay exact (evidence; analysis scripts use framebuffer coordinates); set
// PS2X_DIAGNOSTIC_FRAME_ASPECT=1 to stretch to the PS2's logical display width like the window does.
static bool ExportPresentedFrame(const Texture2D &tex, uint32_t presentWidth, uint32_t presentHeight,
                                 uint32_t logicalWidth, const char *name)
{
    static const bool s_stretch = std::getenv("PS2X_DIAGNOSTIC_FRAME_ASPECT") != nullptr;
    Image image = LoadImageFromTexture(tex);
    const int w = static_cast<int>(std::min<uint32_t>(std::max<uint32_t>(1u, presentWidth), static_cast<uint32_t>(image.width)));
    const int h = static_cast<int>(std::min<uint32_t>(std::max<uint32_t>(1u, presentHeight), static_cast<uint32_t>(image.height)));
    ImageCrop(&image, Rectangle{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)});
    if (s_stretch && logicalWidth != 0u && static_cast<int>(logicalWidth) != w)
        ImageResize(&image, static_cast<int>(logicalWidth), h);
    const bool exported = ExportImage(image, name);
    UnloadImage(image);
    return exported;
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, GSHostFrameInfo &shown)
{
    // vsyncTick is only a hint to avoid copying an unchanged surface. The
    // metadata and actual tick always come from the same latch as the pixels.
    if (shown.valid && shown.tick == rt->memory().gs().vsyncTick.load(std::memory_order_acquire))
        return;

    GSHostFrameInfo frame{};
    if (!GSWindow::upload(tex, rt->gs(), frame))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        shown = {0, FB_WIDTH, DEFAULT_DISPLAY_HEIGHT, FB_WIDTH};
        return;
    }
    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u || frame.displayFbp != shown.displayFbp ||
            frame.sourceFbp != shown.sourceFbp || frame.usedPreferred != shown.usedPreferred ||
            width != shown.width || height != shown.height)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount << " tick=" << frame.tick
                      << " displayFbp=" << frame.displayFbp << " sourceFbp=" << frame.sourceFbp
                      << " size=" << width << "x" << height << " preferred=" << frame.usedPreferred << std::endl;
        }
        ++s_uploadDebugCount;
    });
    shown = frame;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = kAsyncCallbackArenaFloor;
    m_asyncCallbackStackTop = kAsyncCallbackArenaTop;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        // VIF1 callbacks refer to this runtime's scheduler, VU and GS. Wait
        // before member destruction and never lend these hooks to another EE.
        ps2x::vif1defer::forget(m_memory);
        if (ps2x::vif1defer::g_hooks.user == this)
            ps2x::vif1defer::g_hooks = {};
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        stopSpu2Playback();
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    const auto result = m_iopSubsystem->loadModule(path, arguments, argumentSize);
    if (!result.handled || result.moduleId <= 0)
        ps2x::health::hit("iop.module_load");
    return result;
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    const auto result = m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
    if (!result.handled || result.moduleId <= 0)
        ps2x::health::hit("iop.module_load");
    return result;
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
}

uint64_t PS2Runtime::quietIopEeCycles() const noexcept
{
    return m_iopSubsystem->quietEeCycles();
}

void PS2Runtime::iopVblankStarted(uint64_t eePeriodCycles, uint64_t eeCyclesAgo) noexcept
{
    m_iopSubsystem->vblankStarted(eePeriodCycles, eeCyclesAgo);
    constexpr uint32_t kMemoryCardServer = 0x80000400u;
    if (m_iopSubsystem->rpcRunning(kMemoryCardServer))
        m_padBackend.holdReplayField();
}

void PS2Runtime::resetIop()
{
    ps2_stubs::resetRawSifTransport();
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setGsReadbackCallback([this](uint8_t *data, uint32_t size)
                                   { return m_gs.consumeLocalToHostBytes(data, size); });
    auto runVu1 = [this](uint32_t startPC, uint32_t top, uint32_t itop, bool resume) {
        const bool deferred = ps2x::vif1defer::g_pass == 2;
        auto *cpu = deferred || !m_eeScheduler ? nullptr : m_eeScheduler->currentContext();
        if (!deferred && !cpu)
            cpu = &m_cpuContext;
        const uint32_t fbrst = deferred ? ps2x::vif1defer::g_kickFbrst : cpu->vu0_fbrst;
        m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0;
        m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0;
        if (resume)
            m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                         m_gs, &m_memory, top, itop, 65536);
        else
            m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE, m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                          m_gs, &m_memory, startPC, top, itop, 65536);
        const uint32_t bits = (m_vu1.state().stoppedByD ? 0x0200u : 0u) | (m_vu1.state().stoppedByT ? 0x0400u : 0u);
        if (deferred)
        {
            ps2x::vif1defer::g_jobVpuBits = bits;
            ps2x::vif1defer::g_jobVpuSet = true;
        }
        else
            cpu->vu0_vpu_stat = (cpu->vu0_vpu_stat & ~0x0600u) | bits;
    };
    m_memory.setVu1MscalCallback([runVu1](uint32_t pc, uint32_t top, uint32_t itop) { runVu1(pc, top, itop, false); });
    m_memory.setVu1MscntCallback([runVu1](uint32_t top, uint32_t itop) { runVu1(0, top, itop, true); });
    ps2x::vif1defer::g_hooks.memory = &m_memory;
    ps2x::vif1defer::g_hooks.user = this;
    ps2x::vif1defer::g_hooks.captureFbrst = [](PS2Runtime *runtime, ps2x::vif1defer::StatusOwner &owner) {
        const auto *thread = runtime->eeScheduler().currentThread();
        if (!thread)
            return runtime->m_cpuContext.vu0_fbrst;
        owner.threadId = thread->id;
        if (!thread->invocations.empty())
            owner.invocation = thread->invocations.back().sequence;
        return thread->activeContext().vu0_fbrst;
    };
    ps2x::vif1defer::g_hooks.vpuStatSettled = [](PS2Runtime *runtime, uint32_t fbrst) {
        // VU1 reports only D and T stops (0x0200, 0x0400). With both disabled and none carried over, every run
        // of the job reports zero, which the issuing context already holds.
        const auto *thread = runtime->eeScheduler().currentThread();
        const R5900Context &issuer = thread ? thread->activeContext() : runtime->m_cpuContext;
        return (fbrst & 0x0C00u) == 0u && !runtime->m_vu1.stopPending() && (issuer.vu0_vpu_stat & 0x0600u) == 0u;
    };
    ps2x::vif1defer::g_hooks.applyVpuStat = [](PS2Runtime *runtime, ps2x::vif1defer::StatusOwner owner, uint32_t dtBits) {
        auto *cpu = &runtime->m_cpuContext;
        if (owner.threadId)
        {
            auto *thread = runtime->eeScheduler().thread(owner.threadId);
            if (!thread || thread->status == EeThreadStatus::Dormant)
                throw std::logic_error("VIF1 thread released before retirement");
            cpu = &thread->context;
            if (owner.invocation)
            {
                // Synchronous nesting fences before pushing another frame.
                if (thread->invocations.empty() || thread->invocations.back().sequence != owner.invocation)
                    throw std::logic_error("VIF1 invocation released before retirement");
                cpu = &thread->invocations.back().context;
            }
        }
        cpu->vu0_vpu_stat = (cpu->vu0_vpu_stat & ~0x0600u) | dtBits;
    };
    resetIop();
    m_vu0.reset();
    m_vu1.reset();
    ps2x::PictureRecorder::install(m_memory, m_vu1);

    // Benchmark / check mode: PS2X_VU1_REPLAY=<capture file> replays recorded VU1 runs (runtime/ps2_vu1_capture.h)
    // instead of starting the game, prints the result and the time, and exits with 0 only if every run matched.
    // PS2X_VU1_REPLAY_MODE selects the execution path (0 = reference interpreter), PS2X_VU1_REPLAY_REPEAT the
    // number of passes (default 3; the fastest is reported).
    if (const char *replayPath = std::getenv("PS2X_VU1_REPLAY"); replayPath && *replayPath)
    {
        const char *modeText = std::getenv("PS2X_VU1_REPLAY_MODE");
        const char *repeatText = std::getenv("PS2X_VU1_REPLAY_REPEAT");
        const unsigned mode = modeText ? static_cast<unsigned>(std::strtoul(modeText, nullptr, 10)) : 0u;
        const unsigned repeat = repeatText ? std::max(1u, static_cast<unsigned>(std::strtoul(repeatText, nullptr, 10))) : 3u;
        Vu1ReplayResult result;
        double best = 0.0;
        for (unsigned pass = 0; pass < repeat; ++pass)
        {
            result = vu1ReplayCapture(replayPath, m_gs, mode);
            const double seconds = result.executeSeconds;
            if (pass == 0u || seconds < best)
                best = seconds;
            if (!result.opened || result.mismatches != 0u)
                break;
        }
        std::printf("[vu1-replay] mode=%u opened=%d runs=%llu eagerRuns=%llu programs=%llu cycles=%llu gsBytes=%llu "
                    "mismatches=%llu firstMismatch=%lld what=0x%x bestSeconds=%.4f cyclesPerSecond=%.0f\n",
                    mode, result.opened ? 1 : 0, static_cast<unsigned long long>(result.runs),
                    static_cast<unsigned long long>(result.eagerRuns),
                    static_cast<unsigned long long>(result.programs), static_cast<unsigned long long>(result.cycles),
                    static_cast<unsigned long long>(result.gsBytes), static_cast<unsigned long long>(result.mismatches),
                    result.mismatches ? static_cast<long long>(result.firstMismatch) : -1LL, result.firstMismatchWhat, best,
                    best > 0.0 ? static_cast<double>(result.cycles) / best : 0.0);
        std::fflush(stdout);
        vu1ReportAotCoverage(); // PS2X_VU1_AOT_REPORT=1: where the replayed runs left the kernels
        std::_Exit(result.opened && result.runs != 0u && result.mismatches == 0u ? 0 : 3);
    }

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

namespace
{
    // Host window title as given to initialize(); the run loop appends the measured emulation speed to it.
    std::string s_hostWindowTitle;
}

bool PS2Runtime::initialize(const char *title)
{
    s_hostWindowTitle = title ? title : "";
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        const bool diagnosticHidden = std::getenv("PS2X_DIAGNOSTIC_HIDDEN") != nullptr;
        SetConfigFlags(FLAG_WINDOW_RESIZABLE | (diagnosticHidden ? FLAG_WINDOW_HIDDEN : 0));
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        SetExitKey(KEY_NULL); // Escape is mapped to Circle and must not close the game.
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        startSpu2Playback();
#endif
        SetTargetFPS(60);
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath, const std::string &cdImagePath)
{
    configureIoPathsFromElf(elfPath, cdImagePath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        m_eeScheduler->resetInvocationStacks();
        m_asyncCallbackStackFloor = kAsyncCallbackArenaFloor;
        m_asyncCallbackStackTop = kAsyncCallbackArenaTop;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    resetIop();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath, const std::string &cdImagePath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    // PS2X_MEMCARD_DIR: folder used as the slot-1 memory card (slot 2 is its "mc1" sibling when the
    // leaf is "mc0"). Without it the card sits beside the ELF, which for a disc-dump fixture is one
    // shared place for every launcher and every diagnostic run.
    if (const char *cardDirectory = std::getenv("PS2X_MEMCARD_DIR"); cardDirectory && *cardDirectory)
    {
        paths.mcRoot = normalizeAbsolutePath(std::filesystem::path(cardDirectory));
    }

    if (!cdImagePath.empty())
    {
        paths.cdImage = normalizeAbsolutePath(std::filesystem::path(cdImagePath));
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

namespace
{
    std::unordered_map<uint32_t, PS2Runtime::RecompiledFunction> &nativeFunctions()
    {
        static std::unordered_map<uint32_t, PS2Runtime::RecompiledFunction> functions;
        return functions;
    }

    // ctx->pc holds the called address, as at every entry through the function table.
    void nativeEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        runtime->eeSync();
        nativeFunctions().at(ctx->pc)(rdram, ctx, runtime);
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    // A native function may look at anything, so it is entered through nativeEntry(), which books the cycles that
    // generated code has only counted so far.
    if (func != nullptr)
        nativeFunctions()[address] = func;
    g_ps2RecompiledFunctionTable[slot] = func != nullptr ? &nativeEntry : nullptr;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    const bool found = generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
    if (!found)
        ps2x::health::hit("ee.table_miss", address);
    return found;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

namespace
{
    // PS2X_FN_HITS=<file>: writes each guest address the dispatcher resolves the first time it is seen (calls through
    // dispatchGuestBranch and scheduler thread starts/resumes; direct J tail calls are not seen). One line per
    // address, "0x<address> <table slot>", flushed at once so the list survives a killed process. For the
    // decompilation's list of functions that really run.
    std::atomic<uint8_t> g_fnHitSeen[1u << 21];
    std::mutex g_fnHitMutex;
    FILE *g_fnHitFile = nullptr;

    void noteFunctionHit(uint32_t address, uint32_t slot)
    {
        static const char *path = std::getenv("PS2X_FN_HITS");
        if (path == nullptr || *path == 0 || slot >= (1u << 21))
            return;
        if (g_fnHitSeen[slot].load(std::memory_order_relaxed) != 0)
            return;
        if (g_fnHitSeen[slot].exchange(1, std::memory_order_relaxed) != 0)
            return;
        std::lock_guard<std::mutex> lock(g_fnHitMutex);
        if (g_fnHitFile == nullptr)
            g_fnHitFile = std::fopen(path, "a");
        if (g_fnHitFile != nullptr)
        {
            std::fprintf(g_fnHitFile, "0x%08X %u\n", address, slot);
            std::fflush(g_fnHitFile);
        }
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            noteFunctionHit(address, slot);
            return fn == &nativeEntry ? nativeFunctions().at(address) : fn;
        }
    }

    ps2x::health::hit("ee.lookup_miss", address);
    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    eeSync();
    ps2x::health::hit("ee.missing_target", targetPc);
    const MissingFunctionPolicy policy = std::getenv("PS2X_DIAGNOSTIC_STOP_ON_MISSING")
        ? MissingFunctionPolicy::Stop : missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport || policy == MissingFunctionPolicy::SkipCallDebug)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

namespace
{
    // Temporary diagnostic instrumentation (2026-08-03): logs every guest
    // indirect call (JALR to a runtime-computed target) dispatched through
    // dispatchGuestBranch, since these are invisible to static J/JAL
    // disassembly scans. See docs/restoration_syscall_0x7a.md-adjacent
    // investigation of the PC=0x4391f8 stall for context.
    void logIndirectCallForDiagnostics(uint32_t sourcePc, uint32_t targetPc)
    {
        // Opt-in (PS2X_INDIRECT_CALL_TRACE): the per-call mutex, write and flush cost real time
        // on every indirect call and the file grows by ~2 MB per second of play.
        static const bool s_enabled = std::getenv("PS2X_INDIRECT_CALL_TRACE") != nullptr;
        if (!s_enabled)
            return;
        static std::mutex s_mutex;
        std::lock_guard<std::mutex> lock(s_mutex);
        static std::ofstream s_stream = []()
        {
            std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps";
            std::filesystem::create_directories(dir);
            return std::ofstream(dir / "indirect_call_trace.txt", std::ios::app);
        }();
        if (s_stream.is_open())
        {
            // Flush every line. These traces are most valuable immediately
            // before an abnormal termination, and a buffered tail is silently
            // lost exactly then - which previously made a crashing run look
            // like it had stopped earlier than it really did.
            s_stream << "source=0x" << std::hex << sourcePc
                      << " target=0x" << targetPc << std::dec << std::endl;
        }
    }
}

// Temporary diagnostic instrumentation (2026-08-03): see the declaration
// in ps2_runtime.h and docs/investigation_stall_0x4391f8.md. Logs any
// guest write landing in the watched address range, regardless of how
// the writing instruction computed its address (catches writes an
// indirect-call/J-JAL-based trace would miss).
namespace
{
    // PS2X_WRITE_WATCH=<loHex>:<hiHex> arms the guest write watch before any guest code runs.
    bool s_healthWriteWatch = false;
    const bool s_writeWatchConfigured = []() {
        if (const char *spec = std::getenv("PS2X_WRITE_WATCH"))
        {
            unsigned lo = 0u, hi = 0u;
            if (std::sscanf(spec, "%x:%x", &lo, &hi) == 2 && hi > lo)
            {
                ps2SetWriteWatch(lo, hi);
                return true;
            }
        }
        return false;
    }();
}

void logGuestWriteForDiagnostics(uint32_t guestAddr,
                                 uint32_t size,
                                 uint64_t valueLo,
                                 uint64_t valueHi,
                                 const char *op,
                                 uint32_t pc)
{
    if (s_healthWriteWatch)
    {
        ps2x::health::hit("memory.code_write", guestAddr);
        return;
    }
    static std::mutex s_mutex;
    std::lock_guard<std::mutex> lock(s_mutex);
    static std::ofstream s_stream = []()
    {
        std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps";
        std::filesystem::create_directories(dir);
        return std::ofstream(dir / "memory_write_trace.txt", std::ios::app);
    }();
    if (s_stream.is_open())
    {
        s_stream << "pc=0x" << std::hex << pc
                  << " op=" << op
                  << " addr=0x" << guestAddr
                  << " size=" << std::dec << size
                  << " lo=0x" << std::hex << valueLo
                  << " hi=0x" << valueHi << std::dec << "\n";
        s_stream.flush();
    }
}

namespace
{
    // Counts control transfers that leave a generated function WITHOUT it having returned:
    // checkpoint yields (the host stack unwinds to the scheduler, to be resumed at ctx->pc)
    // and tail jumps. dispatchGuestBranch uses it to tell such an unwind apart from a callee
    // that finished without touching ctx->pc. Without it, a yield whose resume pc equals the
    // callee's own entry - a recursive call to itself, or a loop whose head is the function's
    // first instruction - was mistaken for a completed call: the caller carried on with the
    // callee's frame still allocated and its saved registers not restored (AE3: FUN_003b9310
    // recursing through 0x3B9088 while the timer interrupt was pending).
    // (PS2Runtime::m_guestTransferEpoch)
    // Guest call depth (PS2Runtime::m_branchDepth) maps 1:1 onto host stack depth, because a call is a nested C++ call.
    constexpr uint32_t kBranchDepthWarn = 2048u;
    constexpr uint32_t kBranchDepthAbort = 8192u;

    struct BranchDepthGuard
    {
        uint32_t &depth;
        explicit BranchDepthGuard(uint32_t &value) : depth(value) { ++depth; }
        ~BranchDepthGuard() { --depth; }
    };

    // Whether one of the dispatcher's diagnostics is switched on. Read once, at the first transfer.
    enum class DispatchMode : uint32_t { Unknown, Plain, Diagnostics };
    DispatchMode g_dispatchMode = DispatchMode::Unknown;
    DispatchMode readDispatchMode()
    {
        for (const char *name : {"PS2X_FNCHECK", "PS2X_FN_HITS", "PS2X_INDIRECT_CALL_TRACE", "PS2X_AE3_CALLDUMP",
                                 "PS2X_AE3_CALLDUMP_RANGE", "PS2X_AE3_FNSET", "PS2X_BRANCH_STACK_PROBE", "PS2X_BRANCH_TRACE_MIN",
                                 "PS2X_BRANCH_TRACE_MAX", "PS2X_BRANCH_STOP_SOURCE", "PS2X_BRANCH_STOP_ZERO_A1_OFFSET",
                                 "PS2X_BRANCH_WATCH_ADDR", "PS2X_BRANCH_TRACE_DATA"})
            if (std::getenv(name) != nullptr)
                return DispatchMode::Diagnostics;
        return DispatchMode::Plain;
    }

    struct BranchDiagnostics
    {
        static uint32_t address(const char *name)
        {
            const char *value = std::getenv(name);
            return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
        }

        const bool stackProbe = std::getenv("PS2X_BRANCH_STACK_PROBE") != nullptr;
        const uint32_t traceMin = address("PS2X_BRANCH_TRACE_MIN");
        const uint32_t traceMax = address("PS2X_BRANCH_TRACE_MAX");
        const uint32_t stopSource = address("PS2X_BRANCH_STOP_SOURCE");
        const int stopZeroA1Offset = []() {
            const char *value = std::getenv("PS2X_BRANCH_STOP_ZERO_A1_OFFSET");
            return value ? static_cast<int>(std::strtol(value, nullptr, 0)) : -1;
        }();
        const uint32_t watch = address("PS2X_BRANCH_WATCH_ADDR");
        const bool traceData = std::getenv("PS2X_BRANCH_TRACE_DATA") != nullptr;
    };
}

// Functional-equivalence recorder (for the decomp's checker, ae3-decomp tools/fncheck). Off by default.
//   PS2X_FNCHECK=<file>      lines "hex_start hex_end" ([start, end) of each guest function to record)
//   PS2X_FNCHECK_DIR=<dir>   output folder (default fncheck/ under the working folder)
//   PS2X_FNCHECK_MAX=<n>     completed captures per function and session (default 3)
//   PS2X_FNCHECK_AT=<list>   record these calls of each function, counted from 1, for example "1,20,400" (default: the
//                            first ones); a dropped capture is made up for by the next call
//   PS2X_FNCHECK_EVENTS=<n>  give up on a function whose call makes more calls than this (default 4096)
// A capture starts when a listed function is entered through dispatchGuestBranch (JAL/JALR, or a dispatched jump)
// or started by the EE scheduler at its first instruction. It stores the entry context and the whole 32 MB of RAM
// (content-addressed 4 KB pages in pages.bin/pages.idx), then every outbound call/jump the function makes while
// its own body runs (target, context at the call, context after the callee returned and the bytes the callee
// changed), and finally the context at the return and the bytes changed relative to the entry. Direct J tail calls
// are plain host calls in the generated code, so the code they reach counts as part of the body. A capture is
// dropped if another guest context (thread or interrupt handler) is dispatched while the body itself is running,
// or after 30 s. It only reads guest state; all of its work happens under one mutex.
// Format 2 adds to each context the VU0 registers ("vf": 32 x 128 bits, "vi", "acc", "q", "r", "clip") and to the
// capture the scratchpad at the entry ("spr": 4 page hashes); changes of the scratchpad stand in the same lists as
// those of RAM, at 0x70000000 and up.
namespace
{
    namespace fncheck
    {
        constexpr uint32_t kPage = 4096u;
        constexpr uint32_t kPages = PS2_RAM_SIZE / kPage;
        constexpr size_t kMaxStack = 4u;

        struct CtxRec
        {
            uint64_t gpr[32][2];
            uint64_t hi, lo, hi1, lo1;
            uint32_t sa, pc, fcr31, facc;
            uint32_t f[32];
            uint32_t vf[32][4], acc[4], r[4];
            uint16_t vi[16];
            uint32_t q, clip;
        };

        using Mem = std::shared_ptr<std::vector<uint8_t>>;

        struct Event
        {
            const char *kind = "call";
            uint32_t source = 0, target = 0, retPc = 0, retSp = 0;
            CtxRec at{};
            bool returned = false;
            CtxRec ret{};
            std::string delta;
        };

        struct Capture
        {
            uint32_t start = 0, end = 0, ra0 = 0, sp0 = 0;
            CtxRec entry{};
            Mem entryMem, entrySpr;
            bool inCallee = false;
            uint32_t retPc = 0, retSp = 0;
            Mem preCall, preCallSpr;
            std::vector<Event> events;
            std::chrono::steady_clock::time_point began;
            const char *how = "call";
        };

        struct State
        {
            bool enabled = false;
            std::string dir;
            uint32_t maxPerFn = 3u, maxEvents = 4096u;
            std::vector<uint32_t> at;                       // calls to record (PS2X_FNCHECK_AT), ascending
            std::unordered_map<uint32_t, uint32_t> ranges; // start -> end
            std::vector<uint8_t> startBits;                 // one bit per word address in RAM
            std::unordered_map<uint32_t, uint32_t> written, attempts, calls;
            std::unordered_map<R5900Context *, std::vector<Capture>> stacks;
            std::unordered_map<std::string, uint64_t> pageIndex; // hash hex -> offset in pages.bin
            FILE *pagesBin = nullptr, *pagesIdx = nullptr, *log = nullptr;
            uint64_t pagesBinSize = 0;
            std::string session;
            std::mutex mutex;
            std::atomic<int> active{0};
        };

        State &state()
        {
            static State *s = []() {
                State *st = new State();
                const char *list = std::getenv("PS2X_FNCHECK");
                if (list == nullptr || *list == 0)
                    return st;
                std::ifstream in(list);
                if (!in)
                {
                    std::fprintf(stderr, "[fncheck] cannot read %s\n", list);
                    return st;
                }
                st->startBits.assign(PS2_RAM_SIZE / 32u, 0u);
                std::string line;
                while (std::getline(in, line))
                {
                    unsigned a = 0, b = 0;
                    if (std::sscanf(line.c_str(), "%x %x", &a, &b) == 2 && b > a && a < PS2_RAM_SIZE)
                    {
                        st->ranges[a] = b;
                        st->startBits[(a >> 2) >> 3] |= uint8_t(1u << ((a >> 2) & 7u));
                    }
                }
                const char *dir = std::getenv("PS2X_FNCHECK_DIR");
                st->dir = (dir && *dir) ? dir : "fncheck";
                if (const char *m = std::getenv("PS2X_FNCHECK_MAX"))
                    st->maxPerFn = static_cast<uint32_t>(std::strtoul(m, nullptr, 0));
                if (const char *m = std::getenv("PS2X_FNCHECK_EVENTS"))
                    st->maxEvents = static_cast<uint32_t>(std::strtoul(m, nullptr, 0));
                if (const char *at = std::getenv("PS2X_FNCHECK_AT"))
                {
                    char *end = nullptr;
                    for (const char *q = at; *q; q = *end ? end + 1 : end)
                    {
                        const unsigned long v = std::strtoul(q, &end, 10);
                        if (end == q)
                            break;
                        st->at.push_back(static_cast<uint32_t>(v));
                    }
                    std::sort(st->at.begin(), st->at.end());
                    if (!st->at.empty())
                        st->maxPerFn = static_cast<uint32_t>(st->at.size());
                }
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(st->dir) / "captures", ec);
                const std::string idxPath = st->dir + "/pages.idx", binPath = st->dir + "/pages.bin";
                if (FILE *f = std::fopen(idxPath.c_str(), "r"))
                {
                    char hash[64];
                    unsigned long long off = 0;
                    while (std::fscanf(f, "%63s %llx", hash, &off) == 2)
                        st->pageIndex[hash] = off;
                    std::fclose(f);
                }
                st->pagesBin = std::fopen(binPath.c_str(), "ab");
                st->pagesIdx = std::fopen(idxPath.c_str(), "a");
                st->log = std::fopen((st->dir + "/fncheck_log.txt").c_str(), "a");
                if (st->pagesBin)
                {
                    std::fseek(st->pagesBin, 0, SEEK_END);
                    st->pagesBinSize = static_cast<uint64_t>(std::ftell(st->pagesBin));
                }
                char sid[32];
                std::snprintf(sid, sizeof(sid), "%llx",
                              static_cast<unsigned long long>(std::chrono::system_clock::now().time_since_epoch().count() / 10000000ll));
                st->session = sid;
                st->enabled = st->pagesBin && st->pagesIdx && !st->ranges.empty();
                std::fprintf(stderr, "[fncheck] %s: %zu functions, dir=%s, max=%u, session=%s\n",
                             st->enabled ? "enabled" : "FAILED to start", st->ranges.size(), st->dir.c_str(),
                             st->maxPerFn, sid);
                if (st->log)
                {
                    std::fprintf(st->log, "session %s: %zu functions\n", sid, st->ranges.size());
                    std::fflush(st->log);
                }
                return st;
            }();
            return *s;
        }

        inline bool isStart(const State &st, uint32_t a)
        {
            return a < PS2_RAM_SIZE && (a & 3u) == 0u && (st.startBits[(a >> 2) >> 3] >> ((a >> 2) & 7u)) & 1u;
        }

        void note(State &st, const char *what, const Capture &c)
        {
            if (!st.log)
                return;
            std::fprintf(st.log, "%s fn=0x%08X ra=0x%08X sp=0x%08X events=%zu\n", what, c.start, c.ra0, c.sp0, c.events.size());
            std::fflush(st.log);
        }

        CtxRec record(const R5900Context *ctx)
        {
            CtxRec r{};
            for (int i = 0; i < 32; ++i)
            {
                uint64_t q[2];
                std::memcpy(q, &ctx->r[i], 16);
                r.gpr[i][0] = q[0];
                r.gpr[i][1] = q[1];
            }
            r.hi = ctx->hi;
            r.lo = ctx->lo;
            r.hi1 = ctx->hi1;
            r.lo1 = ctx->lo1;
            r.sa = ctx->sa;
            r.pc = ctx->pc;
            r.fcr31 = ctx->fcr31;
            std::memcpy(&r.facc, &ctx->f_acc, 4);
            std::memcpy(r.f, ctx->f, sizeof(r.f));
            std::memcpy(r.vf, ctx->vu0_vf, sizeof(r.vf));
            std::memcpy(r.acc, &ctx->vu0_acc, sizeof(r.acc));
            std::memcpy(r.r, &ctx->vu0_r, sizeof(r.r));
            std::memcpy(r.vi, ctx->vi, sizeof(r.vi));
            std::memcpy(&r.q, &ctx->vu0_q, 4);
            r.clip = ctx->vu0_clip_flags;
            return r;
        }

        Mem snapshot(const uint8_t *rdram)
        {
            auto m = std::make_shared<std::vector<uint8_t>>(rdram, rdram + PS2_RAM_SIZE);
            return m;
        }

        Mem snapshotSpr()
        {
            const uint8_t *spr = ps2GetScratchpadHostPtr();
            return spr ? std::make_shared<std::vector<uint8_t>>(spr, spr + PS2_SCRATCHPAD_SIZE)
                       : std::make_shared<std::vector<uint8_t>>(PS2_SCRATCHPAD_SIZE, uint8_t(0));
        }

        void appendCtx(std::string &out, const CtxRec &r)
        {
            char buf[96];
            out += "{\"pc\":";
            out += std::to_string(r.pc);
            out += ",\"gpr\":[";
            for (int i = 0; i < 32; ++i)
            {
                std::snprintf(buf, sizeof(buf), "%s\"%016llx%016llx\"", i ? "," : "",
                              static_cast<unsigned long long>(r.gpr[i][1]), static_cast<unsigned long long>(r.gpr[i][0]));
                out += buf;
            }
            std::snprintf(buf, sizeof(buf), "],\"hi\":\"%016llx\",\"lo\":\"%016llx\",", static_cast<unsigned long long>(r.hi),
                          static_cast<unsigned long long>(r.lo));
            out += buf;
            std::snprintf(buf, sizeof(buf), "\"hi1\":\"%016llx\",\"lo1\":\"%016llx\",", static_cast<unsigned long long>(r.hi1),
                          static_cast<unsigned long long>(r.lo1));
            out += buf;
            std::snprintf(buf, sizeof(buf), "\"sa\":%u,\"fcr31\":%u,\"facc\":%u,\"fpr\":[", r.sa, r.fcr31, r.facc);
            out += buf;
            for (int i = 0; i < 32; ++i)
            {
                std::snprintf(buf, sizeof(buf), "%s%u", i ? "," : "", r.f[i]);
                out += buf;
            }
            auto vec = [&](const uint32_t (&v)[4]) {
                std::snprintf(buf, sizeof(buf), "\"%08x%08x%08x%08x\"", v[3], v[2], v[1], v[0]);
                out += buf;
            };
            out += "],\"vf\":[";
            for (int i = 0; i < 32; ++i)
            {
                if (i)
                    out += ",";
                vec(r.vf[i]);
            }
            out += "],\"acc\":";
            vec(r.acc);
            out += ",\"r\":";
            vec(r.r);
            std::snprintf(buf, sizeof(buf), ",\"q\":%u,\"clip\":%u,\"vi\":[", r.q, r.clip);
            out += buf;
            for (int i = 0; i < 16; ++i)
            {
                std::snprintf(buf, sizeof(buf), "%s%u", i ? "," : "", unsigned(r.vi[i]));
                out += buf;
            }
            out += "]}";
        }

        // Changed byte ranges between two RAM images, as a JSON list of [address, "hex bytes"]. Ranges closer than
        // 16 bytes are merged (the bytes in between are unchanged and written as they are).
        void diffInto(std::string &out, bool &first, const uint8_t *before, const uint8_t *after, uint32_t size,
                      uint32_t base, size_t &bytes)
        {
            uint32_t i = 0;
            static const char *hex = "0123456789abcdef";
            while (i < size)
            {
                if ((i & 63u) == 0u && std::memcmp(before + i, after + i, 64) == 0)
                {
                    i += 64;
                    continue;
                }
                if (before[i] == after[i])
                {
                    ++i;
                    continue;
                }
                const uint32_t s = i;
                uint32_t e = s + 1, lastDiff = s;
                while (e < size && e - lastDiff <= 16u)
                {
                    if (before[e] != after[e])
                        lastDiff = e;
                    ++e;
                }
                e = lastDiff + 1;
                out += first ? "[" : ",[";
                first = false;
                out += std::to_string(base + s);
                out += ",\"";
                for (uint32_t k = s; k < e; ++k)
                {
                    out += hex[after[k] >> 4];
                    out += hex[after[k] & 15];
                }
                out += "\"]";
                bytes += e - s;
                i = e;
            }
        }

        std::string diff(const uint8_t *before, const uint8_t *after, const Mem &sprBefore, size_t &bytes)
        {
            std::string out = "[";
            bytes = 0;
            bool first = true;
            diffInto(out, first, before, after, PS2_RAM_SIZE, 0u, bytes);
            const Mem now = snapshotSpr();
            if (sprBefore)
                diffInto(out, first, sprBefore->data(), now->data(), PS2_SCRATCHPAD_SIZE, PS2_SCRATCHPAD_BASE, bytes);
            out += "]";
            return out;
        }

        std::string hashBlock(const uint8_t *p)
        {
            uint64_t h1 = 0x9E3779B97F4A7C15ull, h2 = 0xC2B2AE3D27D4EB4Full;
            for (uint32_t i = 0; i < kPage; i += 8)
            {
                uint64_t w;
                std::memcpy(&w, p + i, 8);
                h1 ^= w * 0x87C37B91114253D5ull;
                h1 = ((h1 << 31) | (h1 >> 33)) * 0x4CF5AD432745937Full;
                h2 += w ^ 0x52DCE729DA3ED7B5ull;
                h2 = ((h2 << 27) | (h2 >> 37)) * 0xFF51AFD7ED558CCDull + h1;
            }
            auto fmix = [](uint64_t k) {
                k ^= k >> 33;
                k *= 0xFF51AFD7ED558CCDull;
                k ^= k >> 33;
                k *= 0xC4CEB9FE1A85EC53ull;
                k ^= k >> 33;
                return k;
            };
            h1 = fmix(h1 + h2);
            h2 = fmix(h2 + h1);
            char buf[40];
            std::snprintf(buf, sizeof(buf), "%016llx%016llx", static_cast<unsigned long long>(h1), static_cast<unsigned long long>(h2));
            return buf;
        }

        std::string storeBlock(State &st, const uint8_t *p)
        {
            std::string h = hashBlock(p);
            if (st.pageIndex.find(h) == st.pageIndex.end())
            {
                std::fwrite(p, 1, kPage, st.pagesBin);
                std::fprintf(st.pagesIdx, "%s %llx\n", h.c_str(), static_cast<unsigned long long>(st.pagesBinSize));
                st.pageIndex[h] = st.pagesBinSize;
                st.pagesBinSize += kPage;
            }
            return h;
        }

        void finalize(State &st, Capture &c, const uint8_t *rdram, R5900Context *ctx)
        {
            // Page list: 8192 page hashes, stored as 32 blocks of 256 raw 16-byte hashes in the same page store.
            std::vector<uint8_t> list(kPages * 16u);
            for (uint32_t p = 0; p < kPages; ++p)
            {
                const std::string h = storeBlock(st, c.entryMem->data() + size_t(p) * kPage);
                for (int k = 0; k < 16; ++k)
                    list[size_t(p) * 16u + k] = static_cast<uint8_t>(std::stoul(h.substr(size_t(k) * 2u, 2), nullptr, 16));
            }
            std::string json = "{\"format\":2,\"fn\":";
            json += std::to_string(c.start) + ",\"end\":" + std::to_string(c.end) + ",\"how\":\"" + c.how +
                    "\",\"session\":\"" + st.session + "\",\"ra0\":" + std::to_string(c.ra0) + ",\"sp0\":" + std::to_string(c.sp0) +
                    ",\"pagelist\":[";
            for (uint32_t b = 0; b < kPages * 16u / kPage; ++b)
                json += (b ? ",\"" : "\"") + storeBlock(st, list.data() + size_t(b) * kPage) + "\"";
            json += "],\"spr\":[";
            for (uint32_t b = 0; b < PS2_SCRATCHPAD_SIZE / kPage; ++b)
                json += (b ? ",\"" : "\"") + storeBlock(st, c.entrySpr->data() + size_t(b) * kPage) + "\"";
            json += "],\"call\":" + std::to_string(st.calls[c.start]) + ",\"entry\":";
            appendCtx(json, c.entry);
            json += ",\"events\":[";
            for (size_t i = 0; i < c.events.size(); ++i)
            {
                const Event &e = c.events[i];
                json += i ? ",{" : "{";
                json += std::string("\"kind\":\"") + e.kind + "\",\"source\":" + std::to_string(e.source) +
                        ",\"target\":" + std::to_string(e.target) + ",\"ret_pc\":" + std::to_string(e.retPc) +
                        ",\"ret_sp\":" + std::to_string(e.retSp) + ",\"at\":";
                appendCtx(json, e.at);
                json += ",\"ret\":";
                appendCtx(json, e.ret);
                json += ",\"delta\":" + e.delta + "}";
            }
            json += "],\"final\":";
            appendCtx(json, record(ctx));
            size_t bytes = 0;
            json += ",\"final_delta\":" + diff(c.entryMem->data(), rdram, c.entrySpr, bytes) + "}\n";
            std::fflush(st.pagesBin);
            std::fflush(st.pagesIdx);
            const uint32_t n = st.written[c.start]++;
            char name[96];
            std::snprintf(name, sizeof(name), "/captures/%08X_%s_%u.json", c.start, st.session.c_str(), n);
            if (FILE *f = std::fopen((st.dir + name).c_str(), "wb"))
            {
                std::fwrite(json.data(), 1, json.size(), f);
                std::fclose(f);
            }
            note(st, "written", c);
        }

        // Pops finished calls and captures of this context (its pc/sp reached an awaited return point).
        void observeLocked(State &st, const uint8_t *rdram, R5900Context *ctx)
        {
            auto it = st.stacks.find(ctx);
            if (it == st.stacks.end())
                return;
            auto &stack = it->second;
            const uint32_t pc = ctx->pc, sp = GPR_U32(ctx, 29);
            while (!stack.empty())
            {
                Capture &top = stack.back();
                if (top.inCallee)
                {
                    if (pc != top.retPc || sp != top.retSp)
                        break;
                    Event &e = top.events.back();
                    e.returned = true;
                    e.ret = record(ctx);
                    size_t bytes = 0;
                    e.delta = diff(top.preCall->data(), rdram, top.preCallSpr, bytes);
                    top.preCall.reset();
                    top.preCallSpr.reset();
                    top.inCallee = false;
                    continue;
                }
                if (pc != top.ra0 || sp != top.sp0)
                    break;
                finalize(st, top, rdram, ctx);
                stack.pop_back();
                st.active.fetch_sub(1);
            }
            if (stack.empty())
                st.stacks.erase(it);
        }

        void beginLocked(State &st, const uint8_t *rdram, R5900Context *ctx, uint32_t target, const char *how, Mem mem)
        {
            auto range = st.ranges.find(target);
            if (range == st.ranges.end())
                return;
            const uint32_t call = ++st.calls[target];
            if (st.written[target] >= st.maxPerFn || st.attempts[target] >= st.maxPerFn * 20u + 20u ||
                (!st.at.empty() && call < st.at[st.written[target]]))
                return;
            auto &stack = st.stacks[ctx];
            if (stack.size() >= kMaxStack)
                return;
            if (!stack.empty() && !stack.back().inCallee)
                return; // already inside a captured body (a resume at the entry, or a loop back to it)
            ++st.attempts[target];
            Capture c;
            c.start = target;
            c.end = range->second;
            c.ra0 = GPR_U32(ctx, 31);
            c.sp0 = GPR_U32(ctx, 29);
            c.entry = record(ctx);
            c.entry.pc = target;
            c.entryMem = mem ? mem : snapshot(rdram);
            c.entrySpr = snapshotSpr();
            c.began = std::chrono::steady_clock::now();
            c.how = how;
            stack.push_back(std::move(c));
            st.active.fetch_add(1);
        }

        void abortTop(State &st, std::vector<Capture> &stack, const char *why)
        {
            note(st, why, stack.back());
            stack.pop_back();
            st.active.fetch_sub(1);
        }
    }
}

// Called by the EE scheduler before it runs a guest context (beforeRun) and after the generated function returned
// to it normally (!beforeRun).
void ps2FncheckSchedulerObserve(uint8_t *rdram, R5900Context *ctx, bool beforeRun)
{
    using namespace fncheck;
    State &st = state();
    if (!st.enabled)
        return;
    if (st.active.load(std::memory_order_relaxed) == 0 && !(beforeRun && isStart(st, ctx->pc)))
        return;
    std::lock_guard<std::mutex> lock(st.mutex);
    observeLocked(st, rdram, ctx);
    if (!beforeRun)
        return;
    const auto now = std::chrono::steady_clock::now();
    for (auto it = st.stacks.begin(); it != st.stacks.end();)
    {
        auto &stack = it->second;
        while (!stack.empty() && now - stack.back().began > std::chrono::seconds(30))
        {
            st.attempts[stack.back().start] += st.maxPerFn * 10u;
            abortTop(st, stack, "dropped(timeout)");
        }
        if (it->first != ctx && !stack.empty() && !stack.back().inCallee)
            abortTop(st, stack, "dropped(other context ran during the body)");
        if (stack.empty())
            it = st.stacks.erase(it);
        else
            ++it;
    }
    if (isStart(st, ctx->pc))
        beginLocked(st, rdram, ctx, ctx->pc, "scheduler", nullptr);
}

namespace
{
    void fncheckOnBranch(uint8_t *rdram, R5900Context *ctx, uint32_t targetPc, uint32_t sourcePc, uint32_t fallthroughPc,
                         PS2Runtime::GuestBranchKind kind, bool isCall)
    {
        using namespace fncheck;
        State &st = state();
        if (!st.enabled || kind == PS2Runtime::GuestBranchKind::Return)
            return;
        const bool listed = isStart(st, targetPc);
        if (!listed && st.active.load(std::memory_order_relaxed) == 0)
            return;
        std::lock_guard<std::mutex> lock(st.mutex);
        Mem mem;
        auto it = st.stacks.find(ctx);
        if (it != st.stacks.end() && !it->second.empty() && !it->second.back().inCallee)
        {
            Capture &top = it->second.back();
            const bool inside = targetPc >= top.start && targetPc < top.end;
            const bool fromBody = sourcePc >= top.start && sourcePc < top.end;
            if (isCall || (fromBody && !inside))
            {
                Event e;
                e.kind = isCall ? "call" : "jump";
                e.source = sourcePc;
                e.target = targetPc;
                e.retPc = isCall ? fallthroughPc : GPR_U32(ctx, 31);
                e.retSp = GPR_U32(ctx, 29);
                e.at = record(ctx);
                mem = snapshot(rdram);
                top.preCall = mem;
                top.preCallSpr = snapshotSpr();
                top.inCallee = true;
                top.retPc = e.retPc;
                top.retSp = e.retSp;
                top.events.push_back(std::move(e));
                if (top.events.size() > st.maxEvents)
                {
                    st.attempts[top.start] = ~0u; // it would be the same with the next call: never again
                    abortTop(st, it->second, "dropped(too many calls)");
                    if (it->second.empty())
                        st.stacks.erase(it);
                    return;
                }
            }
        }
        if (listed)
            beginLocked(st, rdram, ctx, targetPc, isCall ? "call" : "jump", mem);
    }

    void fncheckAfterCall(uint8_t *rdram, R5900Context *ctx)
    {
        using namespace fncheck;
        State &st = state();
        if (!st.enabled || st.active.load(std::memory_order_relaxed) == 0)
            return;
        std::lock_guard<std::mutex> lock(st.mutex);
        observeLocked(st, rdram, ctx);
    }
}

// The two calls below do what dispatchGuestBranchFull() does for a call when no diagnostic is switched on, in the
// same order. Anything unusual (first call, diagnostics, a missing function, runaway recursion) goes there.
#if defined(_MSC_VER)
__forceinline
#else
__attribute__((always_inline)) inline
#endif
static bool ps2CallGuestPlain(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx, uint32_t targetPc, uint32_t sourcePc,
                              PS2Runtime::GuestBranchKind kind, const char *debugName)
{
    const uint32_t fallthroughPc = sourcePc + 8u;
    const uint32_t offset = targetPc - g_ps2RecompiledFunctionTableBase;
    const uint32_t slot = offset >> 2;
    PS2Runtime::RecompiledFunction targetFn = nullptr;
    if ((offset & 3u) == 0u && slot < g_ps2RecompiledFunctionTableSlotCount &&
        targetPc < g_ps2RecompiledFunctionTableEnd) [[likely]]
        targetFn = g_ps2RecompiledFunctionTable[slot];
    if (g_dispatchMode != DispatchMode::Plain || targetFn == nullptr || runtime.m_branchDepth + 1u >= kBranchDepthWarn) [[unlikely]]
        return runtime.dispatchGuestBranchFull(rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);

    ctx->pc = targetPc;
    // Every inter-function transfer is also a deterministic EE safe point.
    if (runtime.eeCheckpointDue(EeScheduler::kGuestDispatchCycles))
        return false; // eeCheckpointDue has counted the transfer
    pushDispatchPc(targetPc);

    BranchDepthGuard depth(runtime.m_branchDepth);
    const uint64_t transferEpochAtEntry = runtime.m_guestTransferEpoch;
    targetFn(rdram, ctx, &runtime);
    if (runtime.isStopRequested() || ctx->pc == 0u) [[unlikely]]
        return false;
    // A callee that never set ctx->pc (a native stub) has returned, unless something yielded or tail-jumped while it ran.
    if (ctx->pc == targetPc && runtime.m_guestTransferEpoch == transferEpochAtEntry)
        ctx->pc = fallthroughPc;
    return ctx->pc == fallthroughPc;
}

bool PS2Runtime::callGuest(uint8_t *rdram, R5900Context *ctx, uint32_t targetPc, uint32_t sourcePc)
{
    return ps2CallGuestPlain(*this, rdram, ctx, targetPc, sourcePc, GuestBranchKind::DirectCall, "JAL");
}

bool PS2Runtime::callGuestIndirect(uint8_t *rdram, R5900Context *ctx, uint32_t targetPc, uint32_t sourcePc)
{
    return ps2CallGuestPlain(*this, rdram, ctx, targetPc, sourcePc, GuestBranchKind::IndirectCall, "JALR");
}

bool PS2Runtime::dispatchGuestBranchFull(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t targetPc,
                                         uint32_t sourcePc,
                                         uint32_t fallthroughPc,
                                         GuestBranchKind kind,
                                         const char *debugName)
{
    eeSync();
    if (g_dispatchMode == DispatchMode::Unknown)
        g_dispatchMode = readDispatchMode();
    if (kind == GuestBranchKind::IndirectCall)
    {
        logIndirectCallForDiagnostics(sourcePc, targetPc);
    }

    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // PS2X_FNCHECK recorder (see fncheck above); one cached bool when off.
    static const bool s_fncheck = fncheck::state().enabled;
    if (s_fncheck) [[unlikely]]
        fncheckOnBranch(rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, isCall);

    // Diagnostic: PS2X_AE3_CALLDUMP=<hex entry>[,<hex entry>...] prints, for each call of those guest functions,
    // a0..a3, ra, the EE context (one per thread) and the first 48 bytes a0 and a1 point at.
    // PS2X_AE3_CALLDUMP_RANGE=<hex entry>:<lo>:<hi> does the same for one more function, but only for calls whose
    // a0 lies in [lo, hi) (e.g. memcpy into one buffer). Capped at 6000 lines.
    {
        struct CallDump
        {
            std::vector<uint32_t> targets;
            uint32_t rangeTarget = 0u, rangeLo = 0u, rangeHi = 0u;
            CallDump()
            {
                if (const char *e = std::getenv("PS2X_AE3_CALLDUMP"))
                {
                    char *cursor = const_cast<char *>(e);
                    while (*cursor)
                    {
                        char *next = nullptr;
                        const unsigned long value = std::strtoul(cursor, &next, 16);
                        if (next == cursor)
                            break;
                        targets.push_back(static_cast<uint32_t>(value));
                        cursor = *next == ',' ? next + 1 : next;
                    }
                }
                if (const char *e = std::getenv("PS2X_AE3_CALLDUMP_RANGE"))
                {
                    unsigned a = 0, b = 0, c = 0;
                    if (std::sscanf(e, "%x:%x:%x", &a, &b, &c) == 3)
                    {
                        rangeTarget = a;
                        rangeLo = b;
                        rangeHi = c;
                    }
                }
            }
        };
        static const CallDump s_callDump;
        if ((!s_callDump.targets.empty() || s_callDump.rangeTarget != 0u) && isCall) [[unlikely]]
        {
            const auto reg = [&](int index) { return static_cast<uint32_t>(_mm_extract_epi32(ctx->r[index], 0)); };
            bool wanted = std::find(s_callDump.targets.begin(), s_callDump.targets.end(), targetPc) != s_callDump.targets.end();
            if (!wanted && targetPc == s_callDump.rangeTarget)
                wanted = reg(4) >= s_callDump.rangeLo && reg(4) < s_callDump.rangeHi;
            static std::atomic<uint32_t> s_lines{0};
            if (wanted && s_lines.fetch_add(1) < 6000u)
            {
                char text[2][48 * 2 + 1] = {{0}, {0}};
                for (int which = 0; which < 2; ++which)
                {
                    const uint32_t address = reg(4 + which) & 0x1FFFFFFFu;
                    if (address + 48u <= PS2_RAM_SIZE)
                        for (uint32_t i = 0; i < 48u; ++i)
                            std::snprintf(text[which] + 2u * i, 3u, "%02x", rdram[address + i]);
                }
                std::fprintf(stderr, "[calldump] fn=0x%x from=0x%x ctx=%p a0=0x%x a1=0x%x a2=0x%x a3=0x%x ra=0x%x [a0]=%s [a1]=%s\n",
                             targetPc, sourcePc, static_cast<void *>(ctx), reg(4), reg(5), reg(6), reg(7), reg(31), text[0], text[1]);
            }
        }
    }

    // AE3 diagnostic (PS2X_AE3_FNSET=1): every 2 s compare the set of guest functions called in that window with
    // the previous window and list the ones that started (+) and stopped (-). Same output as the probe added to
    // the reference build, for side-by-side comparison.
    {
        static const bool s_fnSet = []() { const char *e = std::getenv("PS2X_AE3_FNSET"); return e && e[0] == '1'; }();
        if (s_fnSet && isCall) [[unlikely]]
        {
            static std::mutex s_fnMutex;
            static std::unordered_map<uint32_t, uint32_t> s_current; // target -> a caller
            static std::unordered_map<uint32_t, uint32_t> s_previous;
            static auto s_last = std::chrono::steady_clock::now();
            static const auto s_start = s_last;
            std::lock_guard<std::mutex> lock(s_fnMutex);
            s_current.emplace(targetPc, sourcePc);
            const auto now = std::chrono::steady_clock::now();
            if (now - s_last >= std::chrono::seconds(2))
            {
                s_last = now;
                const double t = std::chrono::duration<double>(now - s_start).count();
                size_t started = 0, stopped = 0;
                for (const auto &entry : s_current)
                    if (s_previous.find(entry.first) == s_previous.end())
                        ++started;
                for (const auto &entry : s_previous)
                    if (s_current.find(entry.first) == s_current.end())
                        ++stopped;
                if (started != 0 || stopped != 0)
                {
                    std::fprintf(stderr, "[fnset] t=%.0f total=%zu started=%zu stopped=%zu +:", t, s_current.size(),
                                 started, stopped);
                    size_t shown = 0;
                    for (const auto &entry : s_current)
                    {
                        if (s_previous.find(entry.first) != s_previous.end())
                            continue;
                        if (shown++ >= 400)
                            break;
                        std::fprintf(stderr, " %06x<%06x", entry.first, entry.second);
                    }
                    std::fprintf(stderr, "\n[fnset] t=%.0f -:", t);
                    shown = 0;
                    for (const auto &entry : s_previous)
                    {
                        if (s_current.find(entry.first) != s_current.end())
                            continue;
                        if (shown++ >= 400)
                            break;
                        std::fprintf(stderr, " %06x<%06x", entry.first, entry.second);
                    }
                    std::fprintf(stderr, "\n");
                    std::fflush(stderr);
                }
                s_previous.swap(s_current);
                s_current.clear();
            }
        }
    }

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        // A return/jump that yields here is resumed later by the scheduler, which can then only
        // report "source == target". Report a non-code target now, while the real source pc
        // (the jr/j instruction) is still known.
        if (!isCall && !hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }
        ++m_guestTransferEpoch;
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        if (kind != GuestBranchKind::Return)
        {
            ++m_guestTransferEpoch; // tail jump: control does not come back to the caller
        }
        ctx->pc = targetPc;
        return false;
    }

    if (!hasFunction(targetPc))
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    RecompiledFunction targetFn = lookupFunction(targetPc);
    const uint32_t entryPc = ctx->pc;
    const uint32_t entrySp = GPR_U32(ctx, 29);
    static const BranchDiagnostics diag;
    const int stopZeroA1Offset = diag.stopZeroA1Offset;
    bool stopHere = diag.stopSource != 0u && sourcePc == diag.stopSource;
    if (stopHere && stopZeroA1Offset >= 0)
    {
        const uint32_t base = GPR_U32(ctx, 5);
        const uint64_t address = uint64_t(base) + uint32_t(stopZeroA1Offset);
        uint32_t observed = 1u;
        if (stopZeroA1Offset <= 60 && (stopZeroA1Offset % 4) == 0 && rdram &&
            address <= PS2_RAM_SIZE - sizeof(observed))
            std::memcpy(&observed, rdram + address, sizeof(observed));
        stopHere = observed == 0u;
    }
    const bool traceBranch = stopHere || (diag.traceMin != 0u &&
        ((sourcePc >= diag.traceMin && sourcePc <= diag.traceMax) ||
         (targetPc >= diag.traceMin && targetPc <= diag.traceMax)));
    // Opt-in, bounded snapshots at the existing branch trace points. Read
    // guest RAM directly so diagnostics cannot trigger MMIO side effects.
    const auto traceBranchData = [&](const char *phase) {
        std::ostringstream line;
        line << "[branch:data] " << phase << " source=0x" << std::hex << sourcePc
             << " target=0x" << targetPc;
        for (uint32_t reg = 0; reg < 32; ++reg)
            line << " r" << std::dec << reg << "=0x" << std::hex << GPR_U64(ctx, reg);
        line << '\n';
        for (const uint32_t reg : {2u, 4u, 5u, 6u, 7u, 16u, 18u, 19u, 22u})
        {
            const uint32_t guestAddress = GPR_U32(ctx, reg);
            const uint32_t segment = guestAddress & 0xE0000000u;
            if (segment != 0u && segment != 0x20000000u &&
                segment != 0x80000000u && segment != 0xA0000000u)
                continue;
            const uint32_t physical = guestAddress & 0x1FFFFFFFu;
            if (physical > PS2_RAM_SIZE - 64u)
                continue;
            line << "[branch:ram] r" << std::dec << reg << "=0x" << std::hex
                 << guestAddress << " words=";
            for (uint32_t offset = 0; offset < 64; offset += 4)
            {
                uint32_t word = 0;
                std::memcpy(&word, rdram + physical + offset, sizeof(word));
                line << ' ' << word;
            }
            line << '\n';
        }
        std::cerr << line.str();
    };
    const auto observeWatchedWord = [&](const char *phase) {
        const uint32_t address = diag.watch;
        static thread_local bool observed = false;
        static thread_local uint64_t previous = 0;
        if (address > PS2_RAM_SIZE - sizeof(uint64_t))
            return;
        uint64_t current = 0;
        std::memcpy(&current, rdram + address, sizeof(current));
        if (!observed || current != previous) {
            std::cerr << "[branch:watch] " << phase << " source=0x" << std::hex << sourcePc
                      << " target=0x" << targetPc << " address=0x" << address
                      << " value=0x" << previous << "->0x" << current
                      << " sp=0x" << GPR_U32(ctx, 29) << std::dec << std::endl;
            previous = current;
            observed = true;
        }
    };
    if (diag.watch != 0u) [[unlikely]]
        observeWatchedWord("enter");
    if (traceBranch)
        std::cerr << "[branch:enter] source=0x" << std::hex << sourcePc
                  << " target=0x" << targetPc << " ra=0x" << GPR_U32(ctx, 31)
                  << " sp=0x" << entrySp << std::dec << std::endl;
    if (traceBranch && diag.traceData) [[unlikely]]
        traceBranchData("enter");
    if (stopHere)
    {
        std::cerr << "[branch:diagnostic-stop] before source=0x" << std::hex
                  << sourcePc << " target=0x" << targetPc << std::dec << std::endl;
        requestStop();
        return false;
    }

    // Guest call depth maps 1:1 onto host stack depth here, because the target
    // is invoked as a nested C++ call. Runaway guest recursion therefore shows
    // up as a host stack overflow with no usable diagnostic. Track the depth so
    // the cycle is reported and the process stops cleanly instead.
    uint32_t &s_branchDepth = m_branchDepth;
    BranchDepthGuard branchDepthGuard(s_branchDepth);
    if (s_branchDepth >= kBranchDepthWarn)
    {
        static std::atomic<uint32_t> s_depthLogCount{0u};
        const uint32_t n = s_depthLogCount.fetch_add(1u, std::memory_order_relaxed);
        if (n < 64u)
        {
            std::cerr << "[GuestBranch:depth] depth=" << s_branchDepth
                      << " source=0x" << std::hex << sourcePc
                      << " target=0x" << targetPc << std::dec
                      << " kind=" << static_cast<int>(kind)
                      << " (" << (debugName ? debugName : "?") << ")" << std::endl;
        }
        if (s_branchDepth >= kBranchDepthAbort)
        {
            std::cerr << "[GuestBranch:depth] aborting dispatch at depth "
                      << s_branchDepth << " to avoid host stack overflow"
                      << std::endl;
            ctx->pc = 0u;
            return false;
        }
    }

    const uint64_t transferEpochAtEntry = m_guestTransferEpoch;
    eeSync(); // lookupFunction() names a native function itself, not its nativeEntry()
    targetFn(rdram, ctx, this);
    if (diag.watch != 0u) [[unlikely]]
        observeWatchedWord("leave");
    if (traceBranch && diag.traceData) [[unlikely]]
        traceBranchData("leave");

    if (traceBranch || (diag.stackProbe && isCall && ctx->pc == fallthroughPc &&
                       GPR_U32(ctx, 29) != entrySp))
        std::cerr << "[branch:leave] source=0x" << std::hex << sourcePc
                  << " target=0x" << targetPc << " pc=0x" << ctx->pc
                  << " ra=0x" << GPR_U32(ctx, 31) << " sp=0x" << entrySp
                  << "->0x" << GPR_U32(ctx, 29) << std::dec << std::endl;

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    // A callee that never set ctx->pc (a native stub) has returned. That only holds when
    // nothing yielded or tail-jumped while it ran: otherwise ctx->pc == entryPc means "resume
    // at this function's entry" and the unwind must continue.
    if (ctx->pc == entryPc && m_guestTransferEpoch == transferEpochAtEntry)
    {
        ctx->pc = fallthroughPc;
    }

    if (s_fncheck) [[unlikely]]
        fncheckAfterCall(rdram, ctx);

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    eeSync();
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    eeSync();
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        // This reset replaces the entire status, including VU1 D/T.
        ps2x::vif1defer::flush(m_memory);
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

uint32_t PS2Runtime::readVpuStat(const R5900Context *ctx)
{
    eeSync();
    ps2x::vif1defer::flushForVpuStat(m_memory);
    return ctx->vu0_vpu_stat;
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    eeSync();
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    // The stacks for guest interrupt / callback handlers live in kernel RAM (kAsyncCallbackArenaFloor ..
    // kAsyncCallbackArenaTop, below the game image), as the console kernel's own stacks do. They used to be
    // carved out of the game's memory: first at the very top of RAM (overwriting the root thread's frames),
    // then just below the root stack declared by SetupThread - which is where AE3 keeps its 2 MiB disc
    // streaming buffer ([0x1DA0000, 0x1FA0000)), so handler frames corrupted files streaming through it.

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    eeSync();
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
    if (ps2x::ipu::raisedInterrupts() != 0u)
        eeScheduler().ipuInterruptRaised();
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    eeSync();
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    eeSync();
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    eeSync();
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    eeSync();
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    eeSync();
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    eeSync();
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

// The complete paths behind READ8..WRITE128 of ps2_runtime_macros.h.
#define PS2_SLOW_READ(width, type)                                                                                     \
    type ps2SlowRead##width(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr)                      \
    {                                                                                                                  \
        return PS2Runtime::isSpecialAddress(addr) ? runtime->Load##width(rdram, ctx, addr) : Ps2FastRead##width(rdram, addr); \
    }
PS2_SLOW_READ(8, uint8_t)
PS2_SLOW_READ(16, uint16_t)
PS2_SLOW_READ(32, uint32_t)
PS2_SLOW_READ(64, uint64_t)
PS2_SLOW_READ(128, __m128i)
#undef PS2_SLOW_READ

#define PS2_SLOW_WRITE(width, type)                                                                                    \
    void ps2SlowWrite##width(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, type value)         \
    {                                                                                                                  \
        if (PS2Runtime::isSpecialAddress(addr))                                                                        \
        {                                                                                                              \
            runtime->Store##width(rdram, ctx, addr, value);                                                            \
            return;                                                                                                    \
        }                                                                                                              \
        uint64_t parts[2] = {};                                                                                        \
        std::memcpy(parts, &value, sizeof(value));                                                                     \
        ps2TraceGuestWrite(rdram, addr, sizeof(value), parts[0], parts[1], "WRITE" #width, ctx);                       \
        Ps2FastWrite##width(rdram, addr, value);                                                                       \
    }
PS2_SLOW_WRITE(8, uint8_t)
PS2_SLOW_WRITE(16, uint16_t)
PS2_SLOW_WRITE(32, uint32_t)
PS2_SLOW_WRITE(64, uint64_t)
PS2_SLOW_WRITE(128, __m128i)
#undef PS2_SLOW_WRITE

namespace
{
    // The scratchpad is plain memory, all 16 KB of it (PS2Memory agrees: plainScratchpad). Aligned accesses only: the others
    // report an address error.
    inline uint8_t *ps2DirectScratchpad(uint32_t vaddr, uint32_t alignMask)
    {
        const uint32_t offset = vaddr - PS2_SCRATCHPAD_BASE;
        if (offset >= PS2_SCRATCHPAD_SIZE || (vaddr & alignMask) != 0u)
            return nullptr;
        uint8_t *const base = ps2GetScratchpadHostPtr();
        return base != nullptr ? base + offset : nullptr;
    }
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *const direct = ps2DirectScratchpad(vaddr, 0u))
    {
        uint8_t value;
        std::memcpy(&value, direct, sizeof(value));
        return value;
    }
    eeSync();
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *const direct = ps2DirectScratchpad(vaddr, 1u))
    {
        uint16_t value;
        std::memcpy(&value, direct, sizeof(value));
        return value;
    }
    eeSync();
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    // Waiting for the vertical blank means reading INTC_STAT over and over.
    if (vaddr == 0x1000F000u)
        if (const uint32_t *const stat = m_memory.plainIntcStat())
            return *stat;
    if (const uint8_t *const direct = ps2DirectScratchpad(vaddr, 3u))
    {
        uint32_t value;
        std::memcpy(&value, direct, sizeof(value));
        return value;
    }
    eeSync();
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *const direct = ps2DirectScratchpad(vaddr, 7u))
    {
        uint64_t value;
        std::memcpy(&value, direct, sizeof(value));
        return value;
    }
    eeSync();
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (const uint8_t *const direct = ps2DirectScratchpad(vaddr, 15u))
    {
        __m128i value;
        std::memcpy(&value, direct, sizeof(value));
        return value;
    }
    eeSync();
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    if (uint8_t *const direct = !ps2ScratchpadWatched() ? ps2DirectScratchpad(vaddr, 0u) : nullptr)
    {
        std::memcpy(direct, &value, sizeof(value));
        return;
    }
    eeSync();
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    if (uint8_t *const direct = !ps2ScratchpadWatched() ? ps2DirectScratchpad(vaddr, 1u) : nullptr)
    {
        std::memcpy(direct, &value, sizeof(value));
        return;
    }
    eeSync();
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    if (uint8_t *const direct = !ps2ScratchpadWatched() ? ps2DirectScratchpad(vaddr, 3u) : nullptr)
    {
        std::memcpy(direct, &value, sizeof(value));
        return;
    }
    eeSync();
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    if (uint8_t *const direct = !ps2ScratchpadWatched() ? ps2DirectScratchpad(vaddr, 7u) : nullptr)
    {
        std::memcpy(direct, &value, sizeof(value));
        return;
    }
    eeSync();
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    if (uint8_t *const direct = !ps2ScratchpadWatched() ? ps2DirectScratchpad(vaddr, 15u) : nullptr)
    {
        std::memcpy(direct, &value, sizeof(value));
        return;
    }
    eeSync();
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    eeSync();
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

void PS2Runtime::eeSyncSlow() noexcept
{
    m_eeScheduler->syncQuietCycles();
}

bool PS2Runtime::eeCheckpointSlow(uint32_t cycles) noexcept
{
    if (m_eeScheduler->checkpointDue(cycles))
    {
        ++m_guestTransferEpoch; // the generated function returns to the scheduler to yield
        return true;
    }
    return false;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

uint64_t PS2Runtime::diagnosticVblankLimit()
{
    static const uint64_t limit = []() {
        const char *value = std::getenv("PS2X_DIAGNOSTIC_VBLANKS");
        return value ? static_cast<uint64_t>(std::strtoull(value, nullptr, 10)) : 0ull;
    }();
    return limit;
}

void PS2Runtime::run()
{
    ps2x::health::start();
    // Reuse the generated stores' existing range check. The ELF's executable
    // segment also contains mutable data. Watch only the compiled PC span.
    if (ps2x::health::enabled() && !s_writeWatchConfigured)
    {
        s_healthWriteWatch = true;
        ps2SetWriteWatch(g_ps2RecompiledFunctionTableBase, g_ps2RecompiledFunctionTableEnd);
    }
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    ps2x::ReferenceSession reference;
    resetIop();
#ifdef _WIN32
    ps2x::cards::CardSession cardSession(*m_iopSubsystem);
    cardSession.startConfigured();
#endif
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    m_padBackend.startSession();

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            std::cerr << "[run:guest-return] pc=0x" << std::hex << pc
                      << " nextPc=0x" << m_cpuContext.pc
                      << " ra=0x" << GPR_U32((&m_cpuContext), 31)
                      << " sp=0x" << GPR_U32((&m_cpuContext), 29)
                      << " stop=" << isStopRequested()
                      << " trace=" << formatDispatchHistory() << std::dec << std::endl;
        }
        catch (const std::exception &e)
        {
            // The translator emits these exceptions for unknown opcodes.
            const bool unhandled = std::strncmp(e.what(), "Unhandled ", 10) == 0;
            ps2x::health::hit(unhandled ? "ee.unhandled" : "runtime.exception", m_debugPc.load());
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            ps2x::health::hit("runtime.exception", m_debugPc.load());
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        // A guest exception may bypass the scheduler's normal final fence.
        ps2x::vif1defer::forget(m_memory);
        gameThreadFinished.store(true, std::memory_order_release); });

    // Opt-in bounded probe; ordinary interactive launches have no time limit.
    // Recorded play sessions use the same switch, so the cap is a whole day.
    const uint32_t diagnosticSeconds = []() {
        const char *value = std::getenv("PS2X_DIAGNOSTIC_SECONDS");
        return value ? std::min(86400u, static_cast<uint32_t>(std::strtoul(value, nullptr, 10))) : 0u;
    }();
    const auto diagnosticStart = std::chrono::steady_clock::now();
    uint64_t tick = 0;
    // Speed meter (UI thread, read-only): the EE scheduler raises 60 emulated vblanks per emulated second
    // (GSRegisters::vsyncTick, atomic), so vblanks per wall second / 60 = fraction of real PS2 speed. Display page changes
    // are reported for probes only: AE3 keeps one display buffer, so they do not give the game's frame rate.
    const uint64_t meterStartVblanks = m_memory.gs().vsyncTick.load(std::memory_order_acquire);
    auto meterWindowStart = diagnosticStart;
    uint64_t meterWindowVblanks = meterStartVblanks;
    uint64_t meterFlips = 0;
    uint64_t meterWindowFlips = 0;
    GSHostFrameInfo shown{};
    uint32_t meterLastDispfb = 0;
    uint32_t meterReports = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        if (diagnosticSeconds != 0u &&
            std::chrono::steady_clock::now() - diagnosticStart >= std::chrono::seconds(diagnosticSeconds))
        {
            std::cerr << "[probe:time-limit] seconds=" << diagnosticSeconds << std::endl;
            requestStop();
            break;
        }
        UploadFrame(frameTex, this, shown);
        {
            const uint32_t dispfb = shown.displayFbp;
            if (dispfb != meterLastDispfb)
            {
                meterLastDispfb = dispfb;
                ++meterFlips;
            }
            const auto now = std::chrono::steady_clock::now();
            ps2x::health::poll(now);
            const double windowSeconds = std::chrono::duration<double>(now - meterWindowStart).count();
            if (windowSeconds >= 2.0)
            {
                const uint64_t vblanks = m_memory.gs().vsyncTick.load(std::memory_order_acquire);
                const double vblankHz = static_cast<double>(vblanks - meterWindowVblanks) / windowSeconds;
                const double flipHz = static_cast<double>(meterFlips - meterWindowFlips) / windowSeconds;
                const double realtimePct = vblankHz * (100.0 / 60.0);
                const char *cause = ps2x::slowlog::currentCause();
                const GSVideoOutput video = gsVideoOutput();
                const char *videoName = video == GSVideoOutput::Progressive ? "480p"
                                        : video == GSVideoOutput::Interlaced ? "480i"
                                                                             : "auto";
                char text[260];
                std::snprintf(text, sizeof(text), "%s - %.0f%% of PS2 speed - video %s (F8)%s%s", s_hostWindowTitle.c_str(),
                              realtimePct, videoName, *cause ? " - slowed by " : "", cause);
                SetWindowTitle(text);
                if (diagnosticSeconds != 0u && (++meterReports % 5u) == 0u) // probes: one line per ~10 s
                {
                    const double totalSeconds = std::chrono::duration<double>(now - diagnosticStart).count();
                    std::fprintf(stderr, "[probe:speed] second=%.0f vblanks=%llu window_vblank_hz=%.2f window_realtime_pct=%.1f "
                                         "window_dispfb_changes_hz=%.2f total_realtime_pct=%.1f%c",
                                 totalSeconds, static_cast<unsigned long long>(vblanks - meterStartVblanks), vblankHz,
                                 realtimePct, flipHz,
                                 static_cast<double>(vblanks - meterStartVblanks) / totalSeconds * (100.0 / 60.0), 10);
                }
                meterWindowStart = now;
                meterWindowVblanks = vblanks;
                meterWindowFlips = meterFlips;
            }
        }
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " displayFbp=0x" << shown.displayFbp
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        const uint32_t presentWidth = shown.width;
        const uint32_t presentHeight = shown.height;
        const uint32_t logicalWidth = shown.logicalWidth;

        // Opt-in frame timeline for bounded probes: one PNG every N seconds in
        // the probe's working folder, so a screen change can be dated.
        static const uint32_t frameEverySeconds = []() {
            const char *value = std::getenv("PS2X_DIAGNOSTIC_FRAME_EVERY");
            return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        if (diagnosticSeconds != 0u && frameEverySeconds != 0u)
        {
            static uint32_t nextFrameSecond = frameEverySeconds;
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - diagnosticStart).count();
            if (static_cast<uint64_t>(elapsed) >= nextFrameSecond)
            {
                char name[64];
                std::snprintf(name, sizeof(name), "diagnostic-frame-%03us.png", nextFrameSecond);
                const bool exported = ExportPresentedFrame(frameTex, presentWidth, presentHeight, logicalWidth, name);
                std::cerr << "[probe:frame-timeline] second=" << nextFrameSecond
                          << " exported=" << exported << '\n';
                nextFrameSecond += frameEverySeconds;
            }
        }

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float aspectWidth = static_cast<float>(std::max<uint32_t>(1u, logicalWidth));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        const float scale = std::min(screenWidth / aspectWidth, screenHeight / srcHeight);
        const float dstWidth = aspectWidth * scale;
        const float dstHeight = srcHeight * scale;
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        const Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
        DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        EndDrawing();
        m_padBackend.pollHost();
        // F8 cycles the host presentation lock (auto, 480p, 480i). It never reaches the guest and changes only how a
        // presented field becomes the host picture (see gs_cpu_backend.h).
        if (IsKeyPressed(KEY_F8))
        {
            const GSVideoOutput mode = gsVideoOutput();
            gsSetVideoOutput(mode == GSVideoOutput::Auto          ? GSVideoOutput::Progressive
                             : mode == GSVideoOutput::Progressive ? GSVideoOutput::Interlaced
                                                                  : GSVideoOutput::Auto);
        }

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (diagnosticSeconds != 0u)
    {
        // A guest thread that never reaches a stop check would block the join forever and
        // the probe would learn nothing. Report where it is, then end the process.
        const auto stopDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!gameThreadFinished.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < stopDeadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!gameThreadFinished.load(std::memory_order_acquire))
        {
            for (int sample = 0; sample < 8; ++sample)
            {
                std::cerr << "[probe:hang] sample=" << sample << " pc=0x" << std::hex << m_debugPc.load()
                          << " ra=0x" << m_debugRa.load() << " sp=0x" << m_debugSp.load()
                          << std::dec << '\n';
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            for (const auto &thread : m_eeScheduler->snapshot().threads)
                std::cerr << "[probe:hang-ee-thread] id=" << thread.id << " pc=0x" << std::hex << thread.pc
                          << " ra=0x" << thread.ra << std::dec
                          << " status=" << static_cast<unsigned>(thread.status)
                          << " wait=" << static_cast<unsigned>(thread.waitReason) << '\n';
            std::cerr << "[probe:hang] game thread did not stop; exiting" << std::endl;
            ps2x::health::finish();
            std::_Exit(3);
        }
    }
    if (gameThread.joinable())
    {
        gameThread.join();
    }
#ifdef _WIN32
    if (!cardSession.finish())
        std::cerr << "[SIO2] card checkpoint failed. Preserve the profile for recovery.\n";
#endif
    if (s_healthWriteWatch)
    {
        ps2SetWriteWatch(0xFFFFFFFFu, 0u);
        s_healthWriteWatch = false;
    }
    ps2x::health::finish();
    vu1ReportAotCoverage();

    if (diagnosticSeconds != 0u)
    {
#if !defined(PLATFORM_VITA)
        if (s_spu2Playback.started)
        {
            const auto playback = s_spu2Playback.buffer.stats();
            std::cerr << "[probe:spu2] blocks=" << playback.blocks << " stretched=" << playback.stretched
                      << " underruns=" << playback.underruns << '\n';
        }
#endif
        // Capture only the game texture in the isolated probe's working folder.
        // Never enabled for ordinary launches; this is evidence, not a boot flag.
        if (std::getenv("PS2X_DIAGNOSTIC_FRAME"))
        {
            // A fast guest can reach the limit between two UI polls.
            UploadFrame(frameTex, this, shown);
            const bool exported = ExportPresentedFrame(frameTex, shown.width, shown.height,
                                                       shown.logicalWidth, "diagnostic-frame.png");
            std::cerr << "[probe:frame] exported=" << exported << '\n';
        }
        const auto iop = iopDebugSnapshot();
        const auto ee = m_eeScheduler->snapshot();
        {
            const double totalSeconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - diagnosticStart).count();
            const uint64_t vblanks = m_memory.gs().vsyncTick.load(std::memory_order_acquire) - meterStartVblanks;
            std::fprintf(stderr, "[probe:speed-summary] seconds=%.1f vblanks=%llu realtime_pct=%.2f dispfb_changes=%llu "
                                 "iop_realtime_pct=%.2f%c",
                         totalSeconds, static_cast<unsigned long long>(vblanks),
                         static_cast<double>(vblanks) / totalSeconds * (100.0 / 60.0),
                         static_cast<unsigned long long>(meterFlips),
                         static_cast<double>(iop.emulatorCycles) / (36864000.0 * totalSeconds) * 100.0, 10);
        }
        std::cerr << "[probe:host-guest-heap] base=0x" << std::hex << guestHeapBase()
                  << " end=0x" << guestHeapEnd() << " limit=0x" << guestHeapLimit()
                  << std::dec << '\n';
        // PS2X_DUMP_RAM=<file>: write the whole EE RAM when the run ends (diagnostic).
        if (const char *dumpPath = std::getenv("PS2X_DUMP_RAM"); dumpPath && *dumpPath)
        {
            if (std::FILE *dump = std::fopen(dumpPath, "wb"))
            {
                std::fwrite(m_memory.getRDRAM(), 1, PS2_RAM_SIZE, dump);
                std::fclose(dump);
            }
        }
        // Read-only, post-join evidence for isolated loading-stall probes.
        // These are ordinary RDRAM reads, never device-register accesses.
        if (std::getenv("PS2X_DIAGNOSTIC_FRAME"))
        {
            const auto* ram = m_memory.getRDRAM();
            const auto dumpWords = [&](uint32_t begin, uint32_t end) {
                for (uint32_t address = begin; address < end; address += 4u)
                {
                    uint32_t value = 0u;
                    std::memcpy(&value, ram + address, sizeof(value));
                    std::cerr << "[probe:ram] address=0x" << std::hex << address
                              << " value=0x" << value << std::dec << '\n';
                }
            };
            dumpWords(0x697D60u, 0x697D74u); // Game worker and IRQ counters.
            dumpWords(0x72C620u, 0x72C634u); // Read queue state.
            dumpWords(0x746E40u, 0x746EC0u); // Callback table and invocation counters.
            dumpWords(0x74B280u, 0x74B500u); // All 32 read queue descriptors.
        }
        std::cerr << "[probe:summary] pc=0x" << std::hex << m_debugPc.load()
                  << " ra=0x" << m_debugRa.load() << " sp=0x" << m_debugSp.load() << std::dec
                  << " eeThreads=" << ee.threads.size()
                  << " iopInstructions=" << iop.emulatorInstructions
                  << " iopCycles=" << iop.emulatorCycles
                  << " iopModules=" << iop.emulatorLoadedModules
                  << " iopThreads=" << iop.emulatorThreads
                  << " iopRpcServers=" << iop.emulatorRpcServers
                  << " dma=" << m_memory.dmaStartCount()
                  << " gif=" << m_memory.gifCopyCount()
                  << " gsWrites=" << m_memory.gsWriteCount()
                  << " vifWrites=" << m_memory.vifWriteCount() << std::endl;
        for(const auto& thread:ee.threads)
            std::cerr << "[probe:ee-thread] id=" << thread.id << " pc=0x" << std::hex << thread.pc
                      << " ra=0x" << thread.ra << " entry=0x" << thread.entry << std::dec
                      << " status=" << static_cast<unsigned>(thread.status)
                      << " wait=" << static_cast<unsigned>(thread.waitReason) << " waitId=" << thread.waitId
                      << " invocations=" << thread.invocationDepth << '\n';
        // Game thread has joined: safe to walk live IOP state (never do this from the UI thread).
        for (const auto &line : (m_iopSubsystem ? m_iopSubsystem->debugThreadReport() : std::vector<std::string>{}))
            std::cerr << "[probe:" << line << '\n';
        const auto& vif=m_memory.vif1_regs;
        std::cerr << "[probe:vif1] stat=0x" << std::hex << vif.stat << " mark=0x" << vif.mark
                  << " code=0x" << vif.code << " chcr=0x" << m_memory.readIORegister(0x10009000u)
                  << " madr=0x" << m_memory.readIORegister(0x10009010u)
                  << " qwc=0x" << m_memory.readIORegister(0x10009020u)
                  << " tadr=0x" << m_memory.readIORegister(0x10009030u)
                  << " dstat=0x" << m_memory.readIORegister(0x1000E010u) << std::dec << '\n';
        for (const auto &diagnostic : iop.diagnostics)
            std::cerr << "[probe:iop] " << diagnostic << std::endl;
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}
