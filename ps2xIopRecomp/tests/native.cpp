#include "machine.hpp"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#include "media.hpp"
#include <filesystem>
#include <fstream>
#endif

namespace iop {
extern const Image sample, caller, provider, transfer;
extern const Image traps;
extern const Image memory;
extern const Image probe;
extern const Image branches;
extern const Image arithmetic;
} // namespace iop

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::cerr << "failed line " << __LINE__ << ": " #x "\n";                                         \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (false)

#include "ee_native.hpp"
#include "drive_native.hpp"

bool place(iop::Machine& m, const iop::Image& image, iop::Word base, std::string_view key) {
    if (!m.expect(image, image.authored, key))
        return false;
    for (auto word : image.authored) {
        if (!m.bus.store(base, word))
            return false;
        base += 4;
    }
    return true;
}

namespace {
using namespace iop;
void flagOwnership() {
    Bus bus;
    CHECK(bus.store(0xbf801078, 1));
    CHECK(bus.read(0x1f801078, ~0u) == 1u);
    CHECK(bus.read(0xbf801078, ~0u) == 0u);
    CHECK(bus.peek(0xbf801450) == 0u);
    CHECK(bus.peek(0xbd000060) == 0u);
    CHECK(bus.eeWrite(0x1000f220, 0x10022));
    CHECK(bus.store(0xbd000020, 0x20));
    CHECK(bus.peek(0xbd000020) == 0x10002u);
    CHECK(bus.store(0xbd000030, 0x410));
    CHECK(bus.eeWrite(0x1000f230, 0x10));
    CHECK(bus.eeRead(0x1000f230) == 0x400u);
    CHECK(bus.store(0xbf801534, 0xabcd0000));
    CHECK(bus.store(0xbf801534, 0x20, 0xffff));
    CHECK(bus.peek(0xbf801534) == 0xabcd0020u);
}

void linkedImports() {
    Machine g;
    CHECK(place(g, provider, 0x4000, "test-v1"));
    CHECK(g.bus.store(0x401c, 0x4000) && g.bus.store(0x4020, 0x4004));
    g.cpu.pc = 0x4000;
    CHECK(g.run(1) == Stop::deadline);
    CHECK(place(g, caller, 0x5000, "test-v1"));
    g.cpu.pc = 0x5000;
    CHECK(g.run(2) == Stop::deadline);
    g.cpu.pc = 0x5018;
    CHECK(g.run(3) == Stop::unlinked);
    CHECK(g.bus.store(0x5018, 0x08001000));
    CHECK(g.run(3) == Stop::mutation);
    CHECK(g.bus.store(0x5018, 0x08001001));
    CHECK(g.run(5) == Stop::deadline && g.cpu.r[2] == 42);
    g.cpu.pc = 0x5018;
    CHECK(g.bus.store(0x4010, 0x102));
    CHECK(g.run(6) == Stop::mutation);
    CHECK(g.bus.store(0x4010, 0x101));
    CHECK(g.bus.store(0x4010, 0x100));
    CHECK(g.run(6) == Stop::mutation);
    CHECK(g.bus.store(0x400c, 0x5004));
    CHECK(g.bus.store(0x500c, 0x20101));
    CHECK(g.run(6) == Stop::deadline);
    g.cpu.pc = 0x5018;
    g.cpu.slot.reset();
    CHECK(g.bus.store(0x400c, 0x5000));
    CHECK(g.run(7) == Stop::mutation);
    CHECK(g.bus.store(0x4010, 0x101));
    CHECK(g.bus.store(0x4020, 0));
    CHECK(g.run(7) == Stop::mutation);
}

void aliasWrite() {
    Machine v;
    CHECK(v.bus.store(0x80, 0x2402002a));
    CHECK(v.expect(sample, sample.authored, "test-v1"));
    v.cpu.pc = 0x80000080;
    CHECK(v.run(1) == Stop::deadline && v.cpu.r[2] == 42);
    CHECK(v.bus.store(0xa0000080, 0));
    v.cpu.pc = 0x80;
    CHECK(v.run(2) == Stop::mutation);
}

void exceptions() {
    Machine g;
    CHECK(place(g, traps, 0x2000, "test-v1"));
    g.cpu.pc = 0x2000;
    g.cpu.cop[12] = 0x400003;
    CHECK(g.run(1) == Stop::deadline && !g.cpu.r[2]);
    CHECK(g.run(2) == Stop::deadline && g.cpu.r[2] == 0x1f);
    CHECK(g.run(3) == Stop::exception && g.cpu.pc == 0xbfc00180);
    CHECK(g.cpu.cop[14] == 0x2004 && g.cpu.cop[13] == 0x80000010 && g.cpu.cop[8] == 1);
    g.cpu.pc = 0x200c;
    CHECK(g.run(4) == Stop::deadline && (g.cpu.cop[12] & 63) == 3);
    g.cpu.r[1] = 0x7fffffff;
    for (Word i = 0; i < 4; ++i) {
        g.cpu.pc = 0x2010 + i * 4;
        CHECK(g.run(5 + i) == Stop::exception);
        const Word codes[] = {8, 9, 12, 5};
        CHECK(g.cpu.cop[13] == codes[i] * 4);
    }
    g.cpu.pc = 0x2020;
    CHECK(g.run(9) == Stop::exception && g.cpu.cop[13] == 0x2000002cu);
    g.cpu.pc = 0x2024;
    CHECK(g.run(10) == Stop::exception && g.cpu.cop[13] == 40u);
    CHECK(g.bus.store(0, 77));
    g.cpu.pc = 0x2028;
    CHECK(g.run(12) == Stop::exception && g.cpu.r[5] == 77);
    g.cpu.pc = 0x2001;
    CHECK(g.run(13) == Stop::exception && g.cpu.cop[8] == 0x2001);
}

void delayedLoads() {
    Machine g;
    CHECK(place(g, memory, 0x2000, "test-v1"));
    g.cpu.pc = 0x2000;
    g.cpu.r[1] = 0xddccbbaa;
    g.cpu.r[2] = 0x44332211;
    for (Cycle i = 1; i <= 16; ++i)
        CHECK(g.run(i) == Stop::deadline);
    CHECK(g.cpu.r[4] == 0 && g.cpu.r[5] == 0xddccbbaa);
    CHECK(g.cpu.r[6] == 0x11ddccbb);
    CHECK(g.bus.peek(8) == 0x00ddccbbu && g.bus.peek(12) == 0xccbbaa00);
    CHECK(g.cpu.r[3] == 9 && g.cpu.r[7] == 0x44332211 && g.cpu.r[8] == 0xddccbbaa);
}

void branchesAndLinks() {
    Machine g;
    CHECK(place(g, branches, 0x2000, "test-v1"));
    g.cpu.pc = 0x2000;
    g.cpu.r[6] = 0x2004;
    CHECK(g.run(1) == Stop::deadline && g.cpu.pc == 0x2004 && g.cpu.slot);
    CHECK(g.run(2) == Stop::deadline && g.cpu.pc == 0x200c && g.cpu.r[4] == 42);
    CHECK(g.run(3) == Stop::deadline && g.cpu.slot && !g.cpu.slot->taken);
    CHECK(g.run(4) == Stop::deadline && g.cpu.pc == 0x2014 && g.cpu.r[5] == 3);
    CHECK(g.run(5) == Stop::deadline && g.cpu.r[6] == 0x201c);
    CHECK(g.run(6) == Stop::deadline && g.cpu.pc == 0x2004 && g.cpu.r[7] == 4);
    CHECK(g.run(7) == Stop::deadline && g.cpu.pc == 0x2008);
}

void integerEdges() {
    Machine g;
    CHECK(place(g, arithmetic, 0x2000, "test-v1"));
    g.cpu.pc = 0x2000;
    CHECK(g.run(12) == Stop::deadline);
    CHECK(g.cpu.r[0] == 0 && g.cpu.r[4] == 0xfffffffau && g.cpu.r[5] == 0xffffffffu);
    CHECK(g.cpu.r[6] == 1 && g.cpu.r[9] == 0x80000000u);
}

void romWindows() {
    Machine rom;
    std::vector<unsigned char> bytes(0x400000);
    bytes[0] = 42;
    bytes[2] = 2;
    bytes[3] = 0x24;
    CHECK(!rom.bus.mount(std::span(bytes).first(4)));
    CHECK(rom.bus.mount(bytes));
    CHECK(rom.bus.store(0xbf801010, 0x12345678));
    CHECK(rom.bus.peek(0x1f801010) == 0x12345678u);
    CHECK(!rom.bus.store(0xbf801024, 1));
    CHECK(rom.bus.store(0xbfc00000, 0));
    CHECK(rom.bus.peek(0x9fc00000) == 0x2402002au);
    CHECK(rom.bus.peek(0x1ffffffc) == 0u);
    CHECK(!rom.bus.peek(0x20000000));
    CHECK(!rom.mapRom(sample, ImageOffset{0x400000}, "test-v1"));
    CHECK(rom.mapRom(sample, ImageOffset{0}, "test-v1"));
    rom.cpu.pc = 0xbfc00000;
    CHECK(rom.run(1) == Stop::deadline && rom.cpu.r[2] == 42);
    rom.cpu.pc = 0xbfc00004;
    CHECK(rom.run(2) == Stop::coverage);
}

void missingRom1() {
    Machine m;
    CHECK(place(m, probe, 0x2000, "test-v1"));
    m.cpu.pc = 0x2000;
    m.cpu.r[4] = 0xbe000000;
    try {
        (void)m.run(2);
        CHECK(false);
    } catch (const std::runtime_error& error) {
        CHECK(std::string_view(error.what()).find("ROM1") != std::string_view::npos);
        CHECK(m.cpu.pc == 0x2000 && !m.cpu.cycles && !m.cpu.load);
    }
}

void dvdRom() {
    std::vector<unsigned char> bios(0x400000), dvd(0x200000);
    dvd[0] = 0x12;
    dvd[1] = 0x34;
    dvd[2] = 0x56;
    dvd[3] = 0x78;
    dvd.back() = 0xab;
    Machine m;
    auto& bus = m.bus;
    CHECK(!bus.mount(bios, std::span(dvd).first(dvd.size() - 1)));
    CHECK(bus.mount(bios, dvd) && !bus.mount(bios, dvd));
    CHECK(!bus.peek(0x1dfffffc) && !bus.peek(0xbe200000) && !bus.peek(0xbe1fffff));
    CHECK(bus.peek(0x1e1ffffc) == 0xab000000u && bus.peek(0xbfc00000) == 0u);
    CHECK(bus.store(0x9e000000, 0xdeadbeef));
    CHECK(bus.read(0x1e000000, 0xffff0000) == 0x78560000u);
    bus.retireKernel();
    CHECK(bus.read(0x9e000000, 0xff00) == 0x3400u);
    m.hardReset();
    CHECK(place(m, probe, 0x2000, "test-v1"));
    m.cpu.pc = 0x2000;
    m.cpu.r[4] = 0xbe000000;
    bus.enableTrace(true);
    CHECK(m.run(2) == Stop::deadline && m.cpu.r[2] == 0x78563412);
    CHECK(bus.events.size() == 1 && bus.events[0].address == 0xbe000000 && !bus.events[0].value);
}

void slimDvdRom() {
    std::vector<unsigned char> bios(0x400000), dvd(0x400000);
    dvd.back() = 0xcd;
    Bus slim;
    CHECK(slim.mount(bios, dvd));
    slim.enableTrace(true);
    CHECK(slim.read(0xbe3ffffc, ~0u) == 0xcd000000u);
    CHECK(slim.events.size() == 1 && !slim.events[0].value);
    CHECK(slim.store(0x9e3ffffc, 0) && slim.peek(0x1e3ffffc) == 0xcd000000u);
    CHECK(!slim.peek(0xbe400000) && !slim.store(0xbe400000, 0));
}

#ifdef _WIN32
void dvdSelection() {
    wchar_t name[MAX_PATH]{};
    CHECK(GetTempFileNameW(std::filesystem::temp_directory_path().c_str(), L"dvd", 0, name));
    auto reject = [&](std::string_view bios, std::string_view reason) {
        try {
            (void)leaseRom1(name, bios);
            CHECK(false);
        } catch (const std::runtime_error& e) {
            const std::string_view error(e.what());
            CHECK(error.find("ROM1") != error.npos && error.find(reason) != error.npos);
        }
    };
    reject("other family", "ROM0");
    reject(us39001.rom0Sha256, "size");
    {
        std::ofstream file(std::filesystem::path(name), std::ios::binary);
        CHECK(file << std::string(smallDvdSize, 'Z'));
    }
    {
        Lease image(name, smallDvdSize, "ed9cb38038a1ac108e326dd99bf60913a486e38b", Digest::sha1);
        CHECK(image.slice(smallDvdSize - 1, 1)[0] == 'Z');
        CHECK(!DeleteFileW(name) && GetLastError() == ERROR_SHARING_VIOLATION);
    }
    reject(us39001.rom0Sha256, "digest");
    reject(us77001.rom0Sha256, "size");
    std::filesystem::resize_file(name, 0x400000);
    reject(us39001.rom0Sha256, "size");
    reject(us77001.rom0Sha256, "digest");
    CHECK(DeleteFileW(name));
    reject(us39001.rom0Sha256, "read-only");
}
#endif

void idleLink() {
    Bus link;
    CHECK(link.read(0xbf80847c, ~0u) == 0x10000001u);
    CHECK(!link.store(0xbf80847c, 0));
    CHECK(link.read(0x1f808400, ~0u) == 0xffc00001u);
    CHECK(!link.store(0xbf808414, 0x400003ab, 0xffff));
    CHECK(link.store(0xbf808414, 0x400003ab));
    CHECK(link.peek(0xbf808414) == 0u);
    CHECK(link.store(0xbf808414, 0x83000000));
    CHECK(link.peek(0xbf808414) == 0x030003abu);
    CHECK(link.store(0xbf80844c, 7) && link.peek(0xbf80844c) == 7u);
    for (Word addr : {0xbf808420u, 0xbf808428u, 0xbf808430u})
        CHECK(link.store(addr, ~0u) && link.peek(addr) == 0u);
    link.resetHardware();
    CHECK(link.peek(0xbf80844c) == 0u && link.peek(0xbf808414) == 0u);
    CHECK(link.store(0xbf808414, 0x83000000) && link.peek(0xbf808414) == 0x03000300u);
}

void pendingLines() {
    Machine irq;
    CHECK(place(irq, sample, 0x2000, "test-v1"));
    irq.cpu.pc = 0x2000;
    irq.bus.raise(1);
    CHECK(irq.bus.store(0xbf801078, 1));
    CHECK(irq.bus.store(0xbf801074, 1));
    irq.cpu.cop[12] = 0x101;
    CHECK(irq.run(1) == Stop::deadline && irq.cpu.cop[13] == 0x400);
    irq.cpu.cop[12] = 0x401;
    CHECK(irq.run(2) == Stop::exception && irq.cpu.pc == 0x80000080);
    CHECK(irq.cpu.cop[14] == 0x2004 && irq.cpu.cop[13] == 0x400);
    CHECK(irq.bus.store(0xbf801070, 0, 255));
    CHECK(irq.run(3) == Stop::coverage && !irq.cpu.cop[13]);
}

void peerEvents() {
    Machine timeline;
    CHECK(place(timeline, branches, 0x2000, "test-v1"));
    timeline.cpu.pc = 0x2000;
    timeline.cpu.r[6] = 0x2004;
    for (Word i = 1; i <= 80; ++i)
        CHECK(timeline.clock.post(2, Event::command, i));
    CHECK(timeline.clock.post(2, Event::line, 0x100));
    CHECK(timeline.clock.post(2, Event::line, 2));
    CHECK(timeline.clock.advanceEE(7) == 0u);
    CHECK(timeline.clock.advanceEE(8) == 1u);
    CHECK(timeline.run(2) == Stop::deadline && timeline.bus.eeRead(0x1000f200) == 0u);
    CHECK(timeline.clock.advanceEE(9) == 3u);
    CHECK(timeline.run(3) == Stop::deadline && timeline.bus.eeRead(0x1000f200) == 80u);
    CHECK(timeline.bus.peek(0x1f801070) == 0x102u);
    CHECK(timeline.clock.post(3, Event::line, 4));
    timeline.clock.cancel();
    CHECK(timeline.run(4) == Stop::deadline && timeline.bus.peek(0x1f801070) == 0x102u);
}

void counterEdges() {
    Bus timers;
    CHECK(timers.store(0x1f801128, 2));
    CHECK(timers.store(0x1f801124, 0x258));
    for (int i = 0; i < 15; ++i)
        timers.tick();
    CHECK(timers.peek(0x1f801120) == 1u && timers.peek(0x1f801070) == 0u);
    timers.tick();
    CHECK(timers.peek(0x1f801120) == 0u && timers.peek(0x1f801070) == 64u);
    CHECK((*timers.read(0x1f801124, ~0u) & 0x800) != 0);
    CHECK((*timers.read(0x1f801124, ~0u) & 0x800) == 0);
    CHECK(timers.store(0xbf8014a4, 0x20));
    CHECK(timers.store(0xbf8014a0, ~0u));
    timers.tick();
    CHECK(timers.peek(0x1f801070) == 0x10040u);
    CHECK(timers.store(0xbf801114, 5));
    timers.tick();
    CHECK(timers.peek(0xbf801110) == 0u);
    timers.video(Blank::vertical, true);
    timers.tick();
    timers.video(Blank::vertical, false);
    timers.tick();
    CHECK(timers.peek(0xbf801110) == 1u && timers.peek(0x1f801070) == 0x10841u);
}

void dmaRegisters() {
    Bus bus;
    CHECK(bus.peek(0xbf8010f0) == 0x07777777u);
    CHECK(bus.store(0xbf801540, 0xa0003000));
    CHECK(bus.peek(0x1f801540) == 0x3000u);
    CHECK(bus.store(0xbf80152c, 0x80001000));
    CHECK(bus.peek(0x1f80152c) == 0x1000u);
    CHECK(bus.store(0x1f801544, 0x00020001));
    CHECK(bus.store(0x1f801544, 0x24, 0xff));
    CHECK(bus.peek(0x1f801544) == 0x00020024u);
    CHECK(bus.store(0xbf801548, 0x01000201));
    bus.tick();
    CHECK(bus.peek(0xbf801548) == 0x01000201u);
    CHECK(bus.peek(0xbf801540) == 0x3000u);
}

void dmaArbitration() {
    Bus bus;
    constexpr Word cd = 0xbf8010b0, tx = 0xbf801540;
    CHECK(bus.store(0x400, 0x12345678) && bus.store(0x404, 0xcafebabe));
    CHECK(bus.store(cd, 0x500) && bus.store(cd + 4, 0x00020001));
    CHECK(bus.store(cd + 8, 0x01000200));
    CHECK(bus.store(tx, 0x400) && bus.store(tx + 4, 0x00010002));
    CHECK(bus.store(tx + 8, 0x01000201));
    CHECK(bus.store(0x1f8010f0, 0x9000));
    CHECK(bus.store(0x1f801570, 0x90000));
    const DmaRequest requests[] = {{3, 0x87654321}, {11, {}}};
    CHECK(!bus.tick(requests));
    CHECK(bus.store(0x1f801578, 1));
    CHECK(!bus.tick());
    const auto first = bus.tick(requests);
    CHECK(first && first->channel == 11 && first->data == 0x12345678);
    CHECK(bus.peek(tx) == 0x404u && bus.peek(tx + 4) == 0x10002u);
    CHECK(bus.store(0x1f8010f0, 0x8000));
    CHECK(bus.store(0x1f801578, 0) && !bus.tick(requests));
    CHECK(bus.store(0x1f801578, 1));
    const auto second = bus.tick(requests);
    CHECK(second && second->channel == 11 && second->data == 0xcafebabe);
    CHECK(bus.peek(tx + 8) == 0x201u && bus.peek(tx + 4) == 2u);
    CHECK(bus.peek(0x500) == 0u && bus.tick(requests));
    CHECK(bus.peek(0x500) == 0x87654321u && bus.peek(cd + 4) == 0x10001u);
    CHECK(bus.store(cd + 8, 0) && !bus.tick(requests) && bus.peek(0x504) == 0u);
}

void dmaBoundary() {
    Bus bus;
    constexpr Word rx = 0xbf801550;
    CHECK(bus.store(0x1f801578, 1));
    CHECK(bus.store(rx, 0x1ffffc) && bus.store(rx + 4, 0x10000));
    CHECK(bus.store(rx + 8, 0x41000200));
    const DmaRequest requests[] = {{12, 0x12345678}};
    CHECK(!bus.tick(requests));
    CHECK(bus.store(0x1f801570, 0x800000));
    CHECK(bus.tick(requests) && bus.peek(0x1ffffc) == 0x12345678u);
    CHECK(bus.peek(rx + 4) == 0x10000u && bus.peek(rx + 8) == 0x41000200u);
    CHECK(!bus.tick(requests) && bus.peek(0) == 0u);
    CHECK(bus.peek(rx) == 0x200000u && bus.peek(rx + 8) == 0x40000200u);
    CHECK((*bus.peek(0x1f8010f4) & 0x8000) != 0);
    CHECK(bus.store(0xbf801560, 0) && bus.store(0xbf801564, 0));
    CHECK(!bus.peek(0xbf801560));
    CHECK(bus.store(0xbf801568, 0));
    CHECK(!bus.store(0xbf801568, 0x01000201));
}

void dmaInterrupts() {
    Bus bus;
    constexpr Word dicr = 0x1f8010f4, dicr2 = 0x1f801574, stat = 0x1f801070;
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f8010f0, 0x8000));
    CHECK(bus.store(0x1f801570, 0x800000));
    CHECK(bus.store(dicr, 0x00880008) && bus.store(dicr2, 0x00200000));
    CHECK(bus.store(0x1f8010b4, 0x20001) && bus.store(0x1f8010b8, 0x01000200));
    const DmaRequest cd[] = {{3, 45}};
    CHECK(bus.tick(cd) && bus.peek(0) == 45u);
    CHECK(bus.peek(dicr) == 0x88880008u && bus.peek(stat) == 8u);
    CHECK(!bus.interrupt());
    CHECK(bus.store(stat + 4, 8) && bus.store(stat + 8, 1) && bus.interrupt());
    CHECK(bus.store(dicr, 0, 0xff) && bus.peek(dicr) == 0x88880000u);
    CHECK(bus.store(dicr, 0x08000000, 0xff000000) && bus.peek(dicr) == 0x880000u);
    CHECK(bus.interrupt() && bus.store(stat, ~8u) && !bus.interrupt());
    CHECK(bus.tick(cd) && bus.peek(dicr) == 0x88880000u);
    CHECK(bus.store(0x1f801554, 0x10001) && bus.store(0x1f801558, 0x41000200));
    const DmaRequest rx[] = {{12, 46}};
    CHECK(bus.tick(rx) && bus.peek(dicr2) == 0x20200000u);
    CHECK(bus.store(dicr, 0x08000000, 0xff000000) && bus.peek(dicr) == 0x80880000u);
    CHECK(bus.store(dicr2, 0x20000000, 0xff000000));
    CHECK(bus.peek(dicr2) == 0x200000u && bus.peek(dicr) == 0x880000u);
    CHECK(bus.store(stat, ~8u) && !bus.interrupt());
}

void dmaMasksAndReset() {
    Bus bus;
    constexpr Word dicr = 0x1f8010f4, stat = 0x1f801070;
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f8010f0, 0x8000));
    const DmaRequest cd[] = {{3, 89}};
    for (const Word control : {0x00080000u, 0x00800000u}) {
        CHECK(bus.store(dicr, control));
        CHECK(bus.store(0x1f8010b4, 0x10001) && bus.store(0x1f8010b8, 0x01000200));
        CHECK(bus.tick(cd) && bus.peek(dicr) == control && bus.peek(stat) == 0u);
    }
    CHECK(bus.store(dicr, 0x00880000) && bus.store(0x1f80157c, 3));
    CHECK(bus.store(0x1f8010b4, 0x10001) && bus.store(0x1f8010b8, 0x01000200));
    CHECK(bus.tick(cd) && bus.peek(dicr) == 0x88880000u && bus.peek(stat) == 0u);
    CHECK(bus.store(0x1f80157c, 1) && bus.peek(stat) == 8u);
    CHECK(bus.store(0x1f8010b4, 0x10002) && bus.store(0x1f8010b8, 0x01000200));
    CHECK(bus.tick(cd));
    bus.retireKernel();
    CHECK(!bus.tick(cd) && bus.peek(16) == 0u);
    CHECK(bus.peek(stat) == 0u && bus.peek(dicr) == 0x00880000u);
}

struct ReadOnlyCard final : ps2x::iop::CardStore {
    Error programPage(ps2x::iop::nand::PageIndex,
                      std::span<const std::uint8_t, ps2x::iop::nand::pageSize>) noexcept override {
        return Error::ReadOnly;
    }
    Error eraseBlock(ps2x::iop::nand::BlockIndex) noexcept override {
        return Error::ReadOnly;
    }
    Error readPage(ps2x::iop::nand::PageIndex,
                   std::span<std::uint8_t, ps2x::iop::nand::pageSize>) noexcept override {
        return Error::Fault;
    }
};

void startCard(Bus& bus) {
    constexpr Word base = 0xbf808200;
    CHECK(bus.store(base, 2 | (4 << 8) | (4 << 18)));
    CHECK(bus.store(0x1000, 0x1181));
    CHECK(bus.store(0x1ffc, 123) && bus.store(0x2090, 456));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x880000));
    CHECK(bus.store(0x1f8010f4, 0x800000) && bus.store(0x1f801574, 0x300000));
    CHECK(bus.store(0x1f801540, 0x1000) && bus.store(0x1f801544, 0x10024));
    CHECK(bus.store(0x1f801548, 0x01000201));
    CHECK(bus.store(0x1f801550, 0x2000) && bus.store(0x1f801554, 0x10024));
    CHECK(bus.store(0x1f801558, 0x41000200));
    CHECK(bus.store(base + 0x68, 1));
}

void cardDma() {
    constexpr Word base = 0xbf808200, stat = 0x1f801070;
    ReadOnlyCard store;
    Bus bus;
    startCard(bus);
    for (int i = 0; i < 36; ++i)
        bus.tick();
    CHECK(bus.peek(0x1f801574) == 0x10300000u && bus.peek(stat) == 8u);
    CHECK(bus.peek(0x2000) == 0u);
    CHECK(bus.store(0x1f801574, 0x10000000, 0xff000000) && bus.store(stat, ~8u));
    for (int i = 0; i < 6000; ++i)
        bus.tick();
    CHECK(bus.peek(stat) == 0x20008u && bus.peek(0x1f801574) == 0x20300000u);
    CHECK(bus.peek(0x1ffc) == 123u && bus.peek(0x2090) == 456u);
    CHECK(bus.peek(0x2000) == ~0u && bus.peek(0x208c) == ~0u);
    CHECK(bus.peek(base + 0x6c) == 0x1d100u && bus.peek(base + 0x80) == 1u);
    bus.mountCard(0, &store);
    bus.resetHardware();
    startCard(bus);
    for (int i = 0; i < 6000; ++i)
        bus.tick();
    CHECK(bus.peek(0x2000) == 0x552b0000u && bus.peek(0x2004) == ~0u);
    CHECK(bus.peek(base + 0x6c) == 0x1100u);
    bus.resetHardware();
    startCard(bus);
    bus.tick();
    CHECK(bus.store(0x1f801548, 0));
    CHECK(!(bus.peek(0x1f801558).value() & 0x01000000));
    startCard(bus);
    for (int i = 0; i < 100; ++i)
        bus.tick();
    bus.retireKernel();
    for (int i = 0; i < 6000; ++i)
        bus.tick();
    CHECK(bus.peek(stat) == 0u && bus.peek(base + 0x80) == 0u && bus.peek(0x2000) == 0u);
}

void sif1(bool receiveFirst) {
    std::array<Word, 256> ee{};
    Bus bus;
    CHECK(bus.attachEE(ee));
    constexpr Word tx = 0x1000c400, rx = 0xbf801530;
    constexpr Word dstat = 0x1000e010, dicr2 = 0xbf801574;
    CHECK(bus.eeWrite(0x1000e000, 1) && bus.eeWrite(dstat, 1u << 22));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x8000));
    CHECK(bus.store(0x1f8010f4, 0x800000) && bus.store(dicr2, 0x80000));
    // Two REF descriptors. The first tag has IRQ but no end flag.
    ee[0] = 0x30000002;
    ee[1] = 0x100;
    ee[4] = 2;
    ee[5] = 0x120;
    ee[64] = 0x40002000;
    ee[65] = 4;
    ee[68] = 17;
    ee[71] = 18;
    ee[72] = 0x80002100;
    ee[73] = 4;
    ee[76] = 19;
    ee[79] = 20;
    const auto receive = [&] {
        CHECK(bus.store(rx + 4, 32, 0xffff) && bus.store(rx + 8, 0x41000300));
    };
    if (receiveFirst)
        receive();
    else
        CHECK(bus.eeWrite(tx + 0x30, 0) && bus.eeWrite(tx, 0x105));
    for (int i = 0; i < 12; ++i)
        bus.tick();
    CHECK(bus.peek(0x2000) == 0u && bus.peek(0x1f801070) == 0u);
    if (receiveFirst)
        CHECK(bus.eeWrite(tx + 0x30, 0) && bus.eeWrite(tx, 0x105));
    else
        receive();
    CHECK(bus.peek(0x2100) == 0u && bus.peek(rx + 8) == 0x41000300u);
    for (int i = 0; i < 32 && bus.peek(0x200c) == 0u; ++i)
        bus.tick();
    CHECK(bus.peek(0x2000) == 17u && bus.peek(0x200c) == 18u);
    CHECK(bus.peek(0x2010) == 0u && bus.peek(0x2100) == 0u);
    CHECK(bus.peek(dicr2) == 0x80000u && bus.peek(rx + 8) == 0x41000300u);
    for (int i = 0; i < 16; ++i)
        bus.tick();
    CHECK(bus.peek(0x2100) == 19u && bus.peek(0x210c) == 20u && bus.peek(0x2110) == 0u);
    CHECK(bus.peek(rx) == 0x2110u && bus.peek(rx + 8) == 0x40000300u);
    CHECK(bus.peek(dicr2) == 0x08080000u && bus.peek(0x1f801070) == 8u);
    CHECK(bus.eeRead(dstat) == 0x400040u && bus.eeInterrupt());
    CHECK(bus.eeWrite(dstat, 0x40) && !bus.eeInterrupt());
    CHECK(bus.eeRead(tx + 0x30) == 0x20u && bus.eeRead(tx + 0x20) == 0u);
}

void sif1Pressure() {
    constexpr Word tx = 0x1000c400, dstat = 0x1000e010, rx = 0x1f801538;
    std::array<Word, 160> ee{};
    ee[0] = 0xc0002800;
    ee[1] = 132;
    ee[4] = 0x1111;
    ee[135] = 0x2222;
    Bus bus;
    CHECK(bus.attachEE(ee) && !bus.attachEE(ee));
    CHECK(bus.eeWrite(0x1000e000, 1) && bus.eeWrite(tx + 0x20, 34));
    CHECK(bus.eeWrite(tx, 0x101));
    for (int i = 0; i < 64; ++i)
        bus.tick();
    CHECK(bus.eeRead(tx + 0x20) == 2u && bus.eeRead(tx) == 0x101u && bus.eeRead(dstat) == 0u);
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x8000));
    CHECK(bus.store(0x1f8010f4, 0x800000) && bus.store(0x1f801574, 0x400));
    CHECK(bus.store(rx, 0x41000300));
    for (int i = 0; i < 132; ++i)
        bus.tick();
    CHECK(bus.eeRead(dstat) == 0x40u && !bus.eeInterrupt());
    CHECK(bus.peek(0x2800) == 0x1111u && bus.peek(0x2a0c) == 0u && bus.peek(0x1f801070) == 0u);
    bus.tick();
    CHECK(bus.peek(0x2a0c) == 0x2222u && bus.peek(0x1f801574) == 0x08000400u);
    CHECK(bus.peek(0x1f801070) == 8u && bus.peek(rx) == 0x40000300u);
    CHECK(bus.eeWrite(tx + 0x30, 0xfffffff0) && bus.eeWrite(tx, 0x105));
    bus.tick();
    CHECK(bus.eeRead(dstat) == 0x8040u && bus.eeInterrupt());
    CHECK(bus.eeWrite(dstat, 0x8040) && !bus.eeInterrupt());
}

void sif1Abort() {
    constexpr Word tx = 0x1000c400, rx = 0x1f801538;
    std::array<Word, 8> ee{0x80003000, 4, 0, 0, 1, 2, 3, 4};
    Bus bus;
    CHECK(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x8000));
    CHECK(bus.store(rx, 0x41000300));
    CHECK(bus.eeWrite(tx + 0x20, 2) && bus.eeWrite(tx, 0x101));
    bus.tick();
    bus.tick();
    CHECK(bus.peek(0x3000) == 1u && bus.store(rx, 0));
    CHECK(bus.store(rx, 0x41000300));
    ee[0] = 0x80004000;
    bus.tick();
    CHECK(bus.eeWrite(tx + 0x10, 0) && bus.eeWrite(tx + 0x20, 2) && bus.eeWrite(tx, 0x101));
    for (int i = 0; i < 8; ++i)
        bus.tick();
    CHECK(bus.peek(0x3004) == 0u && bus.peek(0x4000) == 1u && bus.peek(0x400c) == 4u);
    CHECK(bus.store(rx, 0x41000300));
    CHECK(bus.eeWrite(tx + 0x10, 0) && bus.eeWrite(tx + 0x20, 2) && bus.eeWrite(tx, 0x101));
    bus.tick();
    bus.tick();
    CHECK(bus.eeWrite(tx, 0) && bus.peek(rx) == 0x40000300u);
}

void sif1RejectedTag() {
    std::array<Word, 8> ee{0x80002001, 4, 0, 0, 1, 2, 3, 4};
    Bus bus;
    CHECK(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x8000));
    CHECK(bus.store(0x1f801538, 0x41000300));
    CHECK(bus.eeWrite(0x1000c420, 2) && bus.eeWrite(0x1000c400, 0x101));
    for (int i = 0; i < 8; ++i)
        bus.tick();
    CHECK(bus.peek(0x2000) == 0u && bus.peek(0x1f8010f4) == 0x80008000u);
    CHECK(bus.eeRead(0x1000e010) == 0u && bus.eeRead(0x1000c400) == 1u);
}

void sif1Padding() {
    std::array<Word, 16> ee{0x40002000, 3, 0, 0, 1, 2, 3, 0x55555555,
                            0x80003000, 1, 0, 0, 4, 5, 6, 7};
    Bus bus;
    CHECK(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x8000));
    CHECK(bus.store(0x1f8010f4, 0x800000) && bus.store(0x1f801574, 0x400));
    CHECK(bus.store(0x1f801538, 0x41000300));
    CHECK(bus.eeWrite(0x1000c420, 4) && bus.eeWrite(0x1000c400, 0x101));
    for (int i = 0; i < 4; ++i)
        bus.tick();
    CHECK(bus.peek(0x2008) == 3u && bus.peek(0x200c) == 0u && bus.peek(0x1f801070) == 8u);
    CHECK(bus.peek(0x1f801538) == 0x41000300u);
    CHECK(bus.store(0x1f801574, 0x08000000, 0xff000000) && bus.store(0x1f801070, ~8u));
    for (int i = 0; i < 4; ++i)
        bus.tick();
    CHECK(bus.peek(0x3000) == 4u && bus.peek(0x3004) == 0u && bus.peek(0x1f801070) == 0u);
    CHECK(bus.peek(0x1f801538) == 0x40000300u);
}

void sif0(bool sendFirst) {
    constexpr Word tx = 0x1f801520, rx = 0x1000c000, dstat = 0x1000e010;
    std::array<Word, 256> ee{};
    Bus bus;
    CHECK(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1));
    CHECK(bus.eeWrite(dstat, 0x200000));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x800));
    CHECK(bus.store(0x1f8010f4, 0x800000) && bus.store(0x1f801574, 0x40000));
    const Word tags[] = {0x2000, 4, 0x10000001, 0x100,
                         0x80002100, 6, 0x90000002, 0x180, 0x5353, 0x6363};
    for (Word i = 0; i < std::size(tags); ++i)
        CHECK(bus.store(0x1000 + 4 * i, tags[i]));
    for (Word i = 0; i < 6; ++i) {
        CHECK(bus.store(0x2000 + 4 * i, 10 + i));
        CHECK(bus.store(0x2100 + 4 * i, 20 + i));
    }
    const auto send = [&] {
        CHECK(bus.store(tx + 12, 0x1000) && bus.store(tx + 8, 0x01000701));
    };
    if (sendFirst)
        send();
    else
        CHECK(bus.eeWrite(rx, 0x184));
    for (int i = 0; i < 32; ++i)
        bus.tick();
    CHECK(!bus.eeInterrupt() && ee[64] == 0 && ee[96] == 0);
    if (sendFirst)
        CHECK(bus.eeWrite(rx, 0x184));
    else
        send();
    for (int i = 0; i < 40 && !bus.eeInterrupt(); ++i) {
        CHECK(bus.eeRead(dstat) == 0x200000u);
        bus.tick();
    }
    CHECK(bus.eeInterrupt() && bus.eeRead(dstat) == 0x200020u);
    CHECK(ee[63] == 0 && ee[64] == 10 && ee[67] == 13 && ee[68] == 0);
    CHECK(ee[95] == 0 && ee[96] == 20 && ee[101] == 25 && ee[104] == 0);
    CHECK(ee[102] == 22 && ee[103] == 23);
    CHECK(bus.eeRead(rx + 0x10) == 0x1a0u && bus.eeRead(rx + 0x20) == 0u);
    CHECK(bus.peek(tx + 12) == 0x1020u && bus.peek(tx) == 0x2118u && bus.peek(tx + 8) == 0x701u);
    CHECK(bus.peek(0x1f801574) == 0x04040000u && bus.peek(0x1f801070) == 8u);
    CHECK(bus.eeWrite(dstat, 0x20) && !bus.eeInterrupt());
}

void sif0Pressure() {
    constexpr Word tx = 0x1f801520, rx = 0x1000c000, dstat = 0x1000e010;
    std::array<Word, 144> ee{};
    Bus bus;
    CHECK(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x800));
    CHECK(bus.store(0x1000, 0x80002000) && bus.store(0x1004, 132));
    CHECK(bus.store(0x1008, 0x70000021) && bus.store(0x100c, 16));
    CHECK(bus.store(0x2000, 0x55) && bus.store(0x220c, 0x99));
    CHECK(bus.store(tx + 12, 0x1000) && bus.store(tx + 8, 0x01000701));
    for (int i = 0; i < 160; ++i)
        bus.tick();
    CHECK(bus.peek(tx) == 0x21f0u && bus.peek(tx + 8) == 0x01000701u);
    CHECK(!bus.store(tx + 12, 0x2000) && !bus.store(tx + 8, 0x01000701));
    CHECK(bus.eeWrite(rx, 0x104));
    for (int i = 0; i < 34; ++i)
        bus.tick();
    CHECK(ee[4] == 0x55 && ee[135] == 0x99 && bus.eeRead(dstat) == 0u);
    CHECK(bus.peek(tx + 8) == 0x701u && !bus.eeInterrupt());
    bus.tick();
    CHECK(bus.eeRead(dstat) == 0x20u && !bus.eeInterrupt());
    CHECK(bus.eeWrite(dstat, 0x200000) && bus.eeInterrupt());
    CHECK(bus.eeWrite(dstat, 0x20) && !bus.eeInterrupt());
    CHECK(bus.store(0x100c, 0xfffffff0));
    CHECK(bus.store(tx + 12, 0x1000) && bus.store(tx + 8, 0x01000701));
    CHECK(bus.eeWrite(rx, 0x104));
    for (int i = 0; i < 12; ++i)
        bus.tick();
    CHECK(bus.eeRead(dstat) == 0x208000u && bus.eeInterrupt());
    CHECK(bus.peek(tx + 8) == 0x701u && ee[0] == 0 && ee[143] == 0);
}

void queuedChains() {
    Machine m;
    CHECK(place(m, branches, 0x2000, "test-v1"));
    m.cpu.pc = 0x2000;
    m.cpu.r[6] = 0x2004;
    std::array<Word, 64> ee{};
    ee[0] = 2;
    ee[1] = 0x40;
    ee[4] = 2;
    ee[5] = 0x60;
    ee[16] = 0x80003000;
    ee[17] = 4;
    ee[20] = 1234;
    ee[24] = 0x80004000;
    ee[25] = 4;
    ee[28] = 5678;
    auto& bus = m.bus;
    CHECK(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1));
    CHECK(bus.eeWrite(0x1000e010, 0x400000));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f801570, 0x8000));
    CHECK(bus.store(0x1f801538, 0x41000300));
    CHECK(!bus.enqueue(41, 2) && !bus.enqueue(41, 256));
    CHECK(bus.enqueue(41, 0) && !bus.enqueue(41, 16) && bus.enqueue(42, 16));
    CHECK(bus.transfer(41) == Transfer::queued && bus.transfer(42) == Transfer::queued);
    CHECK(m.run(*m.clock.advanceEE(8)) == Stop::deadline);
    CHECK(bus.transfer(41) == Transfer::active && bus.peek(0x3000) == 0u);
    CHECK(m.run(*m.clock.advanceEE(120)) == Stop::peerInterrupt);
    CHECK(m.cpu.cycles == 4 && bus.transfer(41) == Transfer::complete);
    CHECK(bus.transfer(42) == Transfer::queued && bus.peek(0x3000) == 1234u);
    CHECK(bus.eeWrite(0x1000e010, 0x40));
    CHECK(m.run(5) == Stop::deadline && bus.transfer(42) == Transfer::active);
    CHECK(bus.eeWrite(0x1000c400, 0) && bus.transfer(42) == Transfer::cancelled);
    CHECK(m.run(8) == Stop::deadline && bus.peek(0x4000) == 0u && !bus.eeInterrupt());
    CHECK(bus.enqueue(43, 0));
    m.hardReset();
    CHECK(bus.transfer(41) == Transfer::unknown && bus.transfer(43) == Transfer::unknown);
}

void queueFaultAndCancellation() {
    Bus bus;
    std::array<Word, 8> ee{1, 0xfffffff0};
    CHECK(bus.attachEE(ee) && bus.eeWrite(0x1000e000, 1));
    CHECK(!bus.enqueue(0, 0));
    for (Word ticket = 1; ticket <= 16; ++ticket)
        CHECK(bus.enqueue(ticket, 0));
    CHECK(!bus.enqueue(17, 0) && !bus.eeWrite(0x1000c400, 0x105));
    bus.tick();
    CHECK(bus.eeInterrupt() && bus.transfer(1) == Transfer::fault);
    CHECK(bus.transfer(2) == Transfer::cancelled && bus.transfer(16) == Transfer::cancelled);
    CHECK(bus.enqueue(17, 0) && bus.transfer(1) == Transfer::unknown);
    CHECK(bus.eeWrite(0x1000c400, 0) && bus.transfer(17) == Transfer::cancelled);
    bus.retireKernel();
    CHECK(!bus.eeInterrupt() && bus.transfer(17) == Transfer::unknown);
}

void replaceKernel(bool corrupt) {
    Machine m;
    CHECK(place(m, provider, 0x4000, "test-v1"));
    CHECK(m.bus.store(0x401c, 0x4000) && m.bus.store(0x4020, 0x4004));
    m.cpu.pc = 0x4000;
    CHECK(m.run(1) == Stop::deadline);
    CHECK(place(m, sample, 0x2000, "test-v1"));
    m.cpu.pc = 0x2000;
    CHECK(m.run(2) == Stop::deadline);
    CHECK(place(m, transfer, 0x5000, "test-v1"));
    CHECK(m.expect(probe, probe.authored, "test-v1", ModuleSource::update));
    m.allowUpdate(transfer, {0}, probe, {0x2000});
    // Intact data and a forged link alone cannot activate an update.
    CHECK(m.bus.store(0x3000, probe.authored[0]) && m.bus.store(0x3004, probe.authored[1]));
    m.cpu.pc = 0x3000;
    m.cpu.r[31] = 0x5008;
    CHECK(m.run(3) == Stop::coverage && m.clock.epoch() == 0);
    m.cpu.r[31] = 0;
    CHECK(m.bus.store(0x2000, probe.authored[0]));
    CHECK(m.bus.store(0x2004, corrupt ? 1 : probe.authored[1]));
    m.cpu.pc = 0x5000;
    m.cpu.r[4] = 0x2000;
    CHECK(m.run(3) == Stop::deadline && m.cpu.slot && m.clock.epoch() == 0);
    CHECK(m.locate(0x2000)->image == &sample && m.locate(0x4000));
    const auto stop = m.run(4);
    CHECK(m.cpu.pc == 0x2000 && m.cpu.r[5] == 9 && m.cpu.r[31] == 0x5008);
    if (corrupt) {
        CHECK(stop == Stop::mutation && m.clock.epoch() == 0);
        CHECK(m.locate(0x2000)->image == &sample && m.locate(0x4000));
        return;
    }
    CHECK(stop == Stop::deadline && m.clock.epoch() == 1 && !m.locate(0x4000));
    CHECK(m.locate(0x5000)->image == &transfer && m.locate(0x5000)->epoch == 1);
    CHECK(m.locate(0x2000)->image == &probe && m.run(5) == Stop::deadline && m.cpu.load);
    // A jump to an old export must fail even if the provider bytes are intact.
    CHECK(place(m, caller, 0x6000, "test-v1"));
    CHECK(m.bus.store(0x6018, 0x08001001));
    m.cpu.pc = 0x6000;
    CHECK(m.run(6) == Stop::coverage);
}

void resetEpoch() {
    Machine reboot;
    std::vector<unsigned char> bytes(romSize);
    bytes[0] = 42;
    bytes[2] = 2;
    bytes[3] = 0x24;
    CHECK(reboot.bus.mount(bytes));
    CHECK(reboot.mapRom(sample, ImageOffset{0}, "test-v1", RomRole::boot));
    CHECK(place(reboot, branches, 0x4000, "test-v1"));
    reboot.cpu.pc = 0x4000;
    CHECK(reboot.run(1) == Stop::deadline && reboot.cpu.slot);
    CHECK(reboot.clock.post(1, Event::line, 2));
    reboot.hardReset();
    CHECK(!reboot.locate(0x4000) && reboot.locate(0xbfc00000));
    CHECK(!reboot.cpu.slot && reboot.cpu.pc == 0xbfc00000 && reboot.cpu.cop[12] == 0x400000);
    CHECK(reboot.clock.epoch() == 1 && reboot.run(2) == Stop::deadline && reboot.cpu.r[2] == 42);
    CHECK(reboot.bus.peek(0x1f801070) == 0u && reboot.bus.peek(0x4000) == 0u);
}

} // namespace

int main() {
    using namespace iop;
    flagOwnership();
    eeNative();
    eeSuspend();
    linkedImports();
    aliasWrite();
    exceptions();
    delayedLoads();
    branchesAndLinks();
    integerEdges();
    romWindows();
    missingRom1();
    dvdRom();
    slimDvdRom();
#ifdef _WIN32
    dvdSelection();
#endif
    idleLink();
    pendingLines();
    peerEvents();
    counterEdges();
    mechaVersion();
    cancelPowerOffReady();
    driveClock();
    drivePorts();
    discSectors();
    discErrors();
    dmaRegisters();
    dmaArbitration();
    dmaBoundary();
    dmaInterrupts();
    dmaMasksAndReset();
    cardDma();
    sif1(false);
    sif1(true);
    sif1Pressure();
    sif1Abort();
    sif1RejectedTag();
    sif1Padding();
    sif0(false);
    sif0(true);
    sif0Pressure();
    queuedChains();
    queueFaultAndCancellation();
    resetEpoch();
    replaceKernel(true);
    replaceKernel(false);
    Machine m;
    CHECK(!place(m, sample, 0x1000, "wrong"));
    CHECK(place(m, sample, 0x1000, "test-v1"));
    m.cpu.pc = 0x1000;
    CHECK(m.run(1) == Stop::deadline);
    CHECK(m.cpu.r[2] == 42 && m.cpu.pc == 0x1004);
    CHECK(m.run(2) == Stop::coverage);
    CHECK(relocated({Fix::pointer, 0x34}, 0x1000, 0x20) == 0x1034u);
    CHECK(relocated({Fix::jump, 0x0c000010}, 0x9000, 0x20) == 0x0c002410u);
    CHECK(!relocated({Fix::jump, 0x0fffffff}, 0x1000, 0x20));
    CHECK(relocated({Fix::upper, 0x3c020001, 0xfff0}, 0x1000, 0x20) == 0x3c020001u);
    CHECK(relocated({Fix::upper, 0x3c020001, 0xfff0}, 0x9000, 0x20) == 0x3c020002u);
    CHECK(relocated({Fix::lower, 0x2442fff0}, 0x9000, 0x24) == 0x24428ff0u);
}
