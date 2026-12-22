#pragma once
#include "machine.hpp"
#include "media.hpp"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace iop {
struct Input {
    const Image& image;
    std::string_view group;
    Word offset, size, load;
    std::string_view hash;
    Bytes fixture;
};
} // namespace iop
#include "inputs.hpp"

namespace iop {
// Profile-specific timing checks. The slim EECONF and ROM directory change
// the SIF wait and the first direct IOPBTCON2 load in ROMDRV.
struct BootTiming {
    unsigned cold, reboot;
    Cycle dvdProbeEnd;
};
inline constexpr BootTiming waits = romHash == us77001.rom0Sha256 ? BootTiming{276, 1219, 506420}
                                                                 : BootTiming{538, 1484, 505996};
inline constexpr Word iopRevision = romHash == us77001.rom0Sha256 ? 0x30 : 0x1f;

struct Media {
    Lease rom, disc;
    std::optional<Lease> dvd;
    std::chrono::sys_seconds utc = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    static constexpr Word discSize = 2174091264u;
    bool mount(Bus& bus) const {
        constexpr auto model = romHash == us77001.rom0Sha256 ? MechaCon::us77001 : MechaCon::unknown;
        constexpr auto processor = romHash == us77001.rom0Sha256 ? EeModel::mChassis : EeModel::legacy;
        return bus.mount(rom.image(), dvd ? dvd->image() : Bytes{}, {model, utc}, processor);
    }
    Bytes source(const Input& input) const {
        if (!input.fixture.empty())
            return input.fixture;
        return (input.group == "rom" ? rom : disc).slice(input.offset, input.size);
    }
};

void require(bool valid, const char* message) {
    if (!valid)
        throw std::runtime_error(message);
}

void prepare(Machine& m, const Media& media) {
    require(media.mount(m.bus), "ROM lease");
    for (const auto& input : inputs) {
        auto bytes = media.source(input);
        verify(bytes, input.hash);
        if (&input.image == &RESET || &input.image == &IOPBOOT) {
            require(m.mapRom(input.image, ImageOffset{input.offset}, buildKey,
                             &input.image == &IOPBOOT ? RomRole::boot : RomRole::resident),
                    "ROM entry");
        } else {
            std::vector<Word> payload(input.image.words);
            require(input.load + payload.size() * 4 <= bytes.size(), "text extent");
            std::memcpy(payload.data(), bytes.data() + input.load, payload.size() * 4);
            const auto origin = input.group == "update" ? ModuleSource::update : ModuleSource::resident;
            require(m.expect(input.image, payload, buildKey, origin), "IRX input");
        }
    }
    static constexpr ImageOffset loads[] = {{0x28}, {0x68}};
    m.allowCopy(EXCEPMAN, VECTORS, {0x40}, {0x5a0}, loads, 0x440);
    m.allowUpdate(UDNL, {0xa68}, UPD_SYSMEM, {0x890});
    m.cpu.pc = 0xbfc00000;
    m.cpu.cop[12] = 0x400000;
    m.cpu.cop[15] = iopRevision;
}

void checkDvdProbe(const Machine& m, const Media& media) {
    const auto* block = m.locate(m.bus.pc);
    require(media.dvd && m.cpu.cycles == waits.dvdProbeEnd && block && block->image == &ROMDRV &&
                m.bus.pc - block->base == 0x564 && m.cpu.load &&
                !std::memcmp(&m.cpu.load->value, media.dvd->slice(0, 4).data(), 4),
            "ROMDRV did not load the selected ROM1 word");
    std::cout << "ROMDRV ROM1 probe PASS\n";
}

void proof(const Media&);
} // namespace iop
int wmain(int argc, wchar_t** argv) try {
    using namespace iop;
    if (argc != 3 && argc != 4)
        throw std::runtime_error("select ROM0, disc and optional ROM1 in that order");
    std::ifstream manifest(std::filesystem::path(argv[0]).parent_path() / "manifest.txt");
    std::string token;
    if (!(manifest >> token) || token != buildKey)
        throw std::runtime_error("stale private build");
    for (const auto& input : inputs) {
        if (!(manifest >> token) || token != input.hash)
            throw std::runtime_error("mixed inputs");
    }
    if (manifest >> token)
        throw std::runtime_error("unexpected input");
    Media media{{argv[1], romSize, romHash}, {argv[2], Media::discSize, discHash}, {}};
    if (argc == 4)
        media.dvd.emplace(leaseRom1(argv[3], romHash));
    else
        std::cout << "ROMDRV ROM1 probe SKIP (no ROM1 selected)\n";
    std::cout << std::hex;
    proof(media);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 2;
}
