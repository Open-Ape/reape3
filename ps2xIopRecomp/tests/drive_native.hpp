#pragma once

namespace {
using namespace iop;
void mechaVersion() {
    std::vector<unsigned char> rom(romSize);
    constexpr Word port = 0xbf402014;
    Bus bus;
    CHECK(bus.mount(rom, {}, {MechaCon::us77001}));
    for (int pass = 0; pass < 2; ++pass) {
        CHECK(!bus.store(port, 3u << 16, 0xff0000));
        CHECK(bus.store(port, 0, 0xff000000));
        CHECK(bus.store(port, 3u << 16, 0xff0000));
        CHECK(bus.read(port, 0xff0000) == 3u << 16);
        CHECK(!bus.store(port, 5u << 16, 0xff0000));
        for (Word byte : {1u, 6u, 10u, 0u}) {
            CHECK(bus.read(port, 0xff000000) == 0u);
            CHECK(bus.read(port + 4, 255) == byte);
        }
        CHECK(bus.read(port, 0xff000000) == 0x40000000u);
        bus.resetHardware();
    }
    CHECK(bus.store(port, 1u << 24, 0xff000000));
    CHECK(!bus.store(port, 3u << 16, 0xff0000));
    bus.retireKernel();
    CHECK(bus.store(port, 0, 0xff000000) && bus.store(port, 0, 0xff000000));
    CHECK(!bus.store(port, 3u << 16, 0xff0000));
    Bus unknown;
    CHECK(unknown.store(port, 0, 0xff000000) && !unknown.store(port, 3u << 16, 0xff0000));
}

void cancelPowerOffReady() {
    constexpr Word port = 0xbf402014, cancel = 0x1b0000;
    std::vector<unsigned char> rom(romSize);
    Bus bus;
    CHECK(!bus.store(port, cancel, 0xff0000));
    CHECK(bus.mount(rom, {}, {MechaCon::us77001}));
    for (int pass = 0; pass < 2; ++pass) {
        CHECK(bus.store(port, cancel, 0xff0000));
        CHECK(bus.read(port, 0xff0000) == cancel);
        CHECK(bus.read(port, 0xff000000) == 0u);
        CHECK(!bus.store(port, cancel, 0xff0000));
        CHECK(bus.read(port + 4, 255) == 0u);
        CHECK(bus.read(port, 0xff000000) == 0x40000000u);
    }
    CHECK(bus.store(port, 0, 0xff000000));
    CHECK(!bus.store(port, cancel, 0xff0000));
    CHECK(bus.read(port, 0xff000000) == 0x40000000u);
}

void driveClock() {
    using namespace std::chrono;
    std::vector<unsigned char> rom(romSize);
    Bus bus;
    constexpr Word port = 0xbf402014;
    const auto utc = sys_days{2024y / February / 28} + 14h + 59min + 59s;
    CHECK(bus.mount(rom, {}, {MechaCon::us77001, utc}));
    bus.cycle = 36863999;
    CHECK(bus.store(port, 8u << 16, 0xff0000));
    ++bus.cycle; // The result is latched, even when a read crosses midnight.
    for (Word byte : {0u, 0x59u, 0x59u, 0x23u, 0u, 0x28u, 2u, 0x24u})
        CHECK(bus.read(port + 4, 255) == byte);
    bus.retireKernel();
    CHECK(bus.store(port, 8u << 16, 0xff0000));
    for (Word byte : {0u, 0u, 0u, 0u, 0u, 0x29u, 2u, 0x24u})
        CHECK(bus.read(port + 4, 255) == byte);
    CHECK(bus.read(port, 0xff000000) == 0x40000000u);
    CHECK(bus.store(port, 0, 0xff000000) && !bus.store(port, 8u << 16, 0xff0000));
}

void drivePorts() {
    Bus optical;
    std::array<unsigned char, 2048> disc{};
    CHECK(optical.read(0xbf40200c, 0xff000000) == 0u);
    CHECK(!optical.mountDisc({}) && !optical.mountDisc(std::span(disc).first(2047)));
    CHECK(optical.mountDisc(disc) && !optical.mountDisc(disc));
    CHECK(optical.read(0xbf40200c, 0xff000000) == 0x14000000u);
    optical.resetHardware();
    CHECK(optical.read(0xbf40200c, 0xff000000) == 0x14000000u);
    constexpr Word port = 0xbf402014;
    CHECK(optical.read(0xbf402004, 0xff00) == 0x4c00u);
    CHECK(!optical.read(0xbf402004, ~0u));
    CHECK(!optical.store(port, 0x410000, 0xff0000));
    for (Word byte : {0u, 1u, 1u})
        CHECK(optical.store(port, byte << 24, 0xff000000));
    CHECK(optical.store(port, 0x400000, 0xff0000));
    CHECK(!optical.store(port, 0x410000, 0xff0000));
    CHECK(optical.read(port + 4, 255) == 0u);
    CHECK(optical.store(port, 0x410000, 0xff0000));
    for (int n = 0; n < 16; ++n)
        CHECK(optical.read(port + 4, 255) == 0u);
    CHECK(optical.read(port + 4, 255) == 0u);
    CHECK(optical.read(port, 0xff000000) == 0x40000000u);
    CHECK(!optical.store(port, 0x410000, 0xff0000));
    CHECK(optical.store(port, 0x430000, 0xff0000));
    CHECK(optical.read(port + 4, 255) == 0u);
    CHECK(optical.read(port, 0xff000000) == 0x40000000u);
    CHECK(optical.read(0xbf402008, 0xff000000) == 0x0a000000u);
    CHECK(optical.store(port, 5u << 16, 0xff0000));
    CHECK(optical.read(port + 4, 255) == 0u && optical.read(port + 4, 255) == 0u);
    CHECK(optical.read(0xbf402008, 0xff000000) == 0u);
    CHECK(optical.read(0xbf402008, 0xff0000) == 0x0a0000u);
}

void issueRead(Bus& bus, Word sector, Word count, Word mode = 0) {
    constexpr Word n = 0x1f402004;
    for (Word field : {sector, count})
        for (unsigned shift = 0; shift < 32; shift += 8)
            CHECK(bus.store(n, ((field >> shift) & 255) << 8, 0xff00));
    for (Word arg : {1u, 3u, mode})
        CHECK(bus.store(n, arg << 8, 0xff00));
    CHECK(bus.store(n, 6, 255));
}

void discSectors() {
    Bus bus;
    std::vector<unsigned char> image(4096);
    image[0] = 0x12;
    image[2047] = 0x34;
    image[2048] = 0x56;
    image.back() = 0x78;
    constexpr Word n = 0x1f402004, cd = 0x1f8010b0, stat = 0x1f801070;
    CHECK(bus.mountDisc(image));
    CHECK(bus.store(cd, 0x400) && bus.store(cd + 4, 0x200020) && bus.store(cd + 8, 0x41000200));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f8010f4, 0x880000));
    CHECK(bus.store(0x3fc, 73) && bus.store(0x1400, 91));
    issueRead(bus, 0, 2);
    CHECK(bus.read(n, 0xff00) == 0x8c00u && bus.read(n + 4, 0xff0000) == 0x120000u);
    CHECK(!bus.store(n, 6, 255));
    for (unsigned t = 0; t < 20000; ++t)
        CHECK(!bus.tick()); // disabled DPCR, first word must wait
    CHECK(bus.read(n + 4, 0xff0000) == 0x60000u && bus.peek(stat) == 0u);
    CHECK(bus.store(0x1f8010f0, 0x8000));
    unsigned words = 0;
    for (unsigned t = 0; t < 20000 && words < 1024; ++t) {
        CHECK(bus.peek(stat) == 0u);
        if (bus.tick())
            ++words;
    }
    CHECK(words == 1024 && bus.peek(cd) == 0x1400u && bus.peek(cd + 4) == 32u);
    CHECK(bus.peek(0x400) == 0x12u && bus.peek(0xbfc) == 0x34000000u);
    CHECK(bus.peek(0xc00) == 0x56u && bus.peek(0x13fc) == 0x78000000u);
    CHECK(bus.peek(0x3fc) == 73u && bus.peek(0x1400) == 91u);
    CHECK(bus.peek(stat) == 8u && bus.read(n + 4, 255) == 0u);
    CHECK(!bus.tick() && bus.peek(stat) == 12u && bus.read(n + 4, 255) == 1u);
    CHECK(bus.store(n + 4, 1, 255) && bus.read(n + 4, 255) == 0u && bus.peek(stat) == 12u);
    CHECK(bus.store(stat, ~4u) && bus.peek(stat) == 8u && bus.read(n, 0xff00) == 0x4c00u);
    CHECK(bus.read(n + 4, 0xff000000) == 0x1e000000u);
    CHECK(bus.read(n + 4, 0xff000000) == 0x1e000000u);
    CHECK(bus.store(0xbf402014, 5u << 16, 0xff0000));
    CHECK(bus.read(n + 4, 0xff000000) == 0u);
}

void discErrors() {
    std::vector<unsigned char> image(2048, 0xaa);
    Bus bus;
    constexpr Word n = 0x1f402004, cd = 0x1f8010b0, stat = 0x1f801070;
    const auto expectError = [&](Word error) {
        CHECK(!bus.tick() && bus.read(n, 0xff00) == 0x4d00u);
        CHECK(bus.peek(stat) == 4u && bus.read(n + 4, 255) == 1u);
        CHECK(bus.read(n, 0xff0000) == (error << 16) && bus.read(n, 0xff0000) == 0u);
        CHECK(bus.store(n + 4, 1, 255) && bus.store(stat, ~4u));
    };
    issueRead(bus, 0, 1);
    expectError(0x12);
    CHECK(bus.mountDisc(image));
    issueRead(bus, 0, 0);
    expectError(0x21);
    issueRead(bus, 0, 1, 3);
    expectError(0x22);
    issueRead(bus, ~0u, 1);
    expectError(0x30);
    CHECK(bus.store(n, 6, 255)); // short parameter list
    expectError(0x22);
    issueRead(bus, 0, 1);
    CHECK(!bus.store(n, 0, 0xff00) && bus.store(n, 0x1000000, 0xff000000));
    expectError(1);
    CHECK(bus.store(cd, 0x800) && bus.store(cd + 4, 0x200020) && bus.store(cd + 8, 0x41000200));
    CHECK(bus.store(0x1f801578, 1) && bus.store(0x1f8010f0, 0x8000));
    issueRead(bus, 0, 2);
    unsigned words = 0;
    for (unsigned i = 0; i < 20000 && words < 512; ++i)
        if (bus.tick())
            ++words;
    CHECK(words == 512 && bus.peek(0xffc) == 0xaaaaaaaau && bus.peek(0x1000) == 0u);
    expectError(0x32);
    issueRead(bus, 0, 1);
    bus.retireKernel();
    for (unsigned i = 0; i < 20000; ++i)
        CHECK(!bus.tick());
    CHECK(bus.peek(stat) == 0u && bus.read(n + 4, 255) == 0u);
    CHECK(bus.read(n + 8, 0xff000000) == 0x14000000u && bus.peek(0x1000) == 0u);
}
} // namespace
