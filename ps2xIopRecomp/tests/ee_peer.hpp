#pragma once
#include "retail.hpp"
#include "sif_peer.hpp"
#include "ee_kernel.hpp"
#include <algorithm>

namespace iop {
// Independent of the authored SIF clients. Both processors begin at RESET.
class BootPeer {
    ee::Cpu cpu{0x2000000};
    std::vector<ee::Program> firmware;
    Cycle steps{};
    static constexpr Word rdram = 0x9fc41000;
    static constexpr Word cpuHz = 294912000, lineHz = 15734;
    Word phase{}, pulses{}, measured{}, khz{};
    bool video;
    bool revisionMatch{};

    // Only the post-write poll can carry v1 beyond JR. Bound its callers
    // and all live stack accesses to the four paths audited for this ROM.
    void checkPollCaller() const {
        const auto& s = cpu.state;
        const auto link = Word(s.r[31]) - rdram;
        const bool outer = link == 0x508 || link == 0x520 || link == 0x570;
        require((outer || link == 0x13c8) && s.scratchMapped &&
                    s.r[29] == (outer ? 0x70003e60u : 0x70003d30u) &&
                    (link != 0x520 || Word(s.r[22]) != 0), "unproved RDRAM poll return");
    }

    void instruction(Bus& bus) {
        const auto pc = cpu.state.pc;
        const auto entry = std::find_if(firmware.begin(), firmware.end(), [pc](const auto& image) {
            return pc - image.base < image.original.size();
        });
        require(entry != firmware.end(), "EE PC outside boot ROM");
        if (pc == rdram + 0x1ac0)
            checkPollCaller();
        if (pc == rdram + 0x1a08)
            require(cpu.state.r[31] == ee::extend(rdram + 0x1410), "unproved RDRAM read return");
        cpu.step(*entry, bus);
    }

  public:
    static constexpr Cycle limit = 700000;
    BootPeer(const Media& media, Bus& bus, bool startVideo, ee::PollTrial trial = {})
        : firmware(ee::bootPrograms(media.rom.image())), video(startVideo) {
        require(!firmware.empty() && bus.attachEE(cpu.ram), "EE ROM boot setup");
        cpu.state.pc = 0xbfc00000;
        cpu.state.cop[12] = 0x400004; // BEV and ERL
        cpu.state.cop[15] = 0x2e42;   // M-chassis EE+GS
        cpu.trial = trial;
    }
    bool done() const {
        return video ? cpu.state.pc == rdram + 0x1a30 : steps == 800000;
    }
    static constexpr unsigned perTick = 8;
    void step(Bus& bus, unsigned instructions = perTick) {
        for (unsigned i = 0; i < instructions && !done(); ++i) {
            const auto pc = cpu.state.pc;
            if (pc == rdram + 0x1f40)
                require(!cpu.state.slot && cpu.state.r[31] == ee::extend(rdram + 0x24) &&
                            cpu.state.r[7] == ee::extend(0xb2000010), "EE first GS store");
            if (pc == rdram + 0xa8)
                ++measured;
            if (pc == rdram + 0x2374)
                khz = Word(cpu.state.r[11]);
            if (pc == rdram + 0x11cc)
                revisionMatch = cpu.state.r[2] == 0x4111 && cpu.state.r[3] == 0x4111;
            instruction(bus);
            ++steps;
            // Nominal rising edges only. Both timer domains see the same pulse.
            if (video && bus.eeVideo().ntsc()) {
                phase += lineHz;
                if (phase >= cpuHz) {
                    phase -= cpuHz;
                    ++pulses;
                    bus.video(Blank::horizontal, true);
                    bus.video(Blank::horizontal, false);
                }
            }
        }
    }
    bool sameProgress(const BootPeer& other) const {
        return steps == other.steps && cpu.state.sameDefined(other.cpu.state) &&
               cpu.samples == other.cpu.samples && cpu.busy == other.cpu.busy && phase == other.phase &&
               pulses == other.pulses && measured == other.measured && khz == other.khz &&
               revisionMatch == other.revisionMatch;
    }
    bool sameMemory(const BootPeer& other) const {
        return cpu.scratch == other.cpu.scratch && cpu.ram == other.cpu.ram && cpu.tlb == other.cpu.tlb;
    }
    void check(Bus& bus) {
        const auto& s = cpu.state;
        const auto& gs = bus.eeVideo();
        const auto count = cpu.load<4>(bus, 0x70003fa4);
        require(s.scratchMapped && bus.eeRead(0x1000f500) == 3u &&
                    cpu.load<8>(bus, 0x70003fe0) == ee::extend(0xbfc0089c) &&
                    std::all_of(gs.timing.begin(), gs.timing.end(), [](auto v) { return v != 0; }) &&
                    gs.ntsc() && gs.mode == 0x83 && gs.count == pulses &&
                    gs.output[0] == 0 && gs.output[1] == 1, "EE RDRAM clock setup");
        if (video) {
            // Each sample spans 14 lines. Allow one polling iteration on either edge.
            constexpr auto interval = 14ull * cpuHz / lineHz;
            require(done() && s.slot == rdram + 0x1410 && measured == 2 && pulses >= 30 &&
                        count >= interval - 8 && count <= interval + 8 && khz >= cpuHz / 1000 - 10 &&
                        khz <= cpuHz / 1000 + 10, "EE RDRAM clock measurement");
            const auto& serial = bus.eeSerial();
            const auto& outputs = bus.eeMemoryOutputs();
            require(s.tlbWrites == 97 && serial.sent && serial.sent + serial.count == 68 &&
                        revisionMatch && outputs[0] == 0u && outputs[1] && outputs[2] &&
                        outputs[3] == outputs[1] && s.r[3] == ee::extend(0xb000f440),
                    "EE controller setup");
            const auto& controller = bus.eeRdram();
            require(controller.commands == 5 && controller.writes == 4 &&
                        controller.command == 0xb021f01f && controller.data == 0x85f &&
                        !cpu.busy && cpu.samples == 10 * (1 + cpu.trial.busySamples) &&
                        s.partial == 2 && s.pollPc == rdram + 0x1a08 &&
                        s.r[2] == (cpu.trial.fill & 0x7fffffff), "EE INIT probe");
            // F440 is the JR slot. A stop retains both the live v0 tag and the pending return.
            const auto before = s;
            try {
                instruction(bus);
                throw std::runtime_error("unexpected RDRAM controller result");
            } catch (const ee::UnknownRead& error) {
                require(s == before && error.address == 0xb000f440 && error.width == 4 &&
                            !bus.eeRead(0x1000f430) && !bus.eeRead(0x1000f440), "wrong RDRAM controller stop");
            }
            std::cout << std::dec << "F430 samples " << cpu.samples << " fill " << std::hex << cpu.trial.fill
                      << " Count " << s.cop[9] << " Cause " << s.cop[13] << std::dec
                      << " UART phase " << serial.ticks << " HBlank phase " << phase << "\n";
            std::cout << std::dec << "UART sent " << serial.sent << " pending " << serial.count
                      << " TLB writes " << s.tlbWrites << " EE stop PC " << std::hex << s.pc
                      << " address " << Word(s.r[3]) << std::dec << "\n";
        } else {
            require(done() && !count && !measured && !pulses && s.pc >= rdram + 0x48 && s.pc <= rdram + 0x60,
                    "EE clock advanced without HBLANK");
        }
        std::cout << std::dec << "EE RESET to RDRAM steps " << steps << " lines " << pulses
                  << " samples " << measured << " count " << count << " kHz " << khz << "\n";
    }
};

// Independent machines run the same authored EE client and retail kernel.
// No register access is supplied by the test driver while the guest runs.
class KernelPeer {
    ee::Program kernel;
    ee::Cpu cpu{0x200000};
    Cycle steps{}, vectors{};
    std::optional<Word> resume;
    unsigned requests;
    bool suspendedTransfer{};
    Word completions{};
    static constexpr Word reply = 0x110000 / 4;

  public:
    KernelPeer(const Media& media, Bus& bus, unsigned count)
        : kernel{media.rom.slice(ee::kernelOffset, ee::kernelSize), ee::execute}, requests(count) {
        cpu.install(kernel);
        cpu.install(ee::client);
        cpu.state.pc = ee::client.base;
        cpu.state.r[29] = ee::extend(ee::client.base);
        cpu.state.r[23] = requests;
        cpu.ram[reply - 1] = 0x1111;
        cpu.ram[reply + 8] = 0x2222;
        require(bus.attachEE(cpu.ram), "EE kernel RAM");
    }
    void step(Bus& bus, Cycle now) {
        if (now < InitPeer::begin)
            return;
        // Sample the IOP tick before the EE can acknowledge D_STAT.
        completions |= bus.eeRead(0x1000e010).value();
        for (unsigned i = 0; i < 8 && cpu.state.pc; ++i) {
            const auto& s = cpu.state;
            const bool client = s.pc >= ee::client.base;
            if (s.pc == 0x80000180) {
                require(!resume && !s.slot && (s.cop[13] & 0x7c) == 0x20 && (s.cop[12] & 2),
                        "EE syscall exception entry");
                resume = s.cop[14] + 4;
                ++vectors;
            } else if (client && resume) {
                require(s.pc == *resume && !s.slot && !(s.cop[12] & 2), "EE syscall resume");
                resume.reset();
            }
            cpu.step(client ? ee::client : kernel, bus);
            ++steps;
        }
        if (bus.eeRead(0x1000f520).value() & 0x10000)
            suspendedTransfer |= (bus.eeRead(0x1000c400).value() & 0x100) &&
                                 bus.eeRead(0x1000c420).value() && !(completions & 0x40);
    }
    bool sameProgress(const KernelPeer& other) const {
        return steps == other.steps && vectors == other.vectors && resume == other.resume &&
               cpu.state == other.cpu.state &&
               suspendedTransfer == other.suspendedTransfer && completions == other.completions;
    }
    bool sameMemory(const KernelPeer& other) const {
        return cpu.ram == other.cpu.ram;
    }
    void check(const Bus& bus) const {
        const auto& s = cpu.state;
        require(vectors && !resume, "missing EE syscall entry or return");
        require(!s.pc && !s.slot && s.r[29] == ee::extend(ee::client.base), "EE kernel client return");
        require(bus.peek(0xbd000000) == 0x110000u && s.r[16] && s.r[16] == bus.eeRead(0x1000f210) &&
                    s.r[16] < 0x200000 && !(s.r[16] & 15) &&
                    (s.r[17] & 0x30000) == 0x30000,
                "EE kernel register exchange");
        std::cout << "EE kernel SIF requests " << requests << " steps " << steps
                  << " syscalls " << vectors << "\n";
        require(cpu.ram[reply - 1] == 0x1111 && cpu.ram[reply + 8] == 0x2222 &&
                    bus.eeRead(0x1000e010) == 0u,
                "EE DMA overrun or unacknowledged completion");
        if (requests) {
            require(suspendedTransfer && completions == 0x60 && s.r[21] && !s.r[22] &&
                        s.r[23] == UINT64_MAX,
                    "EE kernel DMA status");
            require(requests == 1 || (s.r[30] && s.r[30] != s.r[21]), "reused EE DMA ID");
            require(cpu.ram[reply] == 24 && cpu.ram[reply + 2] == 0x80000001 &&
                        !cpu.ram[reply + 4] && cpu.ram[reply + 5] == 1,
                    "missing EE kernel SET_SREG");
        } else {
            require(!completions && !cpu.ram[reply], "EE reply without a command");
        }
    }
};
} // namespace iop
