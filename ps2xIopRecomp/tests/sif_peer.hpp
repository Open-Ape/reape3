#pragma once
#include "retail.hpp"

namespace iop {
// Authored EE input at the hardware boundary. It has no IOP RAM access,
// command dispatcher or reply writer. Each comparison CPU gets its own peer.
class InitPeer {
    static constexpr Word coldReply = 0x10000 / 4, updatedReply = 0x12000 / 4;
    static constexpr Word msflg = 0x1000f220, smflg = 0x1000f230, smcom = 0x1000f210;
    static constexpr Word dstat = 0x1000e010;
    std::vector<Word> ee;
    Word sent{}, completed{}, reply{coldReply};
    unsigned requests;

    void arm(Bus& bus) {
        ee[reply - 1] = 0x1111;
        ee[reply + 8] = 0x2222;
        require(bus.eeWrite(0x1000c000, 0x184), "EE receive arm");
    }

    void rearm(Bus& bus, unsigned count) {
        require(count <= 2 && completed == 3 && bus.eeRead(dstat) == 0x600000u &&
                    bus.transfer(1) == Transfer::unknown && bus.transfer(2) == Transfer::unknown &&
                    bus.transfer(3) == Transfer::unknown, "stale reset transfer");
        sent = completed = 0;
        command = rpc = received = 0;
        requests = count;
        reply = updatedReply;
        require(!ee[reply] && bus.eeWrite(0x1000f200, reply * 4), "new EE command buffer");
        arm(bus);
    }

    void submit(Bus& bus, Word target) {
        require(target && target <= 0x200000 - 32 && !(target & 15), "command address");
        const Word index = 64 + sent * 12;
        // REFE points at an IOP destination tag and two payload quadwords.
        ee[sent * 4] = 3;
        ee[sent * 4 + 1] = index * 4;
        ee[index] = target | 0xc0000000;
        ee[index + 1] = 8;
        ee[index + 4] = 20;
        ee[index + 6] = 0x80000002;
        ee[index + 7] = sent;
        ee[index + 8] = reply * 4;
        require(bus.enqueue(sent + 1, sent * 16), "EE chain submission");
        ++sent;
    }

  public:
    static constexpr Cycle begin = 0x9d000, deadline = 0x126000, restart = 8900000;
    Cycle command{}, rpc{}, received{};
    explicit InitPeer(unsigned count) : requests(count) {}
    void attach(Bus& bus) {
        require(requests <= 2 && ee.empty(), "invalid peer setup");
        ee.resize(0x8000);
        require(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1) && bus.eeWrite(dstat, 0x600000),
                "EE DMA enable");
        arm(bus);
    }
    void step(Bus& bus, Cycle now) {
        if (now < begin)
            return;
        if (now == begin)
            require(bus.eeWrite(0x1000f200, reply * 4) && bus.eeWrite(msflg, 0x10000), "EE ready");
        if (bus.eeInterrupt()) {
            const auto flags = bus.eeRead(dstat).value();
            require(!(flags & 0x8000), "EE bus fault");
            if (flags & 0x40) {
                ++completed;
                require(bus.transfer(completed) == Transfer::complete, "early send completion");
            }
            if (flags & 0x20) {
                require(!received && command && ee[reply] == 24 && ee[reply + 2] == 0x80000001 &&
                            !ee[reply + 4] && ee[reply + 5] == 1,
                        "unexpected SET_SREG at IRQ 5");
                received = now;
            }
            require(bus.eeWrite(dstat, flags & 0x60), "EE interrupt acknowledgment");
        }
        if (sent == requests)
            return;
        const auto target = bus.eeRead(smcom).value();
        if (!sent && target && (bus.eeRead(smflg).value() & 0x20000)) {
            require(bus.eeWrite(msflg, 0x20000), "EE command flag");
            command = now;
            submit(bus, target);
        } else if (sent == 1 && completed == 1 && received && !(bus.eeRead(msflg).value() & 0x20000)) {
            rpc = now;
            submit(bus, target);
        }
    }
    // Authored EE reset input, following PS2SDK SifIopReboot / SifIopReset.
    // The two exchanges use the same RAM but distinct receive buffers.
    void resetStep(Bus& bus, Cycle now, unsigned nextRequests) {
        if (now == restart)
            rearm(bus, nextRequests);
        if (now < deadline || now >= restart)
            return step(bus, now);
        if (now == deadline) {
            check(bus);
            const Word target = bus.eeRead(smcom).value();
            require(target && target <= 0x200000 - 112 && !(target & 15), "reset destination");
            constexpr char request[] = "rom0:UDNL cdrom0:\\IOPRP300.IMG";
            constexpr Word tag = 256, packet = tag + 4;
            ee[8] = 8; // REFE, IOP tag and seven payload quadwords
            ee[9] = tag * 4;
            ee[tag] = target | 0xc0000000;
            ee[tag + 1] = 28;
            ee[packet] = 104;
            ee[packet + 2] = 0x80000003;
            ee[packet + 4] = sizeof(request) - 1;
            std::memcpy(&ee[packet + 6], request, sizeof(request));
            require(bus.eeWrite(smflg, 0x40000) && bus.enqueue(3, 32) && bus.eeWrite(smflg, 0x30000),
                    "reset submission");
        }
        if (bus.eeInterrupt()) {
            require((bus.eeRead(dstat).value() & 0x8060) == 0x40 &&
                        bus.transfer(3) == Transfer::complete && bus.eeWrite(dstat, 0x40),
                    "reset DMA completion");
            ++completed;
        }
    }
    bool sameProgress(const InitPeer& other) const {
        return reply == other.reply && sent == other.sent && completed == other.completed &&
               command == other.command && rpc == other.rpc && received == other.received;
    }
    bool sameMemory(const InitPeer& other) const {
        return ee == other.ee;
    }
    void check(const Bus& bus) const {
        require(sent == requests && completed == sent && (bus.eeRead(smflg).value() & 0x70000) == 0x70000 &&
                    ee[reply - 1] == 0x1111 && ee[reply + 8] == 0x2222,
                "incomplete handshake or EE overrun");
        if (!requests)
            require(!command && !rpc && !received && !ee[reply], "reply without INIT_CMD");
        else
            require(command && command < received && (requests == 1 ? !rpc : rpc >= received),
                    "missing guest ready notification");
    }
};
} // namespace iop
