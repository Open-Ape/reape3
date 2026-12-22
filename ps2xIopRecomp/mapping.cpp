#include "machine.hpp"
#include <algorithm>

namespace iop {
void Machine::retireKernel(Cycle keep) {
    clock.cancel();
    starting.reset();
    bus.retireKernel();
    updated = false;
    std::erase_if(instances, [keep](const Instance& block) {
        return block.base < romBase.value && block.generation != keep;
    });
    if (keep)
        for (auto& block : instances)
            if (block.generation == keep)
                block.epoch = clock.epoch();
}

void Machine::hardReset() {
    bus.resetHardware();
    retireKernel();
    const auto now = cpu.cycles;
    cpu = Cpu{};
    cpu.cycles = now;
    cpu.pc = 0xbfc00000;
    cpu.cop[12] = 0x400000;
    nextSlot.reset();
    nextLoad.reset();
    cause = badAddress = unavailable = written = operand = 0;
}

bool Machine::mapRom(const Image& image, ImageOffset offset, std::string_view key, RomRole role) {
    if (key.empty() || image.key != key || (offset.bytes & 3) || offset.bytes >= romSize ||
        image.words > (romSize - offset.bytes) / 4 || image.entries.empty() ||
        image.entries.size() > image.words || !image.patches.empty())
        return false;
    const GuestAddr begin{romBase.value + offset.bytes};
    for (const auto& instance : instances)
        if (begin.value < instance.base + 4 * instance.image->words &&
            instance.base < begin.value + 4 * image.words)
            return false;
    if (!bus.peek(begin.value) || (role == RomRole::boot && bootEntry) || (image.entry & 3) ||
        image.entry / 4 >= image.entries.size() || !image.entries[image.entry / 4])
        return false;
    // The entire pinned ROM is immutable. No extracted copy or shadow guest code.
    instances.push_back({&image, begin.value, {}, 0, ++generation});
    if (role == RomRole::boot)
        bootEntry = GuestAddr{begin.value + image.entry};
    return true;
}

bool Machine::expect(const Image& image, std::span<const Word> payload, std::string_view key,
                     ModuleSource origin) {
    if (image.key != key || key.empty() || payload.size() != image.words || image.words > 0x80000 ||
        image.entries.size() > image.words || (image.entry & 3) || image.entry / 4 >= image.entries.size())
        return false;
    candidates.push_back({&image, {payload.begin(), payload.end()}, origin});
    return true;
}

// The transfer must actually retire, including the delay slot. A matching
// destination or a stale return address alone cannot change kernel identity.
bool Machine::completeCall(Word owner) {
    const auto* loader = locate(owner);
    if (!loader || loader->image != handoff->loader || physical(owner) - loader->base != handoff->call.bytes)
        return true;
    const auto* kernel = handoff->kernel;
    if (cpu.pc != handoff->entry.value || cpu.r[31] != owner + 8 || loader->image->key != kernel->key)
        return false;
    const auto candidate = std::ranges::find(candidates, kernel, &Candidate::image);
    return candidate != candidates.end() && candidate->origin == ModuleSource::update &&
           kernel->entries[kernel->entry / 4] &&
           install(*candidate, physical(cpu.pc) - kernel->entry, loader);
}

// An observed transfer into a module start can attach an existing translation.
// Compare against the entire initialized image, allowing only linker metadata
// and jumps to matching, currently mapped export slots to have changed.
bool Machine::install(const Candidate& candidate, Word base, const Instance* keep) {
    const auto& image = *candidate.image;
    if ((base & 3) || base >= 0x200000 || image.words > (0x200000 - base) / 4)
        return false;
    for (const auto& other : instances)
        if ((!keep || keep == &other) && base < other.base + other.expected.size() * 4 &&
            other.base < base + image.words * 4)
            return false;

    auto expected = candidate.source;
    for (const auto& patch : image.patches) {
        const Word index = patch.offset / 4;
        if (index >= image.words || patch.low / 4 >= image.words)
            return false;
        auto value =
            relocated({patch.kind, expected[index], candidate.source[patch.low / 4]}, base, patch.offset);
        if (!value)
            return false;
        expected[index] = *value;
    }
    for (Word i = 0; i < image.words; ++i) {
        const Word addr = base + 4 * i;
        auto actual = bus.peek(addr);
        if (!actual)
            return false;
        if (*actual == expected[i])
            continue;
        if (keep)
            return false; // The new kernel cannot borrow links or metadata from the old one.
        const auto offset = 4 * i;
        if (std::ranges::find(image.metadata, offset) != image.metadata.end())
            continue;
        if (!linked(image, base, offset, *actual))
            return false;
    }
    if (keep) {
        // Complete all allocations before invalidating the previous mappings.
        const auto loader = keep->generation;
        instances.reserve(instances.size() + 1);
        retireKernel(loader);
        updated = true;
    }
    instances.push_back({&image, base, std::move(expected), clock.epoch(), ++generation});
    return true;
}

bool Machine::attachCopy(const Copy& copy) {
    const auto& code = *copy.code;
    const Word base = copy.destination.value;
    if (code.key != copy.source->key || code.words != code.entries.size() || (base & 3) ||
        (copy.from.bytes & 3) || base >= 0x200000 || code.words > (0x200000 - base) / 4)
        return false;
    const auto origin = std::ranges::find(instances, copy.source, &Instance::image);
    const Word start = copy.from.bytes / 4;
    if (origin == instances.end() || start > origin->image->entries.size() ||
        code.words > origin->image->entries.size() - start)
        return false;
    std::vector<Word> expected(code.words);
    for (Word i = 0; i < code.words; ++i) {
        const Word pos = start + i;
        const auto original = bus.peek(origin->base + pos * 4);
        if (!original || !origin->image->entries[pos] ||
            (origin->base < romBase.value && *original != origin->expected[pos]))
            return false;
        expected[i] = *original;
    }
    for (const auto offset : copy.loads) {
        if ((offset.bytes & 3) || offset.bytes / 4 >= code.words || copy.table > 65535)
            return false;
        expected[offset.bytes / 4] = (expected[offset.bytes / 4] & 0xffff0000) | copy.table;
    }
    for (Word i = 0; i < code.words; ++i)
        if (locate(base + 4 * i) || bus.peek(base + 4 * i) != expected[i] ||
            !bus.writtenBy({base + 4 * i}, {origin->base}, origin->image->entries.size()))
            return false;
    instances.push_back({&code, base, std::move(expected), clock.epoch(), ++generation});
    return true;
}

bool Machine::linked(const Image& caller, Word base, Word offset, Word word) const {
    const auto* stub = stubAt(caller, offset);
    if (!stub)
        return false;
    const auto live = [this, base, stub](Word address, const Symbol& symbol) {
        const Word header = address + symbol.header;
        const auto abi = bus.peek(header + 8);
        if (!abi)
            return false;
        if ((*abi & 65535) != symbol.version) {
            // A guest library may advertise an earlier minor at registration.
            // Require the live LOADCORE caller chain, never just a name match.
            if (symbol.import || (*abi & 0xff00) != (symbol.version & 0xff00) ||
                (*abi & 255) >= (symbol.version & 255))
                return false;
            auto client = bus.peek(header + 4);
            const Word wanted = base + stub->header;
            for (unsigned n = 0; client && *client && *client != wanted && n < 256; ++n) {
                if (*client >= 0x1ffff8 || bus.peek(*client) != 0x41e00000u)
                    return false;
                client = bus.peek(*client + 4);
            }
            if (client != wanted || bus.peek(wanted + 8) != (0x20000 | stub->version))
                return false;
        }
        return bus.peek(header + 12) == static_cast<Word>(symbol.name) &&
               bus.peek(header + 16) == static_cast<Word>(symbol.name >> 32);
    };
    if (!live(base, *stub))
        return false;
    for (const auto& provider : instances) {
        for (const auto& symbol : provider.image->symbols) {
            if (symbol.import || symbol.name != stub->name || symbol.ordinal != stub->ordinal ||
                symbol.version >> 8 != stub->version >> 8 || symbol.version < stub->version)
                continue;
            const Word target = provider.base + symbol.offset;
            if (word == (0x08000000u | (target >> 2)) && live(provider.base, symbol) &&
                bus.peek(provider.base + symbol.table) == target &&
                provider.image->entries[symbol.offset / 4])
                return true;
        }
    }
    return false;
}

const Symbol* Machine::stubAt(const Image& image, Word offset) {
    for (const auto& symbol : image.symbols)
        if (symbol.offset == offset && symbol.import)
            return &symbol;
    return nullptr;
}

const Instance* Machine::locate(Word addr) const {
    const Word p = physical(addr);
    for (const auto& block : instances)
        if ((p - block.base) / 4 < block.image->entries.size())
            return &block;
    return nullptr;
}

std::optional<Stop> Machine::resolve(Entry& entry, Observer* observer) {
    const Word p = physical(cpu.pc);
    // MODLOAD and its callbacks remain executable until the guest actually
    // transfers into the registered ROM bootstrap. Preserve guest RAM and ABI.
    if (bootEntry && p == bootEntry->value &&
        std::ranges::any_of(instances, [](const Instance& inst) { return inst.base < romBase.value; }))
        retireKernel();
    if (starting && cpu.pc == starting->caller.value) {
        // A nonresident start permits immediate reuse of its storage.
        // Only retire a verified LOADCORE start when it actually returns.
        const Word base = starting->base.value;
        if (cpu.r[2] & 1)
            std::erase_if(instances, [base](const Instance& inst) { return inst.base == base; });
        starting.reset();
    }
    auto* block = locate(p);
    if (!block && bus.inRom1(p)) {
        (void)bus.peek(p); // Report missing media before rejecting an untranslated fetch.
        return Stop::coverage;
    }
    if (!block) {
        for (const auto& copy : copies) {
            if ((p - copy.destination.value) / 4 < copy.code->words) {
                if (!attachCopy(copy))
                    return Stop::mutation;
                block = &instances.back();
                break;
            }
        }
    }
    if (!block) {
        for (const auto& candidate : candidates) {
            if (!updated && candidate.origin == ModuleSource::update)
                continue;
            if (install(candidate, p - candidate.image->entry)) {
                block = &instances.back();
                const auto* caller = locate(cpu.r[31]);
                if (caller && caller->image->name == "LOADCORE")
                    starting = Start{{block->base}, {cpu.r[31]}};
                break;
            }
        }
    }
    if (!block)
        return Stop::coverage;
    const auto offset = p - block->base;
    const auto i = offset / 4;
    const auto& image = *block->image;
    entry = image.entries[i];
    if (!entry)
        return Stop::coverage;
    const auto actual = bus.peek(p);
    if (!actual)
        return Stop::coverage;
    operand = p >= romBase.value ? *actual : block->expected[i];
    if (*actual != operand) {
        if (!linked(image, block->base, offset, *actual) || i + 1 >= image.words ||
            bus.peek(p + 4) != block->expected[i + 1])
            return Stop::mutation;
        operand = *actual;
    } else if (stubAt(image, offset)) {
        return Stop::unlinked;
    }
    if (observer && observer->stopBefore(cpu, *block))
        return Stop::observed;
    return std::nullopt;
}
} // namespace iop
