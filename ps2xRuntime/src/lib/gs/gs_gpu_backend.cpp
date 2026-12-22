// GSGpuBackend: a GSRasterBackend that rasterizes on the GPU with parallel-gs (Vulkan compute, LGPL-3.0+).
//
// Built ONLY into ps2x_gs_gpu.dll (see ps2xRuntime/gs_gpu/CMakeLists.txt), never into ps2_runtime.lib, so the
// runner gains no link dependency. The runtime loads the DLL when PS2X_GS_BACKEND=gpu (gs_frontend.cpp) and passes a
// factory for its own GSCpuBackend. That helper works on the host copy of local memory for the operations that
// need host-side logic: Present, local->host transfers and VRAM peeks. The CPU backend remains the default.
//
// Data flow:
//  * Submit: the front end hands over fully decoded primitives that still hold raw register fields. They are
//    re-encoded losslessly as GS register writes (only changed state, then RGBAQ/ST|UV/FOG/XYZ2 per vertex).
//    Strips and fans arrive already assembled, so they become independent LINE/TRIANGLE primitives with the same
//    vertex order (and so the same provoking vertex).
//  * LoadClut: called on every TEX0/TEX2 write. With CLD != 0 it forwards TEXCLUT and TEX0 (real CLD), so
//    parallel-gs runs its own CLUT-load / CBP-compare logic. TEX0 for draws is always sent with CLD=0.
//  * Host->local: BITBLTBUF/TRXPOS/TRXREG/TRXDIR, then the data as GIF IMAGE packets (HWREG for 8-byte tails).
//    Local->local goes to the GPU. Local->host: download local memory, then the CPU helper runs the transfer.
//  * The runtime's 4 MiB local-memory buffer is a mirror of the GPU copy. It is refreshed (map_vram_read) only
//    when someone reads it. Presentation refreshes just the display sources.
//    Local->host, ReadVram, SnapshotVram and verification require a full mirror.
//
// Optional: PS2X_GS_GPU_VERIFY=1 also runs a second CPU backend on its own copy of local memory. At every Present
// it compares that copy with the GPU result, logs the bytes that differ, then re-syncs the CPU copy from the GPU.

#include "runtime/gs/gs_gpu_abi.h"
#include "runtime/gs/gs_display_layout.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"

#include "context.hpp"
#include "device.hpp"
#include "gs_interface.hpp"
#include "thread_id.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    using ParallelGS::RegisterAddr;

    constexpr uint32_t kPageBytes = 8192;
    constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
    using DisplayPages = std::bitset<kVramBytes / kPageBytes>;

    // DISPFB and FRAME use page bases. The preferred texture uses a block base
    // and can straddle pages even within a single 64-pixel-wide tile.
    bool addSourcePages(DisplayPages &pages, const GSFrameReg &frame, uint32_t width, uint32_t height,
                        GSDisplay::GSDisplayReadOrigin origin, bool blockBase)
    {
        const bool narrow = frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S;
        if (!narrow && frame.psm != GS_PSM_CT32 && frame.psm != GS_PSM_CT24)
            return false;
        const uint32_t stride = GSDisplay::displayStride(frame);
        if (blockBase && (frame.fbp & 31u))
        {
            // Preferred sources always start at (0,0). One address per 256-byte
            // block suffices, including the last partial block in each direction.
            const auto addr = frame.psm == GS_PSM_CT16S ? GSPSMCT16::addrPSMCT16S :
                              narrow ? GSPSMCT16::addrPSMCT16 : GSPSMCT32::addrPSMCT32;
            for (uint32_t y = 0; y < height; y += 8u)
                for (uint32_t x = 0; x < width; x += narrow ? 16u : 8u)
                    pages.set((addr(frame.fbp, stride, x, y) / kPageBytes) % pages.size());
            return true;
        }
        const uint32_t base = blockBase ? frame.fbp / 32u : frame.fbp;
        const uint32_t rows = narrow ? 64u : 32u;
        for (uint32_t y = origin.y / rows; y <= (origin.y + height - 1u) / rows; ++y)
            for (uint32_t x = origin.x / 64u; x <= (origin.x + width - 1u) / 64u; ++x)
                pages.set((base + y * stride + x) % pages.size());
        return true;
    }

    DisplayPages displayPages(const GSPresentationRequest &request)
    {
        using namespace GSDisplay;
        DisplayPages pages;
        const auto pmode = decodePmode(request.pmode);
        const auto first = decodeDisplayFrame(request.dispfb1);
        const auto second = decodeDisplayFrame(request.dispfb2);
        const bool one = pmode.enableCrt1 && hasDisplaySetup(request.display1, first);
        const bool two = pmode.enableCrt2 && hasDisplaySetup(request.display2, second);
        auto addCircuit = [&](const GSFrameReg &frame, uint64_t dispfb, uint64_t display, bool preferred) {
            uint32_t width, height;
            decodeDisplaySize(display, width, height);
            if (preferred && canUsePreferred(request, frame) &&
                addSourcePages(pages, request.preferredSource, width, height, {}, true))
                return true;
            if (!addSourcePages(pages, frame, width, height, decodeDisplayReadOrigin(dispfb), false))
                return false;
            // The CPU can inspect context frames if page zero scans out black.
            if (frame.fbp == 0u)
                for (const auto &candidate : request.contextFrames)
                    if (!sameSource(candidate, frame))
                        addSourcePages(pages, candidate, width, height, {}, false);
            return true;
        };
        // Match the compositor's dual-circuit attempt and its single-source retry.
        if (one && two && addCircuit(first, request.dispfb1, request.display1, false) &&
            addCircuit(second, request.dispfb2, request.display2, false))
            return pages;
        if (one)
            addCircuit(first, request.dispfb1, request.display1, true);
        else if (two)
            addCircuit(second, request.dispfb2, request.display2, true);
        return pages;
    }

    constexpr uint32_t kNumRegs = 0x64;
    constexpr uint64_t kInvalid = ~0ull; // Never a value written by the encoder (all fields would be out of range).

    uint64_t packTex0(const GSTex0Reg &t, uint32_t cld)
    {
        return (uint64_t(t.tbp0) & 0x3FFFu) | ((uint64_t(t.tbw) & 0x3Fu) << 14) | ((uint64_t(t.psm) & 0x3Fu) << 20) |
               ((uint64_t(t.tw) & 0xFu) << 26) | ((uint64_t(t.th) & 0xFu) << 30) | ((uint64_t(t.tcc) & 1u) << 34) |
               ((uint64_t(t.tfx) & 3u) << 35) | ((uint64_t(t.cbp) & 0x3FFFu) << 37) | ((uint64_t(t.cpsm) & 0xFu) << 51) |
               ((uint64_t(t.csm) & 1u) << 55) | ((uint64_t(t.csa) & 0x1Fu) << 56) | ((uint64_t(cld) & 7u) << 61);
    }
    uint64_t packFrame(const GSFrameReg &f)
    {
        return (uint64_t(f.fbp) & 0x1FFu) | ((uint64_t(f.fbw) & 0x3Fu) << 16) | ((uint64_t(f.psm) & 0x3Fu) << 24) |
               (uint64_t(f.fbmsk) << 32);
    }
    uint64_t packZbuf(const GSZbufReg &z)
    {
        return (uint64_t(z.zbp) & 0x1FFu) | ((uint64_t(z.psm) & 0xFu) << 24) | (uint64_t(z.zmask ? 1u : 0u) << 32);
    }
    uint64_t packScissor(const GSScissorReg &s)
    {
        return (uint64_t(s.x0) & 0x7FFu) | ((uint64_t(s.x1) & 0x7FFu) << 16) | ((uint64_t(s.y0) & 0x7FFu) << 32) |
               ((uint64_t(s.y1) & 0x7FFu) << 48);
    }
    uint64_t packXyoffset(const GSXYOffsetReg &o) { return uint64_t(o.ofx) | (uint64_t(o.ofy) << 32); }
    uint64_t packTexa(const GSTexaReg &t) { return uint64_t(t.ta0) | (uint64_t(t.aem ? 1u : 0u) << 15) | (uint64_t(t.ta1) << 32); }
    uint64_t packTexclut(const GSTexClutReg &t)
    {
        return (uint64_t(t.cbw) & 0x3Fu) | ((uint64_t(t.cou) & 0x3Fu) << 6) | ((uint64_t(t.cov) & 0x3FFu) << 12);
    }
    uint64_t packPrim(const GSPrimReg &p, uint32_t type)
    {
        return uint64_t(type & 7u) | (uint64_t(p.iip) << 3) | (uint64_t(p.tme) << 4) | (uint64_t(p.fge) << 5) |
               (uint64_t(p.abe) << 6) | (uint64_t(p.aa1) << 7) | (uint64_t(p.fst) << 8) | (uint64_t(p.ctxt) << 9) |
               (uint64_t(p.fix) << 10);
    }
    uint64_t packBitbltbuf(const GSBitBltBuf &b)
    {
        return (uint64_t(b.sbp) & 0x3FFFu) | ((uint64_t(b.sbw) & 0x3Fu) << 16) | ((uint64_t(b.spsm) & 0x3Fu) << 24) |
               ((uint64_t(b.dbp) & 0x3FFFu) << 32) | ((uint64_t(b.dbw) & 0x3Fu) << 48) | ((uint64_t(b.dpsm) & 0x3Fu) << 56);
    }
    uint64_t packTrxpos(const GSTrxPos &p)
    {
        return (uint64_t(p.ssax) & 0x7FFu) | ((uint64_t(p.ssay) & 0x7FFu) << 16) | ((uint64_t(p.dsax) & 0x7FFu) << 32) |
               ((uint64_t(p.dsay) & 0x7FFu) << 48) | ((uint64_t(p.dir) & 3u) << 59);
    }
    uint64_t packTrxreg(const GSTrxReg &r) { return (uint64_t(r.rrw) & 0xFFFu) | ((uint64_t(r.rrh) & 0xFFFu) << 32); }

    uint32_t listTypeFor(GSPrimType type)
    {
        switch (type)
        {
        case GS_PRIM_POINT: return 0;
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP: return 1;
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN: return 3;
        case GS_PRIM_SPRITE: return 6;
        default: return 7;
        }
    }

    uint32_t floatBits(float f)
    {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        return u;
    }

    bool envFlag(const char *name)
    {
        const char *v = std::getenv(name);
        return v && v[0] == '1' && v[1] == '\0';
    }

    using CpuHelperFactory = GSRasterBackend *(*)();

    // Granite keys per-thread state by a registered index. The runtime calls the backend from the thread that built
    // it, the game thread and (PS2X_GS_THREAD=1) the GS worker, never concurrently, so they all share index 0.
    inline void ensureGraniteThread()
    {
        static thread_local bool registered = false;
        if (!registered)
        {
            Util::register_thread_index(0);
            registered = true;
        }
    }

    struct VulkanGS
    {
        Vulkan::Context context;
        Vulkan::Device device;
        ParallelGS::GSInterface gs;
    };

    class GSGpuBackend final : public GSRasterBackend
    {
    public:
        GSGpuBackend(std::unique_ptr<VulkanGS> vk, CpuHelperFactory makeCpu)
            : m_vk(std::move(vk)), m_makeCpu(makeCpu)
        {
            m_cpu.reset(m_makeCpu());
            m_verify = envFlag("PS2X_GS_GPU_VERIFY");
            if (envFlag("PS2X_GS_GPU_CLUT_AUDIT"))
            {
                m_audit = std::make_unique<ClutAudit>();
                m_audit->enabled = true;
                std::cerr << "[gs-gpu] palette audit on" << std::endl;
            }
            if (m_verify)
            {
                m_ref.reset(m_makeCpu());
                std::cerr << "[gs-gpu] verify mode: a CPU backend runs alongside and is compared at every Present" << std::endl;
            }
            invalidateCache();
        }

        ~GSGpuBackend() override
        {
            ensureGraniteThread();
            if (m_vk)
                m_vk->device.wait_idle();
        }

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            std::scoped_lock lock(m_mutex, m_mirrorMutex);
            m_vram = vram;
            m_vramSize = std::min<uint32_t>(vramSize, kVramBytes);
            m_cpu->Initialize(vram, vramSize);
            if (m_verify)
            {
                m_refVram.assign(vram, vram + vramSize);
                m_ref->Initialize(m_refVram.data(), vramSize);
            }
            // The host buffer may already hold data (setRasterBackend copies the old backend's memory into it).
            uploadAll();
            gs().reset_context_state();
            invalidateCache();
            m_mirror = Mirror::Full;
        }

        void Reset() override
        {
            std::scoped_lock lock(m_mutex, m_mirrorMutex);
            gs().reset_context_state();
            invalidateCache();
            m_carryLen = 0;
            m_transferDir = 3;
            m_snapshot = {};
            m_cpu->Reset();
            if (m_verify)
                m_ref->Reset();
        }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->Submit(batch);
            const uint32_t listType = listTypeFor(batch.state.prim.type);
            if (listType == 7u)
                return;
            m_mirror = Mirror::Stale;
            ++m_stats.prims;

            const GSDrawState &s = batch.state;
            const GSContext &c = s.context;
            const uint32_t ci = s.prim.ctxt ? 1u : 0u;
            logBoxDraw(batch);
            if (m_audit && s.prim.tme)
            {
                const uint32_t psm = c.tex0.psm;
                const bool paletted = psm == 0x13u || psm == 0x14u || psm == 0x1Bu || psm == 0x24u || psm == 0x2Cu;
                if (paletted)
                {
                    ClutAudit &a = *m_audit;
                    ++a.palettedDraws;
                    const uint32_t cbp = c.tex0.cbp & 0x3FFFu;
                    const char *problem = nullptr;
                    if (a.loadedCbp == 0xFFFFFFFFu)
                    {
                        ++a.neverLoaded;
                        problem = "no palette loaded yet";
                    }
                    else if (a.loadedCbp != cbp || a.loadedCsa != c.tex0.csa || a.loadedCpsm != c.tex0.cpsm)
                    {
                        ++a.otherClut;
                        problem = "loaded palette is a different one";
                    }
                    else if (a.writeSeq[cbp] > a.loadSeq)
                    {
                        ++a.writtenAfterLoad;
                        problem = "palette memory written after the load";
                    }
                    if (problem && a.logged < 40u)
                    {
                        ++a.logged;
                        std::fprintf(stderr, "[gs-gpu:clut] %s: draw ctx=%u psm=0x%x tbp=0x%x cbp=0x%x csa=%u cpsm=%u | loaded cbp=0x%x csa=%u cpsm=%u (seq %llu, write seq %llu, now %llu) xy=%.0f,%.0f\n",
                                     problem, ci + 1u, psm, c.tex0.tbp0, cbp, c.tex0.csa, c.tex0.cpsm, a.loadedCbp,
                                     a.loadedCsa, a.loadedCpsm, static_cast<unsigned long long>(a.loadSeq),
                                     static_cast<unsigned long long>(a.writeSeq[cbp]),
                                     static_cast<unsigned long long>(a.seq), batch.vertices[0].x, batch.vertices[0].y);
                    }
                }
            }
            emit(uint32_t(RegisterAddr::FRAME_1) + ci, packFrame(c.frame));
            emit(uint32_t(RegisterAddr::ZBUF_1) + ci, packZbuf(c.zbuf));
            emit(uint32_t(RegisterAddr::SCISSOR_1) + ci, packScissor(c.scissor));
            emit(uint32_t(RegisterAddr::XYOFFSET_1) + ci, packXyoffset(c.xyoffset));
            emit(uint32_t(RegisterAddr::TEST_1) + ci, c.test);
            emit(uint32_t(RegisterAddr::ALPHA_1) + ci, c.alpha);
            emit(uint32_t(RegisterAddr::FBA_1) + ci, c.fba);
            if (s.prim.tme)
            {
                // TEX1 first: the GS (and parallel-gs) decide on the TEX0 write, with the TEX1 then in force,
                // whether to generate the mipmap table (MTBA). The front end has already applied that rule to
                // miptbp1, so the table is sent again after every TEX0 write to make both agree.
                emit(uint32_t(RegisterAddr::TEX1_1) + ci, c.tex1);
                if (m_cache[uint32_t(RegisterAddr::TEX0_1) + ci] != packTex0(c.tex0, 0u))
                {
                    write(uint32_t(RegisterAddr::TEX0_1) + ci, packTex0(c.tex0, 0u));
                    m_cache[uint32_t(RegisterAddr::MIPTBP1_1) + ci] = kInvalid;
                }
                emit(uint32_t(RegisterAddr::CLAMP_1) + ci, c.clamp);
                emit(uint32_t(RegisterAddr::MIPTBP1_1) + ci, c.miptbp1);
                emit(uint32_t(RegisterAddr::MIPTBP2_1) + ci, c.miptbp2);
                emit(uint32_t(RegisterAddr::TEXA), packTexa(s.texa));
            }
            if (s.prim.fge)
                emit(uint32_t(RegisterAddr::FOGCOL), uint64_t(s.fogR) | (uint64_t(s.fogG) << 8) | (uint64_t(s.fogB) << 16));
            emit(uint32_t(RegisterAddr::PABE), s.pabe ? 1u : 0u);
            emit(uint32_t(RegisterAddr::DIMX), s.dimx);
            emit(uint32_t(RegisterAddr::DTHE), s.dthe);
            emit(uint32_t(RegisterAddr::COLCLAMP), s.colclamp);
            emit(uint32_t(RegisterAddr::SCANMSK), s.scanmsk);
            emit(uint32_t(RegisterAddr::PRIM), packPrim(s.prim, listType));

            for (uint32_t i = 0; i < batch.vertexCount; ++i)
            {
                const GSVertex &v = batch.vertices[i];
                emit(uint32_t(RegisterAddr::RGBAQ), uint64_t(v.r) | (uint64_t(v.g) << 8) | (uint64_t(v.b) << 16) |
                                                        (uint64_t(v.a) << 24) | (uint64_t(floatBits(v.q)) << 32));
                if (s.prim.tme)
                {
                    if (s.prim.fst)
                        emit(uint32_t(RegisterAddr::UV), uint64_t(v.u & 0x3FFFu) | (uint64_t(v.v & 0x3FFFu) << 16));
                    else
                        emit(uint32_t(RegisterAddr::ST), uint64_t(floatBits(v.s)) | (uint64_t(floatBits(v.t)) << 32));
                }
                if (s.prim.fge)
                    emit(uint32_t(RegisterAddr::FOG), uint64_t(v.fog) << 56);
                // x, y are raw 12.4 / 16 and z is the raw integer, so these conversions are exact.
                const uint64_t x = uint64_t(uint32_t(v.x * 16.0f) & 0xFFFFu);
                const uint64_t y = uint64_t(uint32_t(v.y * 16.0f) & 0xFFFFu);
                const uint64_t z = uint64_t(uint32_t(v.z));
                write(uint32_t(RegisterAddr::XYZ2), x | (y << 16) | (z << 32));
            }
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->LoadClut(tex0, texclut);
            if (tex0.cld == 0u)
                return;
            {
                // Experiment switch (PS2X_GS_GPU_CLUT_INDEXED_ONLY=1): ignore palette loads requested by a TEX0 /
                // TEX2 write whose texture format has no palette, as the CPU renderer does.
                static const bool indexedOnly = envFlag("PS2X_GS_GPU_CLUT_INDEXED_ONLY");
                const uint32_t psm = tex0.psm;
                const bool paletted = psm == 0x13u || psm == 0x14u || psm == 0x1Bu || psm == 0x24u || psm == 0x2Cu;
                ++m_clutLoadsByKind[paletted ? 0 : 1];
                if (!paletted && m_clutLoadsByKind[1] <= 10u)
                    std::fprintf(stderr, "[gs-gpu:clut] load requested with a non-paletted texture format: psm=0x%x tbp=0x%x cbp=0x%x cpsm=%u csa=%u cld=%u\n",
                                 psm, tex0.tbp0, tex0.cbp, tex0.cpsm, tex0.csa, tex0.cld);
                if (!paletted && indexedOnly)
                    return;
            }
            if (m_audit)
            {
                // CLD 1 loads always; 2..5 load conditionally (treated as a load here: an over-approximation).
                ClutAudit &a = *m_audit;
                a.loadedCbp = tex0.cbp & 0x3FFFu;
                a.loadedCsa = tex0.csa;
                a.loadedCpsm = tex0.cpsm;
                a.loadedCsm = tex0.csm;
                a.loadSeq = ++a.seq;
            }
            emit(uint32_t(RegisterAddr::TEXCLUT), packTexclut(texclut));
            write(uint32_t(RegisterAddr::TEX0_1), packTex0(tex0, tex0.cld));
            m_cache[uint32_t(RegisterAddr::TEX0_1)] = kInvalid; // Draws re-send TEX0_1 with CLD=0.
            m_cache[uint32_t(RegisterAddr::MIPTBP1_1)] = kInvalid; // That write may have regenerated the mip table.
            ++m_stats.clutLoads;
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify && command.direction != 1u)
                m_ref->BeginTransfer(command);
            m_carryLen = 0;
            m_transferDir = command.direction & 3u;
            m_snapshot = {};
            m_snapshot.direction = m_transferDir;
            m_snapshot.totalPixels = uint32_t(command.trxreg.rrw) * uint32_t(command.trxreg.rrh);
            if (m_transferDir == 1u)
            {
                // Local->host: the CPU helper reads the downloaded mirror (covers every PSM, PSMT4 included).
                std::lock_guard mirror(m_mirrorMutex);
                downloadMirror();
                m_cpu->BeginTransfer(command);
                ++m_stats.readbacks;
                return;
            }
            if (m_audit)
                m_audit->writeSeq[command.bitbltbuf.dbp & 0x3FFFu] = ++m_audit->seq;
            write(uint32_t(RegisterAddr::BITBLTBUF), packBitbltbuf(command.bitbltbuf));
            write(uint32_t(RegisterAddr::TRXPOS), packTrxpos(command.trxpos));
            write(uint32_t(RegisterAddr::TRXREG), packTrxreg(command.trxreg));
            write(uint32_t(RegisterAddr::TRXDIR), m_transferDir);
            if (m_transferDir != 3u)
                m_mirror = Mirror::Stale;
            if (m_transferDir == 2u)
            {
                m_snapshot.copiedPixels = m_snapshot.totalPixels;
                ++m_stats.localCopies;
            }
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->UploadImage(data, sizeBytes);
            if (!data || sizeBytes == 0u || m_transferDir != 0u)
                return;
            m_mirror = Mirror::Stale;
            m_stats.uploadBytes += sizeBytes;

            // Complete a partial 64-bit word from the previous call.
            if (m_carryLen != 0u)
            {
                const uint32_t take = std::min<uint32_t>(8u - m_carryLen, sizeBytes);
                std::memcpy(m_carry + m_carryLen, data, take);
                m_carryLen += take;
                data += take;
                sizeBytes -= take;
                if (m_carryLen < 8u)
                    return;
                flushCarryWord();
            }

            // Whole 128-bit words as GIF IMAGE packets (NLOOP is 15 bits).
            uint32_t qwords = sizeBytes / 16u;
            while (qwords != 0u)
            {
                const uint32_t n = std::min<uint32_t>(qwords, 0x7FFFu);
                const uint64_t tag0 = uint64_t(n) | (uint64_t(2u) << 58); // NLOOP=n, FLG=IMAGE
                m_image.resize(16u + size_t(n) * 16u);
                std::memcpy(m_image.data(), &tag0, 8);
                std::memset(m_image.data() + 8, 0, 8);
                std::memcpy(m_image.data() + 16, data, size_t(n) * 16u);
                gs().gif_transfer(3u, m_image.data(), m_image.size());
                data += size_t(n) * 16u;
                sizeBytes -= n * 16u;
                qwords -= n;
            }
            // 64-bit tail through HWREG, anything smaller waits for the next call.
            while (sizeBytes >= 8u)
            {
                uint64_t word;
                std::memcpy(&word, data, 8);
                write(uint32_t(RegisterAddr::HWREG), word);
                data += 8;
                sizeBytes -= 8u;
            }
            if (sizeBytes != 0u)
            {
                std::memcpy(m_carry, data, sizeBytes);
                m_carryLen = sizeBytes;
            }
        }

        void Flush() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            gs().flush();
        }

        void TextureFlush() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->TextureFlush();
            write(uint32_t(RegisterAddr::TEXFLUSH), 0u);
        }

        void Sync(GSSyncReason) override {}

        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            std::unique_lock gpu(m_mutex);
            std::lock_guard mirror(m_mirrorMutex);
            const auto t0 = std::chrono::steady_clock::now();
            if (!m_verify && m_vramSize == kVramBytes)
                downloadDisplay(request);
            else
                downloadMirror();
            const auto t1 = std::chrono::steady_clock::now();
            m_stats.downloadNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            ++m_stats.presents;
            if (m_verify)
                verifyFrame();
            maybeReportStats();
            // Draws and uploads can now invalidate the mirror, but its bytes
            // stay pinned until the CPU finishes converting this field.
            gpu.unlock();
            return m_cpu->Present(request);
        }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->ClearFramebuffer(context, rgba);
            // Same predicate as GSCpuBackend::ClearFramebuffer (GSThreadedBackend predicts it the same way).
            const uint8_t psm = context.frame.psm;
            if (!m_vram || context.frame.fbw == 0u ||
                !(psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S))
                return false;
            m_mirror = Mirror::Stale;

            // The CPU version fills the scissor rectangle (window coordinates, FBMSK and FBA honoured, no Z write).
            // Draw the same as one untextured sprite through context 1, then forget the touched register cache.
            GSZbufReg zbuf = context.zbuf;
            zbuf.zmask = true;
            GSXYOffsetReg zero{};
            write(uint32_t(RegisterAddr::FRAME_1), packFrame(context.frame));
            write(uint32_t(RegisterAddr::ZBUF_1), packZbuf(zbuf));
            write(uint32_t(RegisterAddr::SCISSOR_1), packScissor(context.scissor));
            write(uint32_t(RegisterAddr::XYOFFSET_1), packXyoffset(zero));
            write(uint32_t(RegisterAddr::TEST_1), (1ull << 16) | (1ull << 17)); // ZTE=1, ZTST=ALWAYS, no ATE/DATE
            write(uint32_t(RegisterAddr::FBA_1), context.fba);
            write(uint32_t(RegisterAddr::DTHE), 0u);
            write(uint32_t(RegisterAddr::SCANMSK), 0u);
            write(uint32_t(RegisterAddr::PRIM), 6u); // SPRITE, flat, no texture/fog/blend/AA, context 1
            write(uint32_t(RegisterAddr::RGBAQ), uint64_t(rgba) | (uint64_t(floatBits(1.0f)) << 32));
            const uint64_t x0 = uint64_t(context.scissor.x0) << 4, y0 = uint64_t(context.scissor.y0) << 4;
            const uint64_t x1 = uint64_t(std::max(context.scissor.x1, context.scissor.x0) + 1u) << 4;
            const uint64_t y1 = uint64_t(std::max(context.scissor.y1, context.scissor.y0) + 1u) << 4;
            write(uint32_t(RegisterAddr::XYZ2), (x0 & 0xFFFFu) | ((y0 & 0xFFFFu) << 16));
            write(uint32_t(RegisterAddr::XYZ2), (x1 & 0xFFFFu) | ((y1 & 0xFFFFu) << 16));
            for (RegisterAddr reg : {RegisterAddr::FRAME_1, RegisterAddr::ZBUF_1, RegisterAddr::SCISSOR_1,
                                     RegisterAddr::XYOFFSET_1, RegisterAddr::TEST_1, RegisterAddr::FBA_1,
                                     RegisterAddr::DTHE, RegisterAddr::SCANMSK, RegisterAddr::PRIM, RegisterAddr::RGBAQ})
                m_cache[uint32_t(reg)] = kInvalid;
            ++m_stats.clears;
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_cpu->ConsumeLocalToHostBytes(dst, maxBytes);
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            std::scoped_lock lock(m_mutex, m_mirrorMutex);
            const_cast<GSGpuBackend *>(this)->downloadMirror();
            return m_cpu->ReadVram(psm, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            std::scoped_lock lock(m_mutex, m_mirrorMutex);
            if (m_verify)
                m_ref->WriteVram(psm, base, bw, x, y, value);
            // Rare (debug pokes): patch the up-to-date mirror, then hand all of it back to the GPU.
            downloadMirror();
            m_cpu->WriteVram(psm, base, bw, x, y, value);
            uploadAll();
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            std::scoped_lock lock(m_mutex, m_mirrorMutex);
            const_cast<GSGpuBackend *>(this)->downloadMirror();
            out.assign(m_vram, m_vram + m_vramSize);
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_transferDir == 1u)
                return m_cpu->GetTransferSnapshot();
            return m_snapshot;
        }

    private:
        ParallelGS::GSInterface &gs()
        {
            ensureGraniteThread();
            return m_vk->gs;
        }

        void write(uint32_t reg, uint64_t value)
        {
            ensureGraniteThread();
            m_vk->gs.write_register(RegisterAddr(reg), value);
            m_cache[reg] = value;
        }

        void emit(uint32_t reg, uint64_t value)
        {
            if (m_cache[reg] != value)
                write(reg, value);
        }

        void invalidateCache()
        {
            m_cache.fill(kInvalid);
            // PRIM carries the attributes (the front end already resolved PRMODE vs PRIM).
            write(uint32_t(RegisterAddr::PRMODECONT), 1u);
        }

        void flushCarryWord()
        {
            uint64_t word;
            std::memcpy(&word, m_carry, 8);
            write(uint32_t(RegisterAddr::HWREG), word);
            m_carryLen = 0;
        }

        bool downloadRange(uint32_t offset, uint32_t bytes)
        {
            const void *src = gs().map_vram_read(offset, bytes);
            if (!src)
                return false;
            std::memcpy(m_vram + offset, src, bytes);
            m_stats.mirrorBytes += bytes;
            return true;
        }

        void downloadDisplay(const GSPresentationRequest &request)
        {
            if (m_mirror == Mirror::Full || !m_vram)
                return;
            if (m_mirror == Mirror::Stale)
                m_currentPages.reset();
            const auto missing = displayPages(request) & ~m_currentPages;
            if (missing.none())
                return;
            // Map consecutive pages together. A wrapped surface has two runs.
            for (uint32_t i = 0; i < missing.size();)
            {
                if (!missing[i])
                {
                    ++i;
                    continue;
                }
                const uint32_t first = i++;
                while (i < missing.size() && missing[i])
                    ++i;
                if (!downloadRange(first * kPageBytes, (i - first) * kPageBytes))
                    return downloadMirror();
            }
            m_currentPages |= missing;
            m_mirror = Mirror::Partial;
            ++m_stats.downloads;
        }

        void downloadMirror()
        {
            if (m_mirror == Mirror::Full || !m_vram || !m_vramSize)
                return;
            if (!downloadRange(0, m_vramSize))
                return;
            m_mirror = Mirror::Full;
            ++m_stats.downloads;
        }

        void uploadAll()
        {
            if (!m_vram)
                return;
            void *dst = gs().map_vram_write(0, m_vramSize);
            if (dst)
                std::memcpy(dst, m_vram, m_vramSize);
            gs().end_vram_write(0, m_vramSize);
            gs().flush();
        }

        // PS2X_GS_GPU_BOX=x0,y0,x1,y1,afterSeconds: prints each distinct draw state (once) of primitives that lie
        // entirely inside that framebuffer rectangle, starting afterSeconds after the backend was created.
        void logBoxDraw(const GSPrimitiveBatch &batch)
        {
            struct Box
            {
                bool on = false;
                float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                double after = 0;
                std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
                std::vector<uint64_t> seen;
                Box()
                {
                    if (const char *e = std::getenv("PS2X_GS_GPU_BOX"))
                        on = std::sscanf(e, "%f,%f,%f,%f,%lf", &x0, &y0, &x1, &y1, &after) == 5;
                }
            };
            static Box box;
            if (!box.on || box.seen.size() >= 200u)
                return;
            const GSDrawState &s = batch.state;
            const GSContext &c = s.context;
            const float ox = c.xyoffset.ofx / 16.0f, oy = c.xyoffset.ofy / 16.0f;
            for (uint32_t i = 0; i < batch.vertexCount; ++i)
            {
                const float x = batch.vertices[i].x - ox, y = batch.vertices[i].y - oy;
                if (x < box.x0 || x > box.x1 || y < box.y0 || y > box.y1)
                    return;
            }
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - box.started).count() < box.after)
                return;
            uint64_t h = 1469598103934665603ull;
            const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
            mix(packPrim(s.prim, 0u)); mix(packTex0(c.tex0, 0u)); mix(c.test); mix(c.alpha); mix(c.tex1); mix(c.clamp);
            mix(packFrame(c.frame)); mix(packZbuf(c.zbuf)); mix(packTexa(s.texa)); mix(c.fba); mix(s.pabe); mix(s.colclamp);
            if (std::find(box.seen.begin(), box.seen.end(), h) != box.seen.end())
                return;
            box.seen.push_back(h);
            const GSVertex &v0 = batch.vertices[0];
            std::fprintf(stderr, "[gs-gpu:box] type=%u n=%u iip=%d tme=%d fge=%d abe=%d aa1=%d fst=%d ctx=%d | tex0 tbp=0x%x tbw=%u psm=0x%x tw=%u th=%u tcc=%u tfx=%u cbp=0x%x cpsm=%u csa=%u | test=0x%llx alpha=0x%llx tex1=0x%llx clamp=0x%llx frame=0x%llx zbuf=0x%llx texa=0x%llx fba=%llu pabe=%d colclamp=%llu | v0 xy=%.1f,%.1f z=%.0f rgba=%u,%u,%u,%u q=%g st=%g,%g uv=%u,%u" "\n",
                         unsigned(s.prim.type), unsigned(batch.vertexCount), s.prim.iip, s.prim.tme, s.prim.fge, s.prim.abe,
                         s.prim.aa1, s.prim.fst, s.prim.ctxt, c.tex0.tbp0, c.tex0.tbw, c.tex0.psm, c.tex0.tw, c.tex0.th,
                         c.tex0.tcc, c.tex0.tfx, c.tex0.cbp, c.tex0.cpsm, c.tex0.csa,
                         (unsigned long long)c.test, (unsigned long long)c.alpha, (unsigned long long)c.tex1,
                         (unsigned long long)c.clamp, (unsigned long long)packFrame(c.frame),
                         (unsigned long long)packZbuf(c.zbuf), (unsigned long long)packTexa(s.texa),
                         (unsigned long long)c.fba, s.pabe ? 1 : 0, (unsigned long long)s.colclamp,
                         v0.x - ox, v0.y - oy, v0.z, v0.r, v0.g, v0.b, v0.a, v0.q, v0.s, v0.t, v0.u, v0.v);
        }

        void verifyFrame()
        {
            const uint32_t pageBytes = 8192u;
            uint32_t diffBytes = 0, diffPages = 0, firstPage = UINT32_MAX;
            for (uint32_t p = 0; p * pageBytes < m_vramSize; ++p)
            {
                const uint8_t *a = m_vram + size_t(p) * pageBytes;
                const uint8_t *b = m_refVram.data() + size_t(p) * pageBytes;
                if (std::memcmp(a, b, pageBytes) == 0)
                    continue;
                ++diffPages;
                if (firstPage == UINT32_MAX)
                    firstPage = p;
                for (uint32_t i = 0; i < pageBytes; ++i)
                    diffBytes += a[i] != b[i];
            }
            ++m_verifyFrames;
            if (diffBytes != 0u)
                ++m_verifyFramesWithDiff;
            m_verifyDiffBytes += diffBytes;
            if (m_verifyFrames <= 20u || (m_verifyFrames % 300u) == 0u)
                std::cerr << "[gs-gpu:verify] frame " << m_verifyFrames << ": " << diffBytes << " bytes differ in "
                          << diffPages << " pages (first page " << (firstPage == UINT32_MAX ? -1 : int(firstPage))
                          << "); frames with diffs " << m_verifyFramesWithDiff << "/" << m_verifyFrames << std::endl;
            const char *dumpAt = std::getenv("PS2X_GS_GPU_VERIFY_DUMP");
            if (dumpAt && m_verifyFrames == uint32_t(std::strtoul(dumpAt, nullptr, 10)))
            {
                FILE *f = std::fopen("gs_gpu_vram.bin", "wb");
                if (f) { std::fwrite(m_vram, 1, m_vramSize, f); std::fclose(f); }
                f = std::fopen("gs_cpu_vram.bin", "wb");
                if (f) { std::fwrite(m_refVram.data(), 1, m_vramSize, f); std::fclose(f); }
                std::cerr << "[gs-gpu:verify] dumped gs_gpu_vram.bin / gs_cpu_vram.bin at frame " << m_verifyFrames << std::endl;
            }
            // PS2X_GS_GPU_VERIFY_DUMP_EVERY=<start>:<period> (seconds since the backend started) writes both copies
            // of local memory to PS2X_GS_GPU_VERIFY_DUMP_DIR as gs_vram_<seconds>_gpu.bin / _cpu.bin, repeatedly.
            if (const char *every = std::getenv("PS2X_GS_GPU_VERIFY_DUMP_EVERY"))
            {
                static const auto started = std::chrono::steady_clock::now();
                static double nextDump = -1.0;
                static double period = 0.0;
                if (nextDump < 0.0)
                {
                    char *end = nullptr;
                    nextDump = std::strtod(every, &end);
                    period = (end && *end == ':') ? std::strtod(end + 1, nullptr) : 1.0e9;
                    if (period <= 0.0)
                        period = 1.0e9;
                }
                const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                if (now >= nextDump)
                {
                    nextDump += period * (1.0 + std::floor((now - nextDump) / period));
                    const char *dir = std::getenv("PS2X_GS_GPU_VERIFY_DUMP_DIR");
                    const std::string base = std::string(dir && dir[0] ? dir : ".") + "/gs_vram_" +
                                             std::to_string(static_cast<int>(now));
                    if (FILE *f = std::fopen((base + "_gpu.bin").c_str(), "wb")) { std::fwrite(m_vram, 1, m_vramSize, f); std::fclose(f); }
                    if (FILE *f = std::fopen((base + "_cpu.bin").c_str(), "wb")) { std::fwrite(m_refVram.data(), 1, m_vramSize, f); std::fclose(f); }
                    std::cerr << "[gs-gpu:verify] dumped " << base << "_gpu.bin / _cpu.bin (" << diffBytes << " bytes differ)" << std::endl;
                }
            }
            // Re-sync so the next comparison measures one frame of divergence, not accumulated drift.
            std::memcpy(m_refVram.data(), m_vram, m_vramSize);
        }

        void maybeReportStats()
        {
            if ((m_stats.presents % 600u) != 0u)
                return;
            std::cerr << "[gs-gpu] presents=" << m_stats.presents << " prims=" << m_stats.prims
                      << " clut=" << m_stats.clutLoads << " uploadMB=" << (m_stats.uploadBytes >> 20)
                      << " localCopies=" << m_stats.localCopies << " readbacks=" << m_stats.readbacks
                      << " clears=" << m_stats.clears << " downloads=" << m_stats.downloads
                      << " avgPresentWaitUs=" << (m_stats.downloadNs / 1000u / std::max<uint64_t>(1u, m_stats.presents))
                      << " mirrorBytes=" << m_stats.mirrorBytes
                      << std::endl;
            std::cerr << "[gs-gpu:clut] loads with a paletted format=" << m_clutLoadsByKind[0]
                      << " with a non-paletted format=" << m_clutLoadsByKind[1] << std::endl;
            if (m_audit)
                std::cerr << "[gs-gpu:clut] paletted draws=" << m_audit->palettedDraws << " other-palette-loaded="
                          << m_audit->otherClut << " written-after-load=" << m_audit->writtenAfterLoad
                          << " never-loaded=" << m_audit->neverLoaded << std::endl;
        }

        struct Stats
        {
            uint64_t presents = 0, prims = 0, clutLoads = 0, uploadBytes = 0, localCopies = 0, readbacks = 0,
                     clears = 0, downloads = 0, downloadNs = 0, mirrorBytes = 0;
        };

        // Serialize parallel-gs / Granite, the validity map and statistics.
        mutable std::mutex m_mutex;
        std::unique_ptr<VulkanGS> m_vk;
        CpuHelperFactory m_makeCpu;
        std::unique_ptr<GSRasterBackend> m_cpu;
        uint8_t *m_vram = nullptr;
        uint32_t m_vramSize = 0;
        // Mutating GS commands invalidate all pages in constant time. Explicit
        // reads, snapshots, verification and debug writes require a full mirror.
        enum class Mirror { Stale, Partial, Full };
        Mirror m_mirror = Mirror::Full;
        DisplayPages m_currentPages;
        std::array<uint64_t, kNumRegs> m_cache{};
        uint8_t m_carry[8]{};
        uint32_t m_carryLen = 0;
        uint32_t m_transferDir = 3;
        GSTransferSnapshot m_snapshot{};
        std::vector<uint8_t> m_image;
        Stats m_stats;
        // Take both locks to replace or modify host VRAM. CPU scanout retains
        // only this lock and never re-enters the GPU while holding it.
        mutable std::mutex m_mirrorMutex;

        bool m_verify = false;
        uint64_t m_clutLoadsByKind[2] = {0, 0}; // [0] paletted texture format, [1] not paletted
        // PS2X_GS_GPU_CLUT_AUDIT=1: checks, for every draw with a paletted texture, whether the palette the GS
        // would use (the one loaded by the last TEX0 / TEX2 write) is the one this draw's TEX0 names, and whether
        // palette memory was written after that load. The CPU renderer reads the palette from memory at draw time,
        // so either case makes the two renderers disagree.
        struct ClutAudit
        {
            bool enabled = false;
            uint64_t seq = 0;
            uint32_t loadedCbp = 0xFFFFFFFFu, loadedCsa = 0, loadedCpsm = 0, loadedCsm = 0;
            uint64_t loadSeq = 0;
            std::array<uint64_t, 0x4000> writeSeq{};
            uint64_t palettedDraws = 0, otherClut = 0, writtenAfterLoad = 0, neverLoaded = 0;
            uint32_t logged = 0;
        };
        std::unique_ptr<ClutAudit> m_audit;
        std::unique_ptr<GSRasterBackend> m_ref;
        std::vector<uint8_t> m_refVram;
        uint32_t m_verifyFrames = 0, m_verifyFramesWithDiff = 0;
        uint64_t m_verifyDiffBytes = 0;
    };

    void setError(char *err, size_t errSize, const std::string &text)
    {
        if (err && errSize)
        {
            const size_t n = std::min(errSize - 1, text.size());
            std::memcpy(err, text.data(), n);
            err[n] = '\0';
        }
    }
}

extern "C" __declspec(dllexport) GSRasterBackend *ps2x_gs_gpu_create(const PS2xGsGpuAbi *abi,
                                                                     CpuHelperFactory makeCpuHelper,
                                                                     char *err, size_t errSize)
{
    try
    {
        if (!abi || abi->version != 1u || abi->sizeofPrimitiveBatch != sizeof(GSPrimitiveBatch) ||
            abi->sizeofPresentationRequest != sizeof(GSPresentationRequest) ||
            abi->sizeofPresentationFrame != sizeof(PresentationFrame) ||
            abi->sizeofTransferCommand != sizeof(GSTransferCommand) ||
            abi->sizeofTransferSnapshot != sizeof(GSTransferSnapshot))
        {
            setError(err, errSize, "ABI mismatch between runtime and ps2x_gs_gpu.dll (rebuild the DLL)");
            return nullptr;
        }
        if (!makeCpuHelper)
        {
            setError(err, errSize, "no CPU helper factory");
            return nullptr;
        }
        if (!Vulkan::Context::init_loader(nullptr))
        {
            setError(err, errSize, "Vulkan loader (vulkan-1.dll) not found");
            return nullptr;
        }
        auto vk = std::make_unique<VulkanGS>();
        vk->context.set_num_thread_indices(1);
        if (!vk->context.init_instance_and_device(nullptr, 0, nullptr, 0,
                                                  Vulkan::CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT |
                                                      Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT |
                                                      Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT))
        {
            setError(err, errSize, "Vulkan instance/device creation failed");
            return nullptr;
        }
        vk->device.set_context(vk->context);
        vk->device.init_frame_contexts(4);
        ParallelGS::GSOptions options{};
        if (!vk->gs.init(&vk->device, options))
        {
            setError(err, errSize, "parallel-gs init failed (missing Vulkan features?)");
            return nullptr;
        }
        std::cerr << "[gs-gpu] parallel-gs on " << vk->context.get_gpu_props().deviceName << std::endl;
        return new GSGpuBackend(std::move(vk), makeCpuHelper);
    }
    catch (const std::exception &e)
    {
        setError(err, errSize, std::string("exception: ") + e.what());
        return nullptr;
    }
}
