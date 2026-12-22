// Reduced private boot fixture only. No firmware functions are supplied by the host.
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
constexpr Word params = 0x100000, list = params + 64, bootstrap = 0x120000;

void put(Bus& bus, Word address, Bytes bytes) {
    for (std::size_t i = 0; i < bytes.size(); i += 4) {
        Word value{};
        std::memcpy(&value, bytes.data() + i, (std::min)(sizeof(value), bytes.size() - i));
        if (!bus.store(address + static_cast<Word>(i), value))
            throw std::runtime_error("bad staging range");
    }
}

struct Media {
    Lease rom, disc;
    Bytes source(const Input& input) const {
        if (!input.fixture.empty())
            return input.fixture;
        return (input.group == "rom" ? rom : disc).slice(input.offset, input.size);
    }
};

enum class Trial {
    normal,
    absentIntr,
    omittedCode,
    rejectedProbe,
    badFixup
};

void start(Machine& m, const Media& media, Word initial, Trial trial) {
    Word count = 0;
    for (const auto& input : inputs) {
        const auto bytes = media.source(input);
        verify(bytes, input.hash);
        const auto& image = input.image;
        if (trial == Trial::absentIntr && &image == &INTRMANI)
            continue;
        if (bytes.size() > 0x4000 || input.load + image.words * 4 > bytes.size())
            throw std::runtime_error("bad input extent");
        std::vector<Word> payload(image.words);
        std::memcpy(payload.data(), bytes.data() + input.load, image.words * 4);
        if (!(trial == Trial::omittedCode && &image == &SIFMAN) && !m.expect(image, payload, buildKey))
            throw std::runtime_error("stale code");
        if (&image == &BOOT) {
            put(m.bus, bootstrap, bytes.subspan(input.load, image.words * 4));
        } else {
            Word addr = params + 0x1000 + count * 0x4000;
            put(m.bus, addr, bytes);
            m.bus.store(list + 4 * count++, addr);
        }
    }
    // PS2SDK ResetData / PS2tek lc_params. 2 MiB, no command.
    Word header[] = {2, 0, 0, initial, params, 0x30000, count, list};
    for (Word i = 0; i < std::size(header); ++i)
        m.bus.store(params + i * 4, header[i]);
    m.cpu.r[16] = initial + 48;
    m.cpu.r[17] = params;
    m.cpu.r[29] = 0x1ff000;
    m.cpu.pc = bootstrap;
}

void require(bool valid, const char* message) {
    if (!valid)
        throw std::runtime_error(message);
}

struct Monitor final : Observer {
    Word last{}, caller{}, base{}, clientSp{}, clientBase{};
    unsigned int phase{};
    bool refused{};
    Word registrationResult{}, enableResult{};
    // Every cross-image edge has a specific call site AND destination.
    struct Edge {
        const Image* image;
        Word offset, returnOffset;
    };
    static constexpr Edge required[] = {{&LOADCORE, 0x938, 0x78},  {&SIFMAN, 0x148, 0x14},
                                        {&INTRMANI, 0x148, 0x520}, {&INTRMANI, 0x458, 0x528},
                                        {&INTRMANI, 0x348, 0x1e4}, {&INTRMANI, 0x374, 0x1f8}};

    bool stopBefore(const Cpu& cpu, const Instance& block) override {
        const Word off = physical(cpu.pc) - block.base;
        const auto* module = block.image;
        if (module == &SIFMAN) {
            base = block.base;
            if (off == 0x7c && !phase)
                refused = true;
            if (off == 0x520)
                registrationResult = cpu.r[2];
            if (off == 0x528)
                enableResult = cpu.r[2];
        }
        if (module == &CLIENT && !caller) {
            caller = cpu.r[31];
            clientSp = cpu.r[29];
            clientBase = block.base;
        }
        if (last != block.base) {
            const auto before = phase;
            last = block.base;
            if (phase < std::size(required)) {
                const auto& edge = required[phase];
                const Word origin = phase == 1 ? clientBase : base;
                if (module == edge.image && off == edge.offset && origin &&
                    physical(cpu.r[31]) == origin + edge.returnOffset)
                    ++phase;
            }
            if (before < std::size(required) || module == &CLIENT || module == &LOADCORE)
                std::cout << "edge " << cpu.cycles << " " << module->name << " base=" << last << " +" << off
                          << " gp=" << cpu.r[28] << " ra=" << cpu.r[31] << "\n";
        }
        return caller && cpu.pc == caller && module == &LOADCORE;
    }
};

constexpr Word ms = 0x1000f220, sm = 0x1000f230, ready = 0x10000;
constexpr Cycle toggle = 0x25a000;

void checkBus(const Machine& m, Word base, Word other) {
    unsigned int polls = 0, progress = 0;
    bool probe = false, mode = false;
    require(m.bus.events.size() < Bus::traceLimit, "bus trace overflow");
    for (const auto& event : m.bus.events) {
        const auto [cycle, pc, address, mask, value, write, channel] = event;
        require(channel == -1, "unexpected G1 DMA payload");
        const Word offset = physical(pc) - base;
        std::cout << "bus " << cycle << " pc=" << pc << (write ? " W " : " R ") << address << " mask=" << mask
                  << " value=" << value << "\n";
        if (!write && offset == 0x24 && address == 0xbf801450)
            mode = !(value & 8);
        if (!write && offset == 0x44 && address == 0xbd000060)
            probe = value == 0;
        if (!write && address == 0xbd000020 && cycle < toggle) {
            require(value == other, "unexpected early MSFLG");
            ++polls;
        }
        if (!write)
            continue;
        if (address == 0xbf801534) {
            require(!progress && cycle >= toggle && offset == 0x310 && mask == 0xffff && value == 0x20,
                    "wrong SIF1 BCR");
            ++progress;
        } else if (address == 0xbf801538 && value) {
            require(progress == 1 && offset == 0x314 && mask == ~0u && value == 0x41000300,
                    "wrong SIF1 start");
            ++progress;
        } else if (address == 0xbd000030 && (value & ready)) {
            require(progress == 2 && offset == 0x220 && value == ready, "wrong SMFLG");
            ++progress;
        }
    }
    require(mode && probe && m.bus.peek(0xbf801574) == 0x40000u && m.bus.peek(0xbf8010f4) == 0x800000u &&
                m.bus.peek(0xbf801074) == 8u,
            "missing PS2 probe or interrupt enable");
    require(polls >= 3 && progress == 3, "incomplete handshake");
    std::cout << "ordered handshake polls=" << polls << "\n";
}

std::vector<Transaction> positive(const Media& media, Word initial, Word slice, Word other) {
    Machine m;
    Monitor trace;
    start(m, media, initial, Trial::normal);
    m.bus.enableTrace();
    require(m.bus.eeWrite(ms, other), "EE flag write");
    std::cout << "layout=" << initial << " budget=" << slice << " EE flags=" << other << "\n";
    unsigned int held = 0;
    while (m.cpu.cycles < toggle) {
        require(m.run((std::min)(toggle, m.cpu.cycles + slice), &trace) == Stop::deadline,
                "unexpected stop before peer");
        if (trace.phase == std::size(trace.required)) {
            ++held;
            require(!m.bus.eeRead(sm).value() && !m.bus.peek(0xbf801538).value(), "completed without peer");
        }
    }
    require(held >= 3 && trace.caller && !trace.registrationResult && !trace.enableResult,
            "missing linked interrupt calls or polling budgets");
    std::cout << "peer ready at=" << m.cpu.cycles << " waiting budgets=" << held << "\n";
    require(m.bus.eeWrite(ms, ready), "EE ready write");
    Stop status = Stop::deadline;
    while (status == Stop::deadline && m.cpu.cycles < toggle + 4096)
        status = m.run(m.cpu.cycles + slice, &trace);
    require(status == Stop::observed && m.cpu.r[29] == trace.clientSp, "no real client return");
    checkBus(m, trace.base, other);
    const Word results[] = {other | ready, (other & ~0x20u) | ready, ready, ready | 0x400};
    for (Word j = 0; j < 4; ++j) {
        require(m.bus.peek(trace.clientSp - 28 + 4 * j) == results[j], "wrong guest flag result");
        std::cout << "sifman " << std::dec << j + 21 << std::hex << " result=" << results[j] << "\n";
    }
    require(m.bus.eeRead(ms) == results[1] && m.bus.eeRead(sm) == results[3], "wrong peer flags");
    require(m.bus.eeWrite(sm, ready) && m.bus.eeRead(sm) == 0x400u, "wrong EE mask clear");
    std::cout << "returned to LOADCORE cycle=" << m.cpu.cycles << "\n";
    return m.bus.events;
}

void negative(const Media& media, Trial trial, const char* name) {
    std::cout << "negative " << name << "\n";
    Machine m;
    Monitor trace;
    if (trial == Trial::rejectedProbe)
        m.bus = Bus(0x1000);
    start(m, media, 0x800, trial);
    require(m.bus.eeWrite(ms, ready), "negative peer setup");
    if (trial == Trial::badFixup) {
        while (m.cpu.pc != 0x830 + SYSMEM.entry && m.cpu.cycles < 0x4000)
            require(m.run(m.cpu.cycles + 1) == Stop::deadline, "bad fixture start");
        const Word address = 0x830 + SYSMEM.patches.front().offset;
        require(m.cpu.pc == 0x830 + SYSMEM.entry && m.bus.store(address, m.bus.peek(address).value() ^ 1u),
                "fixup injection");
    }
    const Stop status = m.run(0x260000, &trace);
    std::cout << "rejected " << name << " status=" << static_cast<int>(status) << " pc=" << m.cpu.pc
              << " cycle=" << m.cpu.cycles << " phase=" << trace.phase << " refused=" << trace.refused
              << "\n";
    require(!trace.caller && status != Stop::observed && !m.bus.eeRead(sm).value(),
            "negative unexpectedly completed");
    if (trial == Trial::badFixup || trial == Trial::omittedCode)
        require(status == Stop::coverage, "wrong missing-code stop");
    if (trial == Trial::rejectedProbe || trial == Trial::absentIntr) {
        const auto* block = m.locate(m.cpu.pc);
        require(status == Stop::deadline && block && block->image == &LOADCORE && !trace.phase,
                "unexpected rejection path");
        if (trial == Trial::rejectedProbe)
            require(trace.refused, "failed probe not reached");
        else
            require(!trace.base, "SIFMAN ran without INTRMANI");
    }
}

void controls(const Media& media) {
    negative(media, Trial::absentIntr, "missing INTRMANI");
    negative(media, Trial::rejectedProbe, "BD6 probe");
    negative(media, Trial::badFixup, "damaged fixup");
    negative(media, Trial::omittedCode, "omitted SIFMAN code");
    try {
        auto changed = std::string(inputs[0].hash);
        changed[0] = changed[0] == '0' ? '1' : '0';
        verify(media.source(inputs[0]), changed);
    } catch (const std::runtime_error& error) {
        require(std::string_view(error.what()) == "input digest mismatch", "unexpected hash error");
        std::cout << "rejected stale input digest\n";
        return;
    }
    throw std::runtime_error("digest mismatch accepted");
}
} // namespace iop

int wmain(int argc, wchar_t** argv) try {
    using namespace iop;
    if (argc != 3)
        throw std::runtime_error("select ROM0 and disc");
    std::ifstream manifest(std::filesystem::path(argv[0]).parent_path() / "manifest.txt");
    std::string token;
    if (!(manifest >> token) || token != buildKey)
        throw std::runtime_error("stale private build");
    for (const auto& input : inputs) {
        if (!(manifest >> token) || token != input.hash)
            throw std::runtime_error("mixed inputs");
        std::cout << input.image.name << " sha256=" << token << "\n";
    }
    Media media{{argv[1], 4194304, romHash}, {argv[2], 2174091264u, discHash}};
    std::cout << std::hex;
    const auto reference = positive(media, 0x800, 256, 0x28);
    const auto sliced = positive(media, 0x800, 1, 0x28);
    require(reference == sliced, "bus trace changed with budget");
    positive(media, 0x1800, 1, 0x2021);
    controls(media);
    std::cout << "G1 PASS\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 2;
}
