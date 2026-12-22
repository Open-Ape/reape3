// Standalone differential executable. This unit and IopCpuCore are excluded
// from both strict link maps. Supply the reference core a second hardware bus.
#include "retail.hpp"
#include "clients.hpp"
#include "sif_peer.hpp"
#include "ee_peer.hpp"
#include "reset.hpp"
#include <memory>
#include "../../ps2xIOP/src/emulator/core/iop_cpu.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"

namespace ps2x::iop::detail {
IopMemory::IopMemory() = default;
struct Port final : IopMemory {
    mutable ::iop::Bus bus;
    IopCpuState state;
    mutable bool fetch{};
    uint32_t read(uint32_t addr, uint32_t mask) const {
        if (fetch) {
            fetch = false;
            return bus.peek(addr).value();
        }
        const unsigned shift = (addr & 3) * 8;
        return bus.read(addr & ~3u, mask << shift).value() >> shift;
    }
    void store(uint32_t addr, uint32_t value, uint32_t mask) {
        if ((state.cop0[12] & 0x10000) && addr < 0xa0000000)
            return;
        const unsigned shift = (addr & 3) * 8;
        ::iop::require(bus.store(addr & ~3u, value << shift, mask << shift), "reference bus fault");
    }
};

uint8_t IopMemory::read8(uint32_t a) const {
    return static_cast<uint8_t>(static_cast<const Port&>(*this).read(a, 255));
}
uint16_t IopMemory::read16(uint32_t a) const {
    return static_cast<uint16_t>(static_cast<const Port&>(*this).read(a, 65535));
}
uint32_t IopMemory::read32(uint32_t a) const {
    return static_cast<const Port&>(*this).read(a, ~0u);
}
void IopMemory::write8(uint32_t a, uint8_t v) {
    static_cast<Port&>(*this).store(a, v, 255);
}
void IopMemory::write16(uint32_t a, uint16_t v) {
    static_cast<Port&>(*this).store(a, v, 65535);
}
void IopMemory::writeMasked(uint32_t a, uint32_t v, uint32_t mask) {
    static_cast<Port&>(*this).store(a, v, mask);
}
void IopMemory::write32(uint32_t a, uint32_t v) {
    static_cast<Port&>(*this).store(a, v, ~0u);
}
} // namespace ps2x::iop::detail

namespace iop {
enum class Route {
    powerOn,
    cold,
    alternate,
    dma,
    disc,
    noDisc,
    clients,
    kernel,
    handshake,
    reset
};
void compare(const Media& media, Route route, unsigned requests = 0, ee::PollTrial trial = {}) {
    const bool rebootList = route == Route::alternate;
    const bool optical = route == Route::disc || route == Route::noDisc;
    const bool fixture = route == Route::clients || route == Route::dma || optical;
    const bool reset = route == Route::reset;
    const bool handshake = route == Route::handshake || reset;
    ResetTrace update;
    const auto coldRequests = reset ? 2u : requests;
    InitPeer peer(coldRequests), other(coldRequests);
    Machine m;
    auto reference = std::make_unique<ps2x::iop::detail::Port>();
    auto& port = *reference;
    ps2x::iop::detail::IopCpuCore core(port);
    auto& r = port.state;
    auto& c = m.cpu;
    if (fixture) {
        kernelFixture(m, media, optical ? DISCTEST : route == Route::dma ? DMATEST : WORKERS);
        if (route == Route::disc)
            require(m.bus.mountDisc(media.disc.slice(0, Media::discSize)), "disc lease");
        port.bus = m.bus;
    } else {
        prepare(m, media);
        require(media.mount(port.bus), "reference lease");
    }
    if (handshake) {
        peer.attach(m.bus);
        other.attach(port.bus);
    }
    if (reset) {
        ResetTrace::attach(m.bus, media);
        ResetTrace::attach(port.bus, media);
    }
    std::unique_ptr<BootPeer> boot, referenceBoot;
    if (route == Route::powerOn) {
        boot = std::make_unique<BootPeer>(media, m.bus, requests != 0, ee::PollTrial{0, trial.busySamples});
        referenceBoot = std::make_unique<BootPeer>(media, port.bus, requests != 0, trial);
    }
    std::unique_ptr<KernelPeer> ee, referenceEE;
    if (route == Route::kernel) {
        ee = std::make_unique<KernelPeer>(media, m.bus, requests);
        referenceEE = std::make_unique<KernelPeer>(media, port.bus, requests);
    }
    port.bus.enableTrace(true);
    m.bus.enableTrace(true);
    r.pc = 0xbfc00000;
    r.cop0[12] = 0x400000;
    r.cop0[15] = iopRevision;
    Cycle accesses = 0;
    unsigned irqs = 0, traps = 0, reads = 0, sent = 0, received = 0;
    unsigned sif0 = 0, sif1 = 0;
    unsigned discWords = 0, discIrqs = 0;
    if (fixture) {
        r.pc = 0x120000;
        r.cop0[12] = 0;
        r.gpr[16] = 0x830;
        r.gpr[17] = 0x100000;
        r.gpr[29] = 0x1ff000;
    }
    if (rebootList) {
        r.pc = c.pc = 0xbfc4a000;
        r.gpr[4] = c.r[4] = 2;
        r.gpr[5] = c.r[5] = 2;
        require(m.clock.post(0x67000, Event::vertical, 1) && m.clock.post(0x6b000, Event::vertical, 0),
                "schedule");
    }
    const Cycle kernelEnd = optical ? discDeadline : route == Route::dma ? dmaDeadline : 0x132000;
    const Cycle alternateEnd = waits.dvdProbeEnd - (media.dvd ? 0 : 0x8c);
    const Cycle bootEnd = rebootList ? alternateEnd : (handshake || ee) ? InitPeer::deadline : InitPeer::begin;
    const Cycle end = boot ? BootPeer::limit : reset ? ResetTrace::end : fixture ? kernelEnd : bootEnd;
    while (c.cycles < end && (!boot || !boot->done())) {
        if (boot) {
            for (unsigned i = 0; i < BootPeer::perTick && !boot->done(); ++i) {
                boot->step(m.bus, 1);
                referenceBoot->step(port.bus, 1);
                require(boot->sameProgress(*referenceBoot) && m.bus.eeVideo() == port.bus.eeVideo() &&
                            m.bus.eeSerial() == port.bus.eeSerial() && m.bus.eeRdram() == port.bus.eeRdram() &&
                            m.bus.eeMemoryOutputs() == port.bus.eeMemoryOutputs(),
                        "EE boot divergence");
            }
        }
        if (ee) {
            ee->step(m.bus, c.cycles);
            referenceEE->step(port.bus, c.cycles);
            require(ee->sameProgress(*referenceEE), "EE kernel divergence");
            for (Word reg = 0x1000f200; reg <= 0x1000f230; reg += 0x10)
                require(m.bus.eeRead(reg) == port.bus.eeRead(reg), "EE SIF register divergence");
        }
        if (reset) {
            if (c.cycles == InitPeer::restart) {
                update.checkReady(m);
                require(sif0 == 12 && sif1 == 44 && peer.sameMemory(other), "cold reset DMA mismatch");
            }
            peer.resetStep(m.bus, c.cycles, requests);
            other.resetStep(port.bus, c.cycles, requests);
        } else if (handshake) {
            peer.step(m.bus, c.cycles);
            other.step(port.bus, c.cycles);
        }
        if (rebootList && (c.cycles == 0x67000 || c.cycles == 0x6b000))
            port.bus.video(Blank::vertical, c.cycles == 0x67000);
        const Word at = c.pc;
        const bool replacing = reset && update.replacementSlot(r.pc) && r.branchPending &&
                               r.branchTarget == 0x890 && r.gpr[31] == r.pc + 4;
        if ((fixture || (reset && c.cycles > InitPeer::deadline)) && at == 0xbfc4a000)
            port.bus.retireKernel();
        port.bus.pc = at;
        port.bus.cycle = c.cycles;
        port.fetch = true;
        const auto stop = m.run(c.cycles + 1, reset ? &update : nullptr);
        require(stop == Stop::deadline || stop == Stop::exception, "strict comparison stop");
        r.cop0[13] = (r.cop0[13] & ~0x400u) | (port.bus.interrupt() ? 0x400u : 0u);
        if ((r.cop0[12] & 1) && (r.cop0[12] & r.cop0[13] & 0xff00)) {
            ++irqs;
            if (optical && (port.bus.peek(0x1f801070).value() & port.bus.peek(0x1f801074).value() & 4))
                ++discIrqs;
            core.raiseException(r, 0, r.pc, r.branchPending);
        } else {
            require(core.executeInstruction(r), "reference stopped");
            if (r.exception)
                ++traps;
        }
        port.bus.tick();
        if (replacing)
            port.bus.retireKernel();
        for (const auto& access : port.bus.events) {
            sent += access.dmaChannel == 11 && !access.write;
            received += access.dmaChannel == 12 && access.write;
            sif0 += access.dmaChannel == 9 && !access.write;
            sif1 += access.dmaChannel == 10 && access.write;
            discWords += access.dmaChannel == 3 && access.write;
            if (!access.write && physical(access.address) == 0x1d000020)
                ++reads;
        }
        if (c.pc != r.pc || c.r != r.gpr || c.cop != r.cop0 || c.lo != r.lo || c.hi != r.hi ||
            c.load.has_value() != r.pendingLoad ||
            (c.load && (c.load->value != r.pendingLoadValue || c.load->reg != r.pendingLoadReg)) ||
            (c.slot && c.slot->taken) != r.branchPending ||
            (r.branchPending && (!c.slot || r.branchTarget != c.slot->target)) ||
            m.bus.events != port.bus.events ||
            (handshake && (!peer.sameProgress(other) ||
                           m.bus.eeRead(0x1000e010) != port.bus.eeRead(0x1000e010)))) {
            std::cerr << std::hex << "divergence PC " << at << " cycle " << c.cycles << " bus "
                      << (m.bus.events != port.bus.events) << " cop " << (c.cop != r.cop0) << "\n";
            throw std::runtime_error("reference mismatch");
        }
        if (reset)
            update.observe(m, media);
        accesses += m.bus.events.size();
        m.bus.events.clear();
        port.bus.events.clear();
    }
    const char* name = "";
    switch (route) {
    case Route::powerOn:
        name = "dual RESET";
        require(c.cop[15] == 0x30, "M-chassis IOP revision");
        boot->check(m.bus);
        referenceBoot->check(port.bus);
        require(boot->sameMemory(*referenceBoot) && !sif0 && !sif1, "EE boot memory or early DMA");
        std::cout << std::hex << "IOP PC " << c.pc << " I_STAT " << m.bus.peek(0x1f801070).value()
                  << " counters";
        for (Word addr : {0x1f801100u, 0x1f801110u, 0x1f801120u, 0x1f801480u, 0x1f801490u, 0x1f8014a0u}) {
            require(m.bus.peek(addr) == port.bus.peek(addr), "IOP counter divergence");
            std::cout << " " << m.bus.peek(addr).value();
        }
        std::cout << std::dec << "\n";
        break;
    case Route::reset:
        name = "reset + updated SIF";
        update.check(m, peer, requests);
        other.check(port.bus);
        require(peer.sameMemory(other) && sif0 == (requests ? 24u : 12u) &&
                    sif1 == 44 + 8 * requests && discWords == 71680,
                "reset DMA mismatch");
        break;
    case Route::kernel:
        name = "EE kernel";
        ee->check(m.bus);
        referenceEE->check(port.bus);
        require(ee->sameMemory(*referenceEE) && sif0 == (requests ? 12u : 0u) && sif1 == 8 * requests,
                "EE kernel RAM or unexpected DMA");
        break;
    case Route::disc:
    case Route::noDisc:
        name = route == Route::disc ? "CDVDMAN sector" : "CDVDMAN empty drive";
        require(discIrqs == 1 && discWords == (route == Route::disc ? 512u : 0u),
                "unexpected CDVD interrupt or DMA count");
        checkDiscClient(m, media, route == Route::disc);
        break;
    case Route::handshake:
        name = requests == 0 ? "withheld" : requests == 1 ? "INIT_CMD" : "INIT_RPC";
        peer.check(m.bus);
        other.check(port.bus);
        std::cout << std::dec << "SIF0 reads " << sif0 << " SIF1 writes " << sif1 << "\n";
        require(peer.sameMemory(other) && sif0 == (requests ? 12u : 0u) && sif1 == 8 * requests,
                "handshake DMA mismatch");
        break;
    case Route::dma:
        name = "SIO2 DMA";
        require(irqs == 2 && traps == 1 && sent == 36 && received == 36, "SIO2 transfer counts");
        checkDmaClient(m);
        break;
    case Route::clients:
        name = "workers + reboot";
        require(m.clock.epoch() == 1 && irqs == 4 && traps == 26 && reads == waits.reboot, "client exit");
        break;
    case Route::alternate:
        name = "IOPBTCON2";
        require(irqs == 3 && traps == 1, "alternate interrupts");
        if (media.dvd)
            checkDvdProbe(m, media);
        else
            require(c.pc == 0x16330, "alternate exit");
        break;
    case Route::cold:
        name = "cold";
        require(irqs == 1 && traps == 2 && reads == waits.cold, "cold exit");
        break;
    }
    std::cout << name << std::dec << " IRQs " << irqs << " traps " << traps << " MSFLG reads " << reads
              << "\n";
    std::cout << std::dec << "parity steps " << c.cycles << " data accesses " << accesses << "\n";
}
void proof(const Media& media) {
    if (romHash == us77001.rom0Sha256) {
        compare(media, Route::powerOn);
        for (Word busy : {0u, 1u, 512u})
            for (Word fill : {0x7fffffffu, 0x2aaaaaaau})
                compare(media, Route::powerOn, 1, {fill, busy});
    }
    compare(media, Route::cold);
    for (unsigned requests = 0; requests <= 2; ++requests)
        compare(media, Route::kernel, requests);
    compare(media, Route::alternate);
    compare(media, Route::clients);
    compare(media, Route::dma);
    compare(media, Route::noDisc);
    compare(media, Route::disc);
    for (unsigned requests = 0; requests <= 2; ++requests)
        compare(media, Route::handshake, requests);
    if (media.dvd && romHash == us77001.rom0Sha256)
        for (unsigned requests = 0; requests <= 2; ++requests)
            compare(media, Route::reset, requests);
    std::cout << "Differential PASS\n";
}
} // namespace iop
