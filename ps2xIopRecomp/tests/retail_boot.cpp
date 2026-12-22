#include "retail.hpp"
#include "clients.hpp"
#include "sif_peer.hpp"
#include "ee_peer.hpp"
#include "reset.hpp"
namespace iop {
struct Probe final : Observer {
    const Image* last{};
    const Image* goal{};
    Word bootInfo{}, resultCount{}, caller{}, sysclib{}, thread{};
    bool handoff{}, sysmem{};
    static constexpr const Image* order[] = {&EXCEPMAN, &INTRMANP, &INTRMANI, &SSBUSC, &DMACMAN,
                                             &TIMEMANP, &TIMEMANI, &SYSCLIB,  &HEAPLIB};
    bool stopBefore(const Cpu& cpu, const Instance& block) override {
        if (caller && cpu.pc == caller) {
            if (resultCount < std::size(order)) {
                require(last == order[resultCount], "unexpected guest module order");
                const bool transient = last == &INTRMANP || last == &TIMEMANP;
                require(cpu.r[2] == (transient ? 1u : 0u), "module start result");
            }
            ++resultCount;
            caller = 0;
        }
        if (last == block.image || physical(cpu.pc) != block.base + block.image->entry)
            return false;
        last = block.image;
        std::cout << cpu.cycles << " " << last->name << " pc " << cpu.pc << " base " << block.base << " sp "
                  << cpu.r[29] << " gp " << cpu.r[28] << " ra " << cpu.r[31] << "\n";
        if (last == &IOPBOOT)
            handoff = cpu.pc == 0xbfc4a000 && cpu.r[4] == 2 && cpu.r[5] == bootInfo && !cpu.r[6];
        else if (last == &SYSMEM)
            sysmem = cpu.r[4] == 0x200000 && cpu.pc == 0x890;
        else if (last != &RESET && last != &LOADCORE)
            caller = cpu.r[31];
        if (last == &SYSCLIB)
            sysclib = block.base;
        if (last == &THREADMAN)
            thread = block.base;
        return last == goal;
    }
};

void boot(const Media& media, Word info) {
    Machine m;
    prepare(m, media);
    if (info) {
        // Separate ABI fixture for IOPBTCON2. Cold boot always executes RESET.
        m.cpu.pc = 0xbfc4a000;
        m.cpu.r[4] = 2;
        m.cpu.r[5] = info;
    }
    Probe probe;
    probe.bootInfo = info;
    probe.goal = info ? &THREADMAN : &EECONF;
    auto stop = m.run(30000000, &probe);
    std::cout << "stop " << int(stop) << " pc " << m.cpu.pc << " bad " << m.badAddress << " prev " << m.bus.pc
              << " cycle " << m.cpu.cycles << "\n";
    require(stop == Stop::observed && probe.handoff && probe.sysmem && probe.resultCount == 9,
            "module traversal");
    if (info) {
        const Word exports = probe.sysclib + 0x140;
        const Word imports = probe.thread + 0x6354;
        const auto target = m.bus.peek(exports + 36);
        require(target && m.bus.peek(exports + 8) == 0x101u && m.bus.peek(exports + 4) == imports &&
                    m.bus.peek(imports + 8) == 0x20102u &&
                    m.bus.peek(imports + 20) == (0x08000000u | (*target >> 2)),
                "early stdio binding");
        probe.goal = &ADDDRV;
        require(m.clock.post(0x67000, Event::vertical, 1) && m.clock.post(0x6b000, Event::vertical, 0),
                "video schedule");
        Stop more{};
        Word lines = 0;
        bool syscall = false;
        do {
            more = m.run(0x90000, &probe);
            if (more == Stop::exception) {
                Word reason = m.cpu.cop[13];
                const auto pending = *m.bus.peek(0x1f801070) & *m.bus.peek(0x1f801074);
                std::cout << "trap " << reason << " from " << m.cpu.cop[14] << " sources " << pending
                          << " at " << m.cpu.cycles << "\n";
                if ((reason & 0x7c) == 0x20)
                    syscall = true;
                if (reason & 0x400)
                    lines |= pending;
            }
        } while (more == Stop::exception);
        std::cout << "next " << int(more) << " pc " << m.cpu.pc << " bad " << m.badAddress << " sr "
                  << m.cpu.cop[12] << " ctrl " << *m.bus.peek(0x1f801078) << "\n";
        require(more == Stop::observed && syscall && (lines & 0x10801) == 0x10801 &&
                    (m.cpu.cop[12] & 0x401) == 0x401,
                "guest IRQ return");
        if (media.dvd) {
            require(m.run(waits.dvdProbeEnd) == Stop::deadline, "ROMDRV probe stopped");
            checkDvdProbe(m, media);
        }
        require(m.bus.store(0xa0000080, 0), "alias write");
        m.exception(8);
        require(m.run(m.cpu.cycles + 1) == Stop::mutation, "damaged vector");
    } else {
        m.bus.enableTrace();
        probe.goal = nullptr;
        Stop progress;
        do {
            progress = m.run(0x9d000, &probe);
        } while (progress == Stop::exception);
        std::cout << "boot next " << int(progress) << " pc " << m.cpu.pc << " bad " << m.badAddress
                  << " cycle " << m.cpu.cycles << "\n";
        constexpr Word commands[] = {0x40, 0x41, 0x41, 0x41, 0x41, 0x43, 0x40, 0x41, 0x41, 0x43};
        unsigned reads = 0, command = 0;
        Word at = 0;
        for (const auto& e : m.bus.events) {
            if (e.write && physical(e.address) == 0x1f402014 && e.mask == 0xff0000) {
                require(command < std::size(commands) && e.value >> 16 == commands[command],
                        "config command");
                ++command;
            }
            if (!e.write && physical(e.address) == 0x1d000020) {
                ++reads;
                at = e.pc;
            }
        }
        std::cout << "MSFLG reads " << reads << " last " << at << " config commands " << command << "\n";
        const auto* waiter = m.locate(at);
        require(progress == Stop::deadline && m.bus.events.size() < Bus::traceLimit &&
                    command == std::size(commands) && probe.last == &SIFCMD && reads == waits.cold && waiter &&
                    waiter->image == &SIFMAN && at - waiter->base == 0xa0 && m.bus.eeRead(0x1000f230) == 0u &&
                    !(*m.bus.peek(0x1f801538) & 0x1000000),
                "missing SIF wait or premature readiness");
    }
}

void copyTest(const Media& media, bool corrupt) {
    const Image fragment{IOPBOOT.key, IOPBOOT.entries.subspan(0xc58 / 4, 14), "boot copy", 0, 14, {}, {}, {},
                         {}};
    Machine m;
    prepare(m, media);
    m.allowCopy(IOPBOOT, fragment, {0xc0}, {0xc58}, {}, 0);
    for (const auto& in : inputs)
        if (&in.image == &COPYTEST)
            stage(m.bus, 0x1000, in.fixture.subspan(in.load, in.image.words * 4));
    require(m.bus.store(0x300, 0x10203040), "copy input");
    m.cpu.pc = 0x1000;
    while (m.cpu.pc != 0x800000c0 && m.cpu.cycles < 200)
        require(m.run(m.cpu.cycles + 1) == Stop::deadline, "copy caller");
    require(m.cpu.pc == 0x800000c0, "copy jump");
    if (corrupt)
        require(m.bus.store(0xa00000c4, 0), "damage copy");
    const auto stop = m.run(300);
    std::cout << "copy " << int(stop) << " pc " << m.cpu.pc << "\n";
    if (corrupt)
        require(stop == Stop::mutation, "altered copy executed");
    else
        require(stop == Stop::exception && m.cpu.cop[13] == 36 && m.cpu.cop[14] == 0x1034 &&
                    m.bus.peek(0x320) == 0x10203040u,
                "copied routine did not return");
}

void discClient(const Media& media, bool mounted) {
    Machine m;
    kernelFixture(m, media, DISCTEST);
    if (mounted)
        require(m.bus.mountDisc(media.disc.slice(0, Media::discSize)), "disc lease");
    m.bus.enableTrace();
    Stop stop;
    do {
        stop = m.run(discDeadline);
    } while (stop == Stop::exception);
    require(stop == Stop::deadline && m.bus.events.size() < Bus::traceLimit, "disc client stopped");
    unsigned commands = 0, acks = 0;
    for (const auto& e : m.bus.events) {
        if (!e.write || e.mask != 255)
            continue;
        if (physical(e.address) == 0x1f402004 && e.value == 6)
            ++commands;
        else if (physical(e.address) == 0x1f402008 && e.value == 1)
            ++acks;
        else
            continue;
        const auto* issuer = m.locate(e.pc);
        require(issuer && issuer->image == &CDVDMAN, "unexpected drive issuer");
    }
    require(commands == 1 && acks == 1, "missing drive command or interrupt acknowledgment");
    checkDiscClient(m, media, mounted);
}

void dmaClient(const Media& media) {
    Machine m;
    kernelFixture(m, media, DMATEST);
    Stop stop;
    do {
        stop = m.run(dmaDeadline);
    } while (stop == Stop::exception);
    std::cout << "DMA client stop " << int(stop) << " pc " << m.cpu.pc << " bad " << m.badAddress
              << " cycle " << m.cpu.cycles << "\n";
    require(stop == Stop::deadline, "DMA client stopped");
    checkDmaClient(m);
}

struct Startup final : Observer {
    bool cmd{}, sync{}, rpcReturn{};
    bool stopBefore(const Cpu& cpu, const Instance& block) override {
        if (physical(cpu.pc) == block.base + block.image->entry) {
            cmd |= block.image == &SIFCMD;
            sync |= block.image == &EESYNC;
        }
        // Pinned ROM revision. CDVDFSV resumes here after the guest RPC init wait.
        if (block.image == &CDVDFSV && physical(cpu.pc) == block.base + 0x134)
            rpcReturn = true;
        return false;
    }
};

void handshake(const Media& media, unsigned requests) {
    InitPeer peer(requests);
    Machine m;
    prepare(m, media);
    peer.attach(m.bus);
    Startup startup;
    while (m.cpu.cycles < InitPeer::deadline) {
        peer.step(m.bus, m.cpu.cycles);
        const auto stop = m.run(std::max(InitPeer::begin, m.cpu.cycles + 1), &startup);
        if (stop != Stop::deadline && stop != Stop::exception) {
            std::cerr << std::hex << "SIF stop " << int(stop) << " pc " << m.cpu.pc << " bad "
                      << m.badAddress << " cycle " << m.cpu.cycles << "\n";
            throw std::runtime_error("cold peer stopped");
        }
    }
    std::cout << "Cold INIT_CMD " << peer.command << " INIT_RPC " << peer.rpc << " SET_SREG "
              << peer.received << "\n";
    require(startup.cmd && startup.sync, "missing SIFCMD or EESYNC");
    require(startup.rpcReturn == (requests == 2), "CDVDFSV RPC wait");
    peer.check(m.bus);
}

void kernelExchange(const Media& media, unsigned requests) {
    Machine m;
    prepare(m, media);
    KernelPeer peer(media, m.bus, requests);
    Startup startup;
    while (m.cpu.cycles < InitPeer::deadline) {
        peer.step(m.bus, m.cpu.cycles);
        const auto stop = m.run(std::max(InitPeer::begin, m.cpu.cycles + 1), &startup);
        require(stop == Stop::deadline || stop == Stop::exception, "IOP stopped during EE kernel exchange");
    }
    require(startup.cmd && startup.sync && startup.rpcReturn == (requests == 2), "EE kernel RPC wait");
    peer.check(m.bus);
}

void powerOn(const Media& media, bool video) {
    Machine m;
    prepare(m, media);
    BootPeer boot(media, m.bus, video);
    while (!boot.done() && m.cpu.cycles < BootPeer::limit) {
        boot.step(m.bus);
        const auto stop = m.run(m.cpu.cycles + 1);
        require(stop == Stop::deadline || stop == Stop::exception, "IOP stopped during EE RESET");
    }
    boot.check(m.bus);
}

void reset(const Media& media, unsigned requests) {
    Machine m;
    prepare(m, media);
    InitPeer peer(2);
    peer.attach(m.bus);
    ResetTrace::attach(m.bus, media);
    ResetTrace update;
    while (m.cpu.cycles < ResetTrace::end) {
        if (m.cpu.cycles == InitPeer::restart)
            update.checkReady(m);
        peer.resetStep(m.bus, m.cpu.cycles, requests);
        const auto stop = m.run(m.cpu.cycles + 1, &update);
        require(stop == Stop::deadline || stop == Stop::exception, "guest reset stopped");
        update.observe(m, media);
        m.bus.events.clear();
    }
    update.check(m, peer, requests);
}

void proof(const Media& media) {
    if (romHash == us77001.rom0Sha256) {
        powerOn(media, false);
        powerOn(media, true);
    }
    if (media.dvd && romHash == us77001.rom0Sha256)
        for (unsigned requests = 0; requests <= 2; ++requests)
            reset(media, requests);
    for (unsigned requests = 0; requests <= 2; ++requests)
        kernelExchange(media, requests);
    discClient(media, false);
    discClient(media, true);
    handshake(media, 0);
    handshake(media, 1);
    handshake(media, 2);
    dmaClient(media);
    copyTest(media, false);
    copyTest(media, true);
    workers(media);
    boot(media, 0);
    boot(media, 2);
    Machine bev;
    prepare(bev, media);
    bev.exception(8);
    auto bst = bev.run(17);
    std::cout << "bev " << int(bst) << " pc " << bev.cpu.pc << " bad " << bev.badAddress << "\n";
    require(bst == Stop::deadline && bev.cpu.pc >= 0xbfc001a4 && bev.cpu.pc <= 0xbfc001b0,
            "bootstrap exception loop");
    std::cout << "Boot checkpoint 22 PASS\n";
    std::cout << "Cold SIF handshake PASS\n";
}
} // namespace iop
