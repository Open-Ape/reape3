// Self-test for ps2x_gs_gpu.dll: feeds the same GS work to GSCpuBackend and to the GPU backend, compares local memory.
// Built by gs_gpu/CMakeLists.txt (target gs_gpu_selftest). Run it from the folder that holds ps2x_gs_gpu.dll.
#include "runtime/gs/gs_gpu_abi.h"
#include "runtime/gs/gs_cpu_backend.h"

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

extern "C" __declspec(dllimport) GSRasterBackend *ps2x_gs_gpu_create(const PS2xGsGpuAbi *, GSRasterBackend *(*)(), char *, size_t);

static GSRasterBackend *makeCpu()
{
    return std::make_unique<GSCpuBackend>(GSCpuBackend::Presentation::Direct).release();
}

static constexpr uint32_t kVram = 4u * 1024u * 1024u;
static int g_failures = 0;

struct Pair
{
    std::vector<uint8_t> cpuMem = std::vector<uint8_t>(kVram, 0), gpuMem = std::vector<uint8_t>(kVram, 0);
    std::unique_ptr<GSRasterBackend> cpu, gpu;

    template <typename F> void both(F &&f) { f(*cpu); f(*gpu); }

    uint32_t diff(const char *name, bool mustMatch)
    {
        std::vector<uint8_t> a, b;
        cpu->SnapshotVram(a);
        gpu->SnapshotVram(b);
        uint32_t n = 0, first = UINT32_MAX;
        for (uint32_t i = 0; i < kVram; ++i)
            if (a[i] != b[i]) { ++n; if (first == UINT32_MAX) first = i; }
        const bool bad = mustMatch && n != 0;
        g_failures += bad ? 1 : 0;
        std::printf("%-44s %s  %u bytes differ", name, bad ? "FAIL" : (n ? "diff" : "ok  "), n);
        if (n)
            std::printf(" (first at 0x%06X: cpu %02X gpu %02X)", first, a[first], b[first]);
        std::printf("\n");
        // Re-sync the CPU side to the GPU result so later tests start from identical memory.
        if (n)
        {
            std::memcpy(cpuMem.data(), b.data(), kVram);
        }
        return n;
    }
};

static GSDrawState baseState(uint32_t fbp, uint32_t fbw, uint8_t psm)
{
    GSDrawState s{};
    s.context.frame = {fbp, fbw, psm, 0u};
    s.context.scissor = {0, uint16_t(fbw * 64 - 1), 0, 511};
    s.context.zbuf = {0x100, uint8_t(GS_PSM_Z32), true};
    s.context.test = (1ull << 16) | (1ull << 17); // ZTE, ZTST=always
    s.colclamp = 1;
    return s;
}

static GSVertex vtx(float x, float y, uint32_t z, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    GSVertex v{};
    v.x = x; v.y = y; v.z = double(z); v.r = r; v.g = g; v.b = b; v.a = a; v.q = 1.0f;
    return v;
}

static std::vector<uint8_t> upload(Pair &p, uint8_t psm, uint32_t dbp, uint32_t dbw, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   std::mt19937 &rng, uint32_t chunk)
{
    uint32_t bpp = (psm == GS_PSM_T4 ? 4 : psm == GS_PSM_T8 ? 8 : (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16) ? 16 : (psm == GS_PSM_CT24 || psm == GS_PSM_Z24) ? 24 : 32);
    std::vector<uint8_t> data(size_t(w) * h * bpp / 8);
    for (auto &c : data) c = uint8_t(rng());
    GSTransferCommand cmd{};
    cmd.bitbltbuf.dbp = dbp; cmd.bitbltbuf.dbw = uint8_t(dbw); cmd.bitbltbuf.dpsm = psm;
    cmd.trxpos.dsax = uint16_t(x); cmd.trxpos.dsay = uint16_t(y);
    cmd.trxreg.rrw = uint16_t(w); cmd.trxreg.rrh = uint16_t(h);
    cmd.direction = 0;
    p.both([&](GSRasterBackend &b) {
        b.BeginTransfer(cmd);
        for (size_t off = 0; off < data.size(); off += chunk)
            b.UploadImage(data.data() + off, uint32_t(std::min<size_t>(chunk, data.size() - off)));
    });
    return data;
}

static void checkDisplayMirror(Pair &p)
{
    auto check = [](const char *name, bool ok) {
        std::printf("%-44s %s\n", name, ok ? "ok" : "FAIL");
        if (!ok)
            ++g_failures;
    };
    auto present = [&](const char *name, const GSPresentationRequest &r) {
        const auto a = p.cpu->Present(r);
        const auto g = p.gpu->Present(r);
        check(name, a && g && a.width == g.width && a.height == g.height &&
                    a.displayFbp == g.displayFbp && a.sourceFbp == g.sourceFbp &&
                    a.usedPreferred == g.usedPreferred && a.pixels == g.pixels);
        return g.sourceFbp;
    };
    std::mt19937 rng(184);
    // Change every page without peeking at the mirror between upload and scanout.
    for (unsigned i = 0; i < 4; ++i)
        upload(p, GS_PSM_CT32, i * 4096u, 8, 0, 0, 512, 512, rng, 65536);
    p.gpu->Flush();
    GSPresentationRequest r{};
    r.pmode = 1;
    r.display1 = (64ull << 32) | (64ull << 44);
    r.dispfb1 = 511ull | (3ull << 9) | (63ull << 32) | (31ull << 43);
    const auto before = p.gpuMem;
    present("CT32 offset, pitch and page wrap", r);
    const auto on = [](const char *key) {
        const char *value = std::getenv(key);
        return value && std::strcmp(value, "1") == 0;
    };
    if (!on("PS2X_GS_GPU_VERIFY"))
    {
        bool exact = true;
        for (unsigned i = 0; i < 512u; ++i)
        {
            const bool touched = i == 511 || i == 0 || i == 2 || i == 3 || i == 5 || i == 6;
            const auto &expected = touched ? p.cpuMem : before;
            exact &= std::memcmp(p.gpuMem.data() + i * 8192, expected.data() + i * 8192, 8192) == 0;
        }
        check("only six displayed pages refreshed", exact);
    }
    else
        check("verification refreshed all pages", p.gpuMem == p.cpuMem);
    // Change the request with no intervening writes. A partial mirror must not
    // count as a full one, even on an otherwise idle GPU.
    r.pmode = 2;
    r.display2 = (176ull << 32) | (102ull << 44);
    r.dispfb2 = 65ull | (uint64_t(GS_PSM_CT16S) << 15) | (33ull << 32) | (61ull << 43);
    present("CRT2 CT16S, default pitch", r);
    r.pmode = 3;
    r.dispfb1 = 333ull | (4ull << 9) | (uint64_t(GS_PSM_CT24) << 15);
    present("two CRTs with different layouts", r);
    r.pmode = 1;
    r.preferredSource = {31u + 128u * 32u, 4, GS_PSM_CT16, 0};
    r.preferredDestFbp = 333;
    r.hasPreferredSource = true;
    present("preferred CT16, unaligned block base", r);
    r.preferredSource = {16379, 0, GS_PSM_CT32, 0};
    present("preferred CT32, wrapped block base", r);
    // Matching inputs must stay in dual-circuit mode: the otherwise
    // eligible preferred texture belongs only to single-source presentation.
    r.pmode = 0x8063;
    r.dispfb2 = r.dispfb1;
    r.display2 = r.display1 | (1ull << 12);
    const auto dual = p.gpu->Present(r);
    check("identical circuits ignore preferred source", dual && !dual.usedPreferred && dual.sourceFbp == 333u);
    r.hasPreferredSource = false;
    r.pmode = 1;
    check("identical inputs have zero blend delta", dual.pixels == p.cpu->Present(r).pixels);
    r.pmode = 0xa3; // SLBG with fixed zero alpha selects BGCOLOR
    r.bgcolor = 0x00332211;
    const auto background = p.gpu->Present(r);
    check("matching circuits still honor SLBG", background && background.pixels[0] == 0x11 &&
          background.pixels[1] == 0x22 && background.pixels[2] == 0x33 && background.pixels[3] == 0xff);
    p.diff("snapshot after partial scanout", true);

    GSTransferCommand black{};
    black.direction = 0;
    black.bitbltbuf.dbw = 1;
    black.trxreg = {64, 64};
    std::vector<uint8_t> zeros(64 * 64 * 4);
    p.both([&](GSRasterBackend &b) {
        b.BeginTransfer(black);
        b.UploadImage(zeros.data(), uint32_t(zeros.size()));
        b.Flush();
    });
    upload(p, GS_PSM_CT32, 256 * 32, 1, 0, 0, 64, 64, rng, 4096);
    upload(p, GS_PSM_CT32, 400 * 32, 1, 0, 0, 64, 64, rng, 4096);
    p.gpu->Flush();
    r = {};
    r.pmode = 1;
    r.display1 = (63ull << 32) | (63ull << 44);
    r.dispfb1 = 1ull << 9;
    r.contextFrames[0] = {256, 1, GS_PSM_CT32, 0};
    const auto fallback = present("black page zero, context fallback", r);
    check("nonblack context selected", fallback == 256u);
    upload(p, GS_PSM_CT32, 0, 1, 0, 0, 64, 64, rng, 4096);
    r.smode2 = 1;
    const auto updated = present("new upload replaces black fallback", r);
    check("display page selected again", updated == 0u);
    r.vsyncTick = 1;
    present("opposite field with no intervening write", r);
    const auto pixel = p.gpu->ReadVram(GS_PSM_CT32, 400 * 32, 1, 2, 1);
    check("ReadVram refreshes the whole mirror",
          pixel == p.cpu->ReadVram(GS_PSM_CT32, 400 * 32, 1, 2, 1) && p.gpuMem == p.cpuMem);

    // DH describes display lines. MAGV=1 repeats each of 64 source rows twice.
    // Only CT32 pages 5 and 6 belong to the source. Leave 7 and 8 invalid.
    upload(p, GS_PSM_CT32, 5 * 32, 1, 0, 0, 64, 128, rng, 4096);
    p.gpu->Flush();
    const auto prior = p.gpuMem;
    r = {};
    r.pmode = 1;
    r.dispfb1 = 5ull | (1ull << 9);
    r.display1 = (1ull << 27) | (63ull << 32) | (127ull << 44);
    const auto cpu = p.cpu->Present(r);
    const auto gpu = p.gpu->Present(r);
    check("MAGV=1 scans 64 source rows", cpu && gpu && cpu.width == 64 && cpu.height == 64 &&
          gpu.width == 64 && gpu.height == 64 && cpu.pixels == gpu.pixels);
    if (!on("PS2X_GS_GPU_VERIFY"))
    {
        check("MAGV=1 refreshes only pages 5 and 6",
              std::memcmp(p.gpuMem.data() + 5 * 8192, p.cpuMem.data() + 5 * 8192, 2 * 8192) == 0 &&
              std::memcmp(p.gpuMem.data() + 7 * 8192, prior.data() + 7 * 8192, 2 * 8192) == 0 &&
              std::memcmp(prior.data() + 7 * 8192, p.cpuMem.data() + 7 * 8192, 2 * 8192) != 0);
    }
}

// --bench: CPU-side cost per primitive (small gouraud triangles + textured sprites), then the GPU wait at Present.
static int bench(GSRasterBackend &be, const char *name)
{
    std::mt19937 rng(7);
    const int n = 200000;
    GSPrimitiveBatch tri{}, spr{};
    tri.state = baseState(0, 10, GS_PSM_CT32);
    tri.state.prim.type = GS_PRIM_TRISTRIP;
    tri.state.prim.iip = true;
    tri.vertexCount = 3;
    spr.state = baseState(0, 10, GS_PSM_CT32);
    spr.state.prim.type = GS_PRIM_SPRITE;
    spr.state.prim.tme = true;
    spr.state.prim.fst = true;
    spr.state.textureWidth = spr.state.textureHeight = 128;
    spr.state.context.tex0 = GSTex0Reg{0x3800, 2, GS_PSM_T8, 7, 7, 1, 0, 0x3E00, GS_PSM_CT32, 0, 0, 0};
    spr.vertexCount = 2;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i)
    {
        const float x = float(rng() % 600), y = float(rng() % 420);
        if (i & 1)
        {
            tri.vertices[0] = vtx(x, y, 0, 255, 0, 0, 128);
            tri.vertices[1] = vtx(x + 12, y + 3, 0, 0, 255, 0, 128);
            tri.vertices[2] = vtx(x + 4, y + 14, 0, 0, 0, 255, 128);
            be.Submit(tri);
        }
        else
        {
            spr.vertices[0] = vtx(x, y, 0, 128, 128, 128, 128);
            spr.vertices[1] = vtx(x + 16, y + 16, 0, 128, 128, 128, 128);
            spr.vertices[1].u = spr.vertices[1].v = 16 * 16;
            be.Submit(spr);
        }
    }
    be.Flush();
    const auto t1 = std::chrono::steady_clock::now();
    GSPresentationRequest r{};
    r.pmode = 1 | (1ull << 5);
    r.smode2 = 1;
    r.dispfb1 = 0 | (10ull << 9);
    r.display1 = (639ull * 4) << 32 | (447ull << 44) | (3ull << 23);
    r.contextFrames[0] = {0, 10, GS_PSM_CT32, 0};
    PresentationFrame f = be.Present(r);
    const auto t2 = std::chrono::steady_clock::now();
    const double submitUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
    const double presentUs = std::chrono::duration<double, std::micro>(t2 - t1).count();
    std::printf("bench %-4s: %d prims, submit %.0f us (%.3f us/prim), present+wait %.0f us, frame %ux%u\n", name, n,
                submitUs, submitUs / n, presentUs, f.width, f.height);
    return 0;
}

int main(int argc, char **argv)
{
    const bool doBench = argc > 1 && std::strcmp(argv[1], "--bench") == 0;
    PS2xGsGpuAbi abi{1u, sizeof(GSPrimitiveBatch), sizeof(GSPresentationRequest), sizeof(PresentationFrame),
                     sizeof(GSTransferCommand), sizeof(GSTransferSnapshot)};
    char err[256] = {};
    Pair p;
    p.cpu = std::make_unique<GSCpuBackend>();
    p.gpu.reset(ps2x_gs_gpu_create(&abi, &makeCpu, err, sizeof(err)));
    if (!p.gpu)
    {
        std::printf("create failed: %s\n", err);
        return 2;
    }
    p.cpu->Initialize(p.cpuMem.data(), kVram);
    p.gpu->Initialize(p.gpuMem.data(), kVram);
    std::mt19937 rng(1234);

    // --- uploads (layouts must match byte for byte) ---
    {
        // Exercise two full 15-bit IMAGE loops and a final short loop in a
        // single upload. Keep the subsequent test sequence reproducible.
        std::mt19937 largeRng(0x7fffu);
        upload(p, GS_PSM_CT32, 0x0000, 10, 0, 0, 640, 448, largeRng, 640u * 448u * 4u);
        p.diff("upload CT32 across IMAGE loop limits", true);
    }
    upload(p, GS_PSM_CT32, 0x0000, 10, 0, 0, 640, 448, rng, 4096);
    p.diff("upload CT32 640x448", true);
    upload(p, GS_PSM_CT32, 0x2000, 4, 13, 7, 76, 33, rng, 1000); // odd chunking -> carry + HWREG
    p.diff("upload CT32 76x33 odd chunks", true);
    {
        const auto d24 = upload(p, GS_PSM_CT24, 0x2800, 2, 0, 0, 64, 32, rng, 4096);
        uint32_t badCpu = 0, badGpu = 0;
        for (uint32_t y = 0; y < 32; ++y)
            for (uint32_t x = 0; x < 64; ++x)
            {
                const size_t o = (size_t(y) * 64 + x) * 3;
                const uint32_t e = d24[o] | (d24[o + 1] << 8) | (d24[o + 2] << 16);
                badCpu += (p.cpu->ReadVram(GS_PSM_CT32, 0x2800, 2, x, y) & 0xFFFFFFu) != e;
                badGpu += (p.gpu->ReadVram(GS_PSM_CT32, 0x2800, 2, x, y) & 0xFFFFFFu) != e;
            }
        std::printf("  CT24 pixels wrong vs source: cpu %u gpu %u (of 2048; the CPU drops 24-bit pixels split across UploadImage calls)\n",
                    badCpu, badGpu);
        g_failures += badGpu != 0u ? 1 : 0;
    }
    p.diff("upload CT24 64x32 (GPU checked vs source)", false);
    upload(p, GS_PSM_CT16, 0x3000, 4, 0, 0, 256, 64, rng, 4096);
    p.diff("upload CT16 256x64", true);
    upload(p, GS_PSM_CT16S, 0x3400, 2, 8, 8, 64, 64, rng, 4096);
    p.diff("upload CT16S 64x64", true);
    upload(p, GS_PSM_T8, 0x3800, 2, 0, 0, 128, 128, rng, 4096);
    p.diff("upload T8 128x128", true);
    upload(p, GS_PSM_T4, 0x3C00, 2, 0, 0, 128, 128, rng, 4096);
    p.diff("upload T4 128x128", true);
    upload(p, GS_PSM_T8H, 0x0000, 10, 0, 0, 64, 32, rng, 4096);
    p.diff("upload T8H 64x32 (into CT32 fb)", true);
    upload(p, GS_PSM_Z32, 0x2C00, 2, 0, 0, 64, 32, rng, 4096);
    p.diff("upload Z32 64x32", true);

    // CLUT: 256 x CT32 entries as a 16x16 block at 0x3E00
    upload(p, GS_PSM_CT32, 0x3E00, 1, 0, 0, 16, 16, rng, 4096);
    p.diff("upload CLUT CT32 16x16", true);

    // --- local->local ---
    {
        GSTransferCommand cmd{};
        cmd.bitbltbuf = {0x3800, 2, GS_PSM_T8, 0x1000, 2, GS_PSM_T8};
        cmd.trxreg = {128, 64};
        cmd.direction = 2;
        p.both([&](GSRasterBackend &b) { b.BeginTransfer(cmd); });
        p.diff("local->local T8 128x64", true);
    }

    // --- draws ---
    {
        GSPrimitiveBatch b{};
        b.state = baseState(0, 10, GS_PSM_CT32);
        b.state.prim.type = GS_PRIM_SPRITE;
        b.vertexCount = 2;
        b.vertices[0] = vtx(10, 20, 0, 0x11, 0x22, 0x33, 0x44);
        b.vertices[1] = vtx(200, 100, 0, 0x55, 0x66, 0x77, 0x80);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        p.diff("flat sprite CT32", true);
    }
    {
        GSPrimitiveBatch b{};
        b.state = baseState(0, 10, GS_PSM_CT32);
        b.state.prim.type = GS_PRIM_TRIANGLE;
        b.state.prim.iip = true;
        b.vertexCount = 3;
        b.vertices[0] = vtx(300.5f, 50.25f, 0, 255, 0, 0, 128);
        b.vertices[1] = vtx(500.0f, 300.0f, 0, 0, 255, 0, 128);
        b.vertices[2] = vtx(250.0f, 400.75f, 0, 0, 0, 255, 128);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        p.diff("gouraud triangle CT32", false);
    }
    {
        // T8 texture with CT32 CLUT, decal, point sampling, UV coordinates.
        GSTex0Reg t{};
        t.tbp0 = 0x3800; t.tbw = 2; t.psm = GS_PSM_T8; t.tw = 7; t.th = 7; t.tcc = 1; t.tfx = 1;
        t.cbp = 0x3E00; t.cpsm = GS_PSM_CT32; t.csm = 0; t.csa = 0; t.cld = 1;
        GSTexClutReg tc{};
        p.both([&](GSRasterBackend &be) { be.LoadClut(t, tc); });
        GSPrimitiveBatch b{};
        b.state = baseState(0, 10, GS_PSM_CT32);
        t.cld = 0;
        b.state.context.tex0 = t;
        b.state.context.clamp = 1 | (1 << 2); // clamp both
        b.state.prim.type = GS_PRIM_SPRITE;
        b.state.prim.tme = true;
        b.state.prim.fst = true;
        b.state.textureWidth = 128;
        b.state.textureHeight = 128;
        b.vertexCount = 2;
        b.vertices[0] = vtx(0, 200, 0, 128, 128, 128, 128);
        b.vertices[1] = vtx(128, 328, 0, 128, 128, 128, 128);
        b.vertices[0].u = 0; b.vertices[0].v = 0;
        b.vertices[1].u = 128 * 16; b.vertices[1].v = 128 * 16;
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        for (uint32_t u = 0; u < 4; ++u)
        {
            const uint32_t idx = p.cpu->ReadVram(GS_PSM_T8, 0x3800, 2, u, 0);
            const uint32_t cx = (idx & 7u) | ((idx & 0x10u) ? 8u : 0u), cy = ((idx >> 5) * 2u) | ((idx & 8u) ? 1u : 0u);
            std::printf("  tex(%u,0) idx %02X clut(csm1) %08X | fb cpu %08X gpu %08X\n", u, idx,
                        p.cpu->ReadVram(GS_PSM_CT32, 0x3E00, 1, cx, cy), p.cpu->ReadVram(GS_PSM_CT32, 0, 10, u, 200),
                        p.gpu->ReadVram(GS_PSM_CT32, 0, 10, u, 200));
        }
        p.diff("textured sprite T8+CLUT decal", true);
    }
    {
        GSPrimitiveBatch b{};
        b.state = baseState(0, 10, GS_PSM_CT32);
        b.state.prim.type = GS_PRIM_SPRITE;
        b.state.prim.abe = true;
        b.state.context.alpha = 0x44; // (Cs - Cd) * As + Cd
        b.vertexCount = 2;
        b.vertices[0] = vtx(100, 150, 0, 200, 100, 50, 0x40);
        b.vertices[1] = vtx(400, 260, 0, 200, 100, 50, 0x40);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        p.diff("alpha-blended sprite", true);
    }
    {
        // Z buffer: far quad then a nearer one, GEQUAL with Z write.
        GSPrimitiveBatch b{};
        b.state = baseState(0, 10, GS_PSM_CT32);
        b.state.context.zbuf = {0x100, uint8_t(GS_PSM_Z32), false};
        b.state.context.test = (1ull << 16) | (2ull << 17); // ZTE, GEQUAL
        b.state.prim.type = GS_PRIM_SPRITE;
        b.vertexCount = 2;
        b.vertices[0] = vtx(0, 0, 0x1000, 255, 255, 255, 128);
        b.vertices[1] = vtx(640, 448, 0x1000, 255, 255, 255, 128);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        b.vertices[0] = vtx(50, 50, 0x0800, 255, 0, 255, 128); // farther: rejected
        b.vertices[1] = vtx(150, 150, 0x0800, 255, 0, 255, 128);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        b.vertices[0] = vtx(60, 60, 0xFFFFFFFFu, 0, 255, 255, 128); // nearest
        b.vertices[1] = vtx(160, 160, 0xFFFFFFFFu, 0, 255, 255, 128);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        p.diff("Z32 GEQUAL sprites", true);
    }
    {
        GSContext c{};
        c.frame = {0, 10, GS_PSM_CT32, 0u};
        c.scissor = {0, 639, 0, 447};
        c.zbuf = {0x100, uint8_t(GS_PSM_Z32), false};
        const bool rc = p.cpu->ClearFramebuffer(c, 0x80402010u), rg = p.gpu->ClearFramebuffer(c, 0x80402010u);
        if (rc != rg) { std::printf("ClearFramebuffer return differs\n"); ++g_failures; }
        p.diff("ClearFramebuffer CT32", true);
    }
    {
        // Draw something after the clear, then read it back through local->host (PSMCT32 and PSMT4).
        GSPrimitiveBatch b{};
        b.state = baseState(0, 10, GS_PSM_CT32);
        b.state.prim.type = GS_PRIM_SPRITE;
        b.vertexCount = 2;
        b.vertices[0] = vtx(32, 32, 0, 9, 8, 7, 6);
        b.vertices[1] = vtx(96, 64, 0, 9, 8, 7, 6);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        for (int k = 0; k < 2; ++k)
        {
            GSTransferCommand cmd{};
            cmd.bitbltbuf = k == 0 ? GSBitBltBuf{0, 10, GS_PSM_CT32, 0, 0, 0} : GSBitBltBuf{0x3C00, 2, GS_PSM_T4, 0, 0, 0};
            cmd.trxpos = {16, 16, 0, 0, 0};
            cmd.trxreg = {96, 64};
            cmd.direction = 1;
            std::vector<uint8_t> a(96 * 64 * 4), g(96 * 64 * 4);
            uint32_t na = 0, ng = 0;
            p.cpu->BeginTransfer(cmd);
            p.gpu->BeginTransfer(cmd);
            na = p.cpu->ConsumeLocalToHostBytes(a.data(), uint32_t(a.size()));
            ng = p.gpu->ConsumeLocalToHostBytes(g.data(), uint32_t(g.size()));
            const bool same = na == ng && std::memcmp(a.data(), g.data(), na) == 0 && na != 0;
            g_failures += same ? 0 : 1;
            std::printf("%-44s %s  %u/%u bytes\n", k == 0 ? "local->host CT32 96x64" : "local->host T4 96x64",
                        same ? "ok  " : "FAIL", na, ng);
        }
    }
    {
        const uint32_t rc = p.cpu->ReadVram(GS_PSM_CT32, 0, 10, 40, 40), rg = p.gpu->ReadVram(GS_PSM_CT32, 0, 10, 40, 40);
        g_failures += rc == rg ? 0 : 1;
        std::printf("%-44s %s  cpu %08X gpu %08X\n", "ReadVram CT32 (40,40)", rc == rg ? "ok  " : "FAIL", rc, rg);
        p.both([&](GSRasterBackend &be) { be.WriteVram(GS_PSM_CT32, 0, 10, 41, 41, 0xDEADBEEFu); });
        p.diff("WriteVram CT32 (41,41)", true);
        GSPrimitiveBatch b{};
        b.state = baseState(0, 10, GS_PSM_CT32);
        b.state.prim.type = GS_PRIM_SPRITE;
        b.state.prim.abe = true;
        b.state.context.alpha = 0x44;
        b.vertexCount = 2;
        b.vertices[0] = vtx(40, 40, 0, 0, 0, 0, 0x00); // As=0 -> keeps destination (incl. the poked pixel)
        b.vertices[1] = vtx(44, 44, 0, 0, 0, 0, 0x00);
        p.both([&](GSRasterBackend &be) { be.Submit(b); });
        p.diff("draw after WriteVram (GPU saw the poke)", true);
    }
    {
        GSPresentationRequest r{};
        r.pmode = 1 | (1ull << 5); // EN1, MMOD=1 (ALP)
        r.smode2 = 1;
        r.dispfb1 = 0 | (10ull << 9);
        r.display1 = (639ull * 4) << 32 | (447ull << 44) | (3ull << 23);
        r.contextFrames[0] = {0, 10, GS_PSM_CT32, 0};
        PresentationFrame a = p.cpu->Present(r), g = p.gpu->Present(r);
        const bool same = a.width == g.width && a.height == g.height && a.pixels == g.pixels && !a.pixels.empty();
        g_failures += same ? 0 : 1;
        std::printf("%-44s %s  %ux%u vs %ux%u\n", "Present", same ? "ok  " : "FAIL", a.width, a.height, g.width, g.height);
    }

    checkDisplayMirror(p);
    std::printf("\n%s (%d failures)\n", g_failures ? "SELFTEST FAILED" : "SELFTEST PASSED", g_failures);
    if (doBench)
    {
        bench(*p.cpu, "cpu");
        bench(*p.gpu, "gpu");
        bench(*p.gpu, "gpu"); // second pass: pipelines compiled
    }
    p.gpu.reset();
    return g_failures ? 1 : 0;
}
