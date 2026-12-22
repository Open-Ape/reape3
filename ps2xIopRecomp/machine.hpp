#pragma once
#include "timeline.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace iop {

constexpr Word sx16(Word x) {
    return ((x & 65535) ^ 32768u) - 32768u;
}
enum class Fix {
    pointer,
    jump,
    upper,
    lower
};
struct Operand {
    Fix kind;
    Word original;
    Word low{};
};

// Predict the guest loader's writes. No guest memory is modified here.
constexpr std::optional<Word> relocated(Operand op, Word base, Word offset) {
    const Word x = op.original;
    switch (op.kind) {
    case Fix::pointer:
        return x + base;
    case Fix::jump: {
        const auto dest = static_cast<Cycle>((x & 0x3ffffff) << 2) + base;
        if ((dest & 3) || dest >> 28 != (static_cast<Cycle>(base) + offset + 4) >> 28)
            return {};
        return (x & 0xfc000000) | (static_cast<Word>(dest >> 2) & 0x3ffffff);
    }
    case Fix::upper:
        return (x & 0xffff0000) | (((x << 16) + sx16(op.low) + base + 0x8000) >> 16);
    case Fix::lower:
        return (x & 0xffff0000) | ((x + base) & 65535);
    }
    return {};
}

constexpr auto signed32(Word x) {
    return static_cast<std::int32_t>(x);
}

struct Branch {
    Word owner, target;
    bool taken;
    bool call{};
};

struct Load {
    Word reg, value;
    bool merge;
};

struct Cpu {
    std::array<Word, 32> cop{};
    Cpu() {
        cop[15] = 0x1f;
    }
    std::optional<Load> load;
    std::optional<Branch> slot;
    Word hi{}, lo{};
    std::array<Word, 32> r{};
    Word pc{};
    Cycle cycles{};
};

class Machine;
using Entry = void (*)(Machine&);
struct Patch {
    Word offset;
    Fix kind;
    Word low;
};
struct Symbol {
    Cycle name; // exact eight ABI bytes
    Word version, ordinal, offset, table, header;
    bool import;
};
struct Image {
    std::string_view key;
    std::span<const Entry> entries;
    std::string_view name;
    Word entry, words;
    std::span<const Patch> patches;
    std::span<const Symbol> symbols;
    std::span<const Word> metadata;
    std::span<const Word> authored;
};

enum class RomRole {
    resident,
    boot
};
enum class ModuleSource { resident, update };
struct Instance {
    const Image* image;
    Word base;
    std::vector<Word> expected;
    Cycle epoch{}, generation{};
};

enum class Stop {
    deadline,
    coverage,
    exception,
    unpredictable,
    busFault,
    mutation,
    unlinked,
    observed,
    resource,
    peerInterrupt
};

struct Observer {
    virtual ~Observer() = default;
    virtual bool stopBefore(const Cpu& cpu, const Instance& block) = 0;
};

class Machine {
    struct Candidate {
        const Image* image;
        std::vector<Word> source;
        ModuleSource origin;
    };
    std::vector<Candidate> candidates;
    struct Handoff {
        const Image* loader;
        ImageOffset call;
        const Image* kernel;
        GuestAddr entry;
    };
    std::optional<Handoff> handoff;
    bool updated{};
    bool completeCall(Word owner);
    struct Copy {
        const Image *source, *code;
        GuestAddr destination;
        ImageOffset from;
        std::span<const ImageOffset> loads;
        Word table;
    };
    std::vector<Copy> copies;
    bool attachCopy(const Copy& copy);
    bool install(const Candidate& candidate, Word base, const Instance* keep = nullptr);
    bool linked(const Image& caller, Word base, Word offset, Word word) const;
    static const Symbol* stubAt(const Image& image, Word offset);
    std::optional<Stop> resolve(Entry& entry, Observer* observer);
    std::vector<Instance> instances;
    std::optional<GuestAddr> bootEntry;
    Cycle generation{};
    void retireKernel(Cycle keep = 0);
    struct Start {
        GuestAddr base, caller;
    };
    std::optional<Start> starting;
    std::optional<Branch> nextSlot;
    std::optional<Load> nextLoad;
    Word written{}, unavailable{};

  public:
    Timeline clock;
    Cpu cpu;
    Bus bus;
    Word cause{}, badAddress{};
    void fault(Word code, Word addr) {
        cause = code;
        badAddress = addr;
    }
    void queue(Word reg, Word value, bool merge = false);
    void load(Word reg, Word address, Word size, bool sign);
    void store(Word address, Word data, Word size);
    void mergeLoad(Word reg, Word address, bool left);
    void mergeStore(Word address, Word data, bool left);
    Word operand{};
    void coprocessorFault(Word number) {
        unavailable = number;
        fault(11, 0);
    }
    void mtc0(Word reg, Word value);
    void rfe();
    Stop exception(Word code);
    void branch(bool taken, Word target, Word link = 0) {
        nextSlot = Branch{cpu.pc, taken ? target : cpu.pc + 8, taken, taken && link == 31};
        if (!cpu.slot)
            write(link, cpu.pc + 8);
    }
    void multiply(Word a, Word b, bool sign);
    void divide(Word a, Word b, bool sign);
    void checked(Word reg, Word a, Word b, bool subtract);
    void allowCopy(const Image& source, const Image& code, GuestAddr destination, ImageOffset from,
                   std::span<const ImageOffset> loads, Word table) {
        copies.push_back({&source, &code, destination, from, loads, table});
    }
    void hardReset();
    bool mapRom(const Image& image, ImageOffset offset, std::string_view key,
                RomRole role = RomRole::resident);
    bool expect(const Image& image, std::span<const Word> payload, std::string_view key,
                ModuleSource origin = ModuleSource::resident);
    void allowUpdate(const Image& loader, ImageOffset call, const Image& kernel, GuestAddr entry) {
        handoff = Handoff{&loader, call, &kernel, entry};
    }
    const Instance* locate(Word addr) const;
    Stop run(Cycle deadline, Observer* observer = nullptr);
    void write(Word reg, Word value) {
        written = reg;
        if (reg)
            cpu.r[reg] = value;
    }
};
} // namespace iop
