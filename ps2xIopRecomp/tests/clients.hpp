#pragma once
// Independent kernel ABI test. Never changes RESET, boot configuration or retail code.
namespace iop {
void stage(Bus& bus, Word addr, Bytes bytes) {
    for (size_t i = 0; i < bytes.size(); i += 4) {
        Word w{};
        std::memcpy(&w, bytes.data() + i, (std::min)(sizeof w, bytes.size() - i));
        require(bus.store(addr + static_cast<Word>(i), w), "fixture staging");
    }
}
void kernelFixture(Machine& m, const Media& media, const Image& program = WORKERS) {
    prepare(m, media);
    constexpr Word params = 0x100000, list = params + 64, client = 0x110000, start = 0x120000;
    std::vector<const Image*> order{&SYSMEM, &LOADCORE, &EXCEPMAN, &INTRMANI, &SSBUSC, &DMACMAN,
                                    &TIMEMANI, &SYSCLIB, &HEAPLIB, &THREADMAN, &VBLANK, &IOMAN,
                                    &MODLOAD, &ROMDRV, &STDIO};
    if (&program == &DISCTEST)
        order.push_back(&CDVDMAN);
    order.push_back(&program);
    for (const auto& in : inputs) {
        if (&in.image == &FIXTURE)
            stage(m.bus, start, in.fixture.subspan(in.load, in.image.words * 4));
        if (&in.image == &program)
            stage(m.bus, client, in.fixture);
        for (Word i = 0; i < std::size(order); ++i) {
            if (&in.image == order[i])
                require(m.bus.store(list + 4 * i, in.fixture.empty() ? 0xbfc00000 + in.offset : client),
                        "boot list");
        }
    }
    Word header[] = {2, 0, 0, 0x800, params, 0x30000, static_cast<Word>(std::size(order)), list};
    for (Word i = 0; i < std::size(header); ++i)
        require(m.bus.store(params + 4 * i, header[i]), "fixture header");
    m.cpu.r[16] = 0x830;
    m.cpu.r[17] = params;
    m.cpu.r[29] = 0x1ff000;
    m.cpu.cop[12] = 0;
    m.cpu.pc = start;
}

constexpr Cycle discDeadline = 0xa5000;
void checkDiscClient(const Machine& m, const Media& media, bool mounted) {
    const auto* block = m.locate(m.cpu.pc);
    if (!block || block->image != &DISCTEST)
        throw std::runtime_error("disc client stopped outside fixture");
    const Word data = block->base + 0x1000;
    const auto read = [&](Word off) { return m.bus.peek(data + off).value(); };
    std::cout << "CDVDMAN init " << read(0) << " read " << read(4) << " sync " << read(8)
              << " error " << read(12) << "\n";
    // sceCdRead accepts an asynchronous request even without a disc.
    require(read(0) == 1 && read(4) == 1 && !read(8) && read(12) == (mounted ? 0u : 0x12u) &&
                read(16) == 1 && !(m.bus.peek(0x1f801070).value() & 4),
            "guest CDVDMAN result");
    require(read(252) == 0x1122 && read(2304) == 0x3344, "sector overrun");
    const auto sector = media.disc.slice(3440 * 2048, 2048);
    for (Word i = 0; i < sector.size(); i += 4) {
        Word expected{};
        if (mounted)
            std::memcpy(&expected, sector.data() + i, sizeof expected);
        require(read(256 + i) == expected, "unexpected sector content");
    }
}

constexpr Cycle dmaDeadline = 0x90000;
void checkDmaClient(const Machine& m) {
    const auto* block = m.locate(m.cpu.pc);
    if (!block || block->image != &DMATEST)
        throw std::runtime_error("DMA client stopped outside fixture");
    const Word data = block->base + 0x1000;
    const auto read = [&](Word off) { return m.bus.peek(data + off).value(); };
    std::cout << "DMA callbacks " << read(0) << " register " << read(4) << " enable " << read(8)
              << " return " << read(12) << " DICR2 " << m.bus.peek(0x1f801574).value() << "\n";
    require(read(0) == 1 && !read(4) && !read(8) && read(12) == 1 && read(16) == ~0u &&
                read(512 + 140) == ~0u && !(m.bus.peek(0x1f801574).value() & 0x20000000) &&
                !(m.bus.peek(0x1f801070).value() & 8),
            "guest DMA demultiplexing");
}

struct Workers final : Observer {
    const Bus& bus;
    explicit Workers(const Bus& b) : bus(b) {}
    Word base{}, data{}, thread{}, stdio{};
    const Image* last{};
    bool romRead{}, loadModule{};
    bool stopBefore(const Cpu& cpu, const Instance& block) override {
        if (block.image != last && cpu.pc == block.base + block.image->entry) {
            last = block.image;
            if (last == &THREADMAN)
                thread = block.base;
            if (last == &STDIO)
                stdio = block.base;
            std::cout << last->name << " at " << cpu.pc << " GP " << cpu.r[28] << "\n";
        }
        if (base && block.image == &ROMDRV)
            romRead = true;
        if (base && block.image == &MODLOAD)
            loadModule = true;
        if (block.image != &WORKERS)
            return false;
        base = block.base;
        data = base + 0x1000;
        return bus.peek(data + 84) == 1u && bus.peek(data + 116) == 1u;
    }
};
void workers(const Media& media) {
    Machine m;
    kernelFixture(m, media);
    Workers w(m.bus);
    Stop stop;
    unsigned interrupts = 0;
    Word interruptedSp = 0;
    do {
        stop = m.run(2000000, &w);
        if (stop == Stop::exception && (m.cpu.cop[13] & 0x400) && w.base) {
            ++interrupts;
            if (!interruptedSp)
                interruptedSp = m.cpu.r[29];
            std::cout << "worker IRQ " << m.cpu.cop[14] << " sp " << m.cpu.r[29] << "\n";
        }
    } while (stop == Stop::exception);
    std::cout << "IRQ count " << interrupts << "\n";
    std::cout << "workers " << int(stop) << " pc " << m.cpu.pc << " prev " << m.bus.pc << " bad "
              << m.badAddress << " cycle " << m.cpu.cycles << "\n";
    require(stop == Stop::observed, "guest thread rotation");
    const auto read = [&](Word off) { return m.bus.peek(w.data + off).value(); };
    require(read(0) == w.base && read(8) != read(12) && !read(16) && !read(20), "thread starts");
    for (Word pos : {64u, 96u}) {
        require(read(pos) == w.data + pos && read(pos + 4) == w.base && read(pos + 8) == read(pos + 16) &&
                    read(pos + 12) == 2,
                "argument, GP, SP or ready rotation");
    }
    require(interrupts && interruptedSp == read(104) && read(72) != read(104) && !read(136) && !read(140) &&
                read(144) == 3,
            "timer preemption");
    for (Word off : {200u, 204u, 212u, 228u, 232u, 240u, 244u, 248u, 252u, 256u, 288u})
        require(!read(off), "synchronization call failed");
    require(interrupts >= 2 && read(260) == 1 && signed32(read(208)) == -419 && signed32(read(268)) == -425,
            "semaphore count or delete wakeup");
    require(signed32(read(216)) == -421 && read(220) == 2, "event OR and clear");
    require(read(224) == w.data + 272 && read(236) == 1, "mailbox identity or wakeup count");
    require(read(300) && read(300) <= 0x200000 - 1024 && read(308) >= read(300) &&
                read(308) - read(300) <= 1024 - 64 && read(304) > read(312) && !read(316) && !read(320) &&
                read(324) == read(304),
            "guest heap pressure");
    require(w.romRead && signed32(read(332)) >= 0 && read(336) == 32 && signed32(read(340)) >= 0 &&
                read(460) == 0x513a && read(496) == 0xfa27,
            "guarded ROMDRV read");
    for (const auto& input : inputs)
        if (&input.image == &SYSMEM)
            for (Word i = 0; i < 32; i += 4)
                require(m.bus.peek(romBase.value + input.offset + i) == read(464 + i),
                        "ROM content mismatch");
    require(w.loadModule && signed32(read(344)) == -203 && signed32(read(348)) > 0, "guest module lookup");
    std::cout << "heap " << read(304) << " -> " << read(312) << " -> " << read(324) << " bytes read "
              << read(336) << " module ID " << read(348) << "\n";
    const auto target = m.bus.peek(w.stdio + 0x50 + 36);
    require(w.thread && w.stdio && target &&
                m.bus.peek(w.thread + 0x6368) == (0x08000000u | (*target >> 2)) &&
                m.bus.peek(w.thread + 0x635c) == 0x20102u,
            "STDIO did not replace the early provider");
    m.bus.enableTrace();
    const auto* vector = m.locate(0x80);
    const auto* worker = m.locate(w.base);
    if (!vector || vector->image != &VECTORS || !worker || worker->image != &WORKERS)
        throw std::runtime_error("old kernel mappings");
    const auto oldVector = vector->generation;
    const auto oldWorker = worker->generation;
    const auto prev = m.clock.epoch();
    require(m.clock.post(0xb0000, Event::line, 0x1000000), "post prior epoch");
    struct Reboot final : Observer {
        bool transfer{}, loader{}, vector{};
        bool stopBefore(const Cpu& cpu, const Instance& block) override {
            if (block.image == &IOPBOOT && cpu.pc == 0xbfc4a000) {
                transfer = cpu.r[4] == 2 && cpu.r[5] == 1 && cpu.r[31] == 0x15314;
                std::cout << "MODLOAD handoff " << cpu.cycles << " boot info " << cpu.r[5] << " return "
                          << cpu.r[31] << "\n";
            }
            if (block.image == &LOADCORE && transfer)
                loader = true;
            if (block.image == &VECTORS && loader)
                vector = true;
            return false;
        }
    } observation;
    do {
        stop = m.run(0x132000, &observation);
    } while (stop == Stop::exception);
    std::cout << "reboot " << int(stop) << " pc " << m.cpu.pc << " prev " << m.bus.pc << " bad "
              << m.badAddress << " cycle " << m.cpu.cycles << "\n";
    unsigned reads = 0;
    for (const auto& e : m.bus.events)
        if (!e.write && physical(e.address) == 0x1d000020)
            ++reads;
    if (const auto* current = m.locate(m.cpu.pc))
        std::cout << "post reboot " << current->image->name << " base " << current->base << " reads " << reads
                  << "\n";
    const auto* fresh = m.locate(0x80);
    const auto* reused = m.locate(w.base);
    require(stop == Stop::deadline && observation.transfer && observation.loader && observation.vector &&
                m.clock.epoch() == prev + 1 && reads == waits.reboot && m.bus.events.size() < Bus::traceLimit &&
                !(*m.bus.peek(0x1f801070) & 0x1000000),
            "stale boot epoch");
    if (!fresh || fresh->image != &VECTORS || fresh->epoch != prev + 1 || fresh->generation == oldVector ||
        !reused || reused->image != &SIFMAN || reused->epoch != prev + 1 || reused->generation == oldWorker ||
        m.locate(m.cpu.pc) != reused)
        throw std::runtime_error("live mappings not reacquired");
    std::cout << "epoch " << prev << " -> " << m.clock.epoch() << " vectors " << oldVector << " -> "
              << fresh->generation << " WORKERS -> SIFMAN " << oldWorker << " -> " << reused->generation
              << "\n";
}
} // namespace iop
