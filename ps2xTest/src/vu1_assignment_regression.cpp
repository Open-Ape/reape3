// Private AOT regression. Supply a locally recognized VU1 image and its entry PC.
// Run once each with AOT disabled and enabled, checking the coverage report.
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_vu1_capture.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    const auto pc = std::strtoul(argv[2], nullptr, 0);
    auto known = std::make_unique<PS2Memory>();
    auto other = std::make_unique<PS2Memory>();
    auto gs = std::make_unique<GS>();
    if ((pc & 7) || pc > PS2_VU1_CODE_SIZE - 16 || !known->initialize() || !other->initialize())
        return 2;
    gs->init(known->getGSVRAM(), PS2_GS_VRAM_SIZE, &known->gs());
    std::ifstream image(argv[1], std::ios::binary);
    if (!image.read(reinterpret_cast<char *>(known->getVU1Code()), PS2_VU1_CODE_SIZE))
        return 2;
    // Unrecognized program at the same entry: IADDIU vi1, vi0, 7 and E with a delay slot.
    const uint32_t code[] = {0x10010007u, 0x400002ffu, 0x8000033cu, 0x000002ffu};
    std::memcpy(other->getVU1Code() + pc, code, sizeof(code));
    auto a = std::make_unique<VU1Interpreter>();
    auto b = std::make_unique<VU1Interpreter>();
    auto run = [&](VU1Interpreter &vu, PS2Memory &mem) {
        vu.reset();
        vu.execute(mem.getVU1Code(), PS2_VU1_CODE_SIZE, mem.getVU1Data(), PS2_VU1_DATA_SIZE,
                   *gs, &mem, static_cast<uint32_t>(pc), 0, 0, 65536);
    };
    run(*b, *other);
    run(*a, *known);
    *a = *b;
    run(*a, *other);
    vu1ReportAotCoverage();
    std::fprintf(stderr, "VI1 = %d / %d, cycles = %llu / %llu\n",
                 a->state().vi[1], b->state().vi[1],
                 static_cast<unsigned long long>(a->state().cycles),
                 static_cast<unsigned long long>(b->state().cycles));
    return b->state().vi[1] == 7 && std::memcmp(&a->state(), &b->state(), sizeof(VU1State)) == 0 ? 0 : 1;
}
