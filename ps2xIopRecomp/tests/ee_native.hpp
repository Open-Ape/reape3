#pragma once
#include "ee.hpp"
#include <algorithm>

namespace iop::ee {
extern const Program fixture;
}

void eeSerial() {
    using namespace iop;
    Bus bus;
    ee::Cpu cpu(0x1000);
    CHECK(!bus.eeWrite(0x1000f120, 1));
    CHECK(bus.eeWrite(0x1000f100, 0x20) && bus.eeWrite(0x1000f120, 0));
    CHECK(bus.eeWrite(0x1000f140, 7) && bus.eeWrite(0x1000f140, 0));
    CHECK(bus.eeWrite(0x1000f150, 1));
    CHECK(bus.eeRead(0x1000f130) == 2u);
    for (unsigned i = 0; i < 8; ++i)
        cpu.store<1>(bus, 0xb000f180, i);
    CHECK(bus.eeRead(0x1000f130) == 0x8000u && !bus.eeTransmit(9));
    for (unsigned i = 0; i < 2559; ++i)
        bus.eeTick();
    CHECK(bus.eeRead(0x1000f130) == 0x8000u);
    bus.eeTick();
    CHECK(bus.eeRead(0x1000f130) == 0x7000u && bus.eeTransmit(10));
    CHECK(bus.eeWrite(0x1000f140, 7) && !bus.eeTransmit(11));
    CHECK(bus.eeRead(0x1000f130) == 2u);
}

void eeMemorySetup() {
    using namespace iop;
    Bus bus;
    ee::Cpu cpu(0x1000);
    std::vector<unsigned char> rom(romSize);
    rom[1] = 0x81;
    rom[7] = 0x29;
    CHECK(bus.mount(rom, {}, {}, EeModel::mChassis));
    CHECK(cpu.load<1>(bus, 0x9fc00001) == 0x81 && cpu.load<2>(bus, 0xbfc00000) == 0x8100);
    CHECK(cpu.load<8>(bus, 0x9fc00000) == 0x2900000000008100ull);
    CHECK(bus.eeRead(0x1000f520) == 0x4111u && bus.eeWrite(0x1000f590, 0x10000));
    CHECK(bus.eeRead(0x1000f520) == 0x14111u);
    bus.resetHardware();
    CHECK(bus.eeRead(0x1000f520) == 0x4111u);
    CHECK(!bus.eeRead(0x1000f430) && !bus.eeWrite(0x1000f430, 0));
    CHECK(bus.eeWrite(0x1000f440, 17) && bus.eeWrite(0x1000f430, 0x80000001));
    CHECK(!bus.eeRead(0x1000f440) && !bus.eeRead(0x1000f430));
    CHECK(bus.eeRdram().command == 0x80000001 && bus.eeRdram().data == 17);
    bus.resetHardware();
    CHECK(!bus.eeRdram().commands && !bus.eeRdram().writes && bus.eeRdram().model == EeModel::mChassis);
    CHECK(!Bus{}.eeWrite(0x1000f430, 0x80000001) && !Bus{}.eeWrite(0x1000f440, 17));
    CHECK(!bus.eeRead(0x1000f410) && bus.eeWrite(0x1000f410, 3));
    auto& c = cpu.state.cop;
    c[0] = 48;
    try {
        cpu.tlbwi();
        CHECK(false);
    } catch (const std::runtime_error&) {}
    c[0] = 0;
    c[10] = 0x70000000;
    c[2] = 0x80000007;
    c[3] = 7;
    cpu.tlbwi();
    CHECK(cpu.state.scratchMapped);
    c[2] = c[3] = c[10] = 0;
    cpu.tlbwi();
    CHECK(!cpu.state.scratchMapped);
    for (Word address : {0u, 0x70000000u}) {
        try {
            (void)cpu.load<4>(bus, address);
            CHECK(false);
        } catch (const std::runtime_error&) {}
    }
    cpu.divide(13, 4, false);
    cpu.divide(21, 5, true);
    CHECK(cpu.state.lo == 3 && cpu.state.hi == 1 && cpu.state.lo1 == 4 && cpu.state.hi1 == 1);
}

void eeBootClock() {
    using namespace iop;
    Bus bus;
    ee::Cpu cpu(0x400);
    cpu.multiply(2, 0xffffffff, 2);
    CHECK(cpu.state.hi == ee::extend(~0u) && cpu.state.lo == ee::extend(0xfffffffe) &&
              cpu.state.r[2] == cpu.state.lo);
    cpu.divideUnsigned(0x80000000, 1);
    CHECK(!cpu.state.hi && cpu.state.lo == ee::extend(0x80000000));
    cpu.store<8>(bus, 0xb2000010, 2u << 13);
    cpu.store<2>(bus, 0xbf801472, 0x1201);
    cpu.store<2>(bus, 0xbf801470, 0x3456);
    CHECK(bus.eeVideo().output[0] == 0x3456 && bus.eeVideo().output[1] == 0x1201);
    CHECK(bus.eeVideo().ntsc());
    for (Word addr : {0x12000000u, 0x12000018u, 0x12000070u})
        CHECK(!bus.eeWriteGs(addr, ~0ull));
    CHECK(!bus.eeWriteOutput(0x1f801474, 1));
    bus.video(Blank::horizontal, true);
    CHECK(!cpu.load<4>(bus, 0xb0000000));
    cpu.store<4>(bus, 0xb0000010, 0x83);
    bus.video(Blank::horizontal, true); // already high
    bus.video(Blank::vertical, true);
    CHECK(!cpu.load<4>(bus, 0xb0000000));
    bus.video(Blank::horizontal, false);
    bus.video(Blank::horizontal, true);
    CHECK(cpu.load<4>(bus, 0xb0000000) == 1);
    CHECK(bus.eeWrite(0x10000010, 3));
    bus.video(Blank::horizontal, false);
    bus.video(Blank::horizontal, true);
    CHECK(cpu.load<4>(bus, 0xb0000000) == 1);
    CHECK(!bus.eeWrite(0x10000010, 0x183));
    CHECK(!bus.eeWrite(0x12000010, 0) && !bus.eeRead(0x12000010));
    bus.resetHardware();
    CHECK(!bus.eeVideo().ntsc() && !bus.eeRead(0x10000000).value());
}

void eeBootHardware() {
    using namespace iop;
    Bus bus;
    ee::Cpu cpu(0x1000);
    CHECK(bus.eeWrite(0x1000f500, 0xffffffff) && bus.eeRead(0x1000f500) == 3u);
    CHECK(bus.eeWrite(0x1000f500, 1) && bus.eeRead(0x1000f500) == 1u);
    bus.resetHardware();
    CHECK(bus.eeRead(0x1000f500) == 0u);
    auto& s = cpu.state;
    cpu.install(ee::fixture);
    s.pc += 0x200;
    s.r[4] = 0x100000000ull;
    s.r[5] = 0x80000000;
    s.upper[4] = 2;
    s.upper[5] = 5;
    s.cop[11] = 3;
    for (int i = 0; i < 4; ++i)
        cpu.step(ee::fixture, bus);
    CHECK(s.r[3] == 0x180000000ull && s.upper[3] == 7);
    CHECK(s.r[6] == ee::extend(0xc0000000) && s.r[7] == 1 && s.r[8] == 0x1000000000ull);
    CHECK(s.cop[9] == 4 && s.cop[13] == 0x8000);
    constexpr Word top = 0x70004000;
    try {
        cpu.store<8>(bus, top - 8, 1);
        CHECK(false);
    } catch (const std::runtime_error&) {}
    s.cop[2] = 0x80000000;
    try {
        cpu.step(ee::fixture, bus);
        CHECK(false);
    } catch (const std::runtime_error&) {}
    s.cop[10] = 0x70000000;
    s.cop[2] = 0x80000007;
    s.cop[3] = 7;
    cpu.step(ee::fixture, bus);
    cpu.store<8>(bus, top - 8, 0x1234567887654321ull);
    CHECK(cpu.load<8>(bus, top - 8) == 0x1234567887654321ull);
    CHECK(cpu.load<4>(bus, top - 8) == ee::extend(0x87654321));
    CHECK(cpu.load<1>(bus, top - 1) == 0x12);
    try {
        (void)cpu.load<4>(bus, top);
        CHECK(false);
    } catch (const std::runtime_error&) {}
    std::vector<unsigned char> image(romSize);
    std::copy(ee::fixture.original.begin(), ee::fixture.original.end(), image.begin());
    const ee::Program code{ee::fixture.original, ee::fixture.execute, 0xbfc00000};
    image[0] ^= 1;
    CHECK(bus.mount(image));
    s.pc = code.base;
    try {
        cpu.step(code, bus);
        CHECK(false);
    } catch (const std::runtime_error& e) {
        CHECK(std::string_view(e.what()).find("mutated") != std::string_view::npos);
    }
}

void eeSignPoll() {
    using namespace iop;
    Bus bus;
    ee::Cpu cpu(0x1000);
    cpu.install(ee::fixture);
    auto& s = cpu.state;
    const auto poll = s.pc + 0x280;
    s.pc = poll;
    s.r[11] = ee::extend(0xb000f430);
    s.upper[10] = 97;
    cpu.trial = {0xaaaaaaaa, 1};
    auto rejected = [](auto action, std::string_view message) {
        try {
            action();
            CHECK(false);
        } catch (const std::runtime_error& e) {
            CHECK(std::string_view(e.what()).find(message) != std::string_view::npos);
        }
    };
    rejected([&] { cpu.step(ee::fixture, bus); }, "poll context");
    std::vector<unsigned char> rom(romSize);
    CHECK(bus.mount(rom, {}, {}, EeModel::mChassis));
    s.cop[12] = 0x70410001;
    rejected([&] { cpu.step(ee::fixture, bus); }, "poll context");
    s.cop[12] = 0x70400000;
    rejected([&] { (void)cpu.load<4>(bus, 0xb000f430); }, "unknown EE read");
    cpu.step(ee::fixture, bus);
    CHECK(s.r[10] == 0xffffffffaaaaaaaaull && s.upper[10] == 97);
    rejected([&] { cpu.quad(0, 10, true); }, "undefined");
    const auto live = s;
    s.r[10] ^= 0x7fffffff;
    CHECK(s.sameDefined(live));
    s.r[10] ^= 0x80000000;
    CHECK(!s.sameDefined(live));
    s = live;
    s.upper[10] ^= 1;
    CHECK(!s.sameDefined(live));
    s = live;
    s.pc = poll + 28;
    rejected([&] { cpu.step(ee::fixture, bus); }, "undefined");
    s = live;
    s.cop[12] |= 0x10001;
    rejected([&] { cpu.step(ee::fixture, bus); }, "interrupt");
    s = live;
    for (int i = 0; i < 6; ++i)
        cpu.step(ee::fixture, bus);
    CHECK(s.pc == poll && !s.partial && !s.r[10] && s.upper[10] == 97);
    cpu.step(ee::fixture, bus);
    CHECK(s.r[10] == 0x2aaaaaaa && s.partial == 10);
    for (int i = 0; i < 7; ++i)
        cpu.step(ee::fixture, bus);
    CHECK(s.pc == poll + 32 && !s.partial && !s.r[12] && s.upper[10] == 97);
}

void eeUnresolvedSlot() {
    using namespace iop;
    Bus bus;
    ee::Cpu cpu(0x1000);
    cpu.install(ee::fixture);
    auto& s = cpu.state;
    s.pc += 0x240;
    s.r[31] = 0x80000080;
    s.r[4] = ee::extend(0xb000f440);
    s.r[5] = 17;
    cpu.step(ee::fixture, bus);
    CHECK(s.slot == s.r[31]);
    const auto before = s;
    try {
        cpu.step(ee::fixture, bus);
        CHECK(false);
    } catch (const ee::UnknownRead& error) {
        CHECK(error.address == 0xb000f440 && error.width == 4 && s == before);
    }
}

void eeNative() {
    eeSignPoll();
    eeUnresolvedSlot();
    eeMemorySetup();
    eeSerial();
    eeBootClock();
    eeBootHardware();
    using namespace iop;
    Bus bus;
    ee::Cpu cpu(0x1000);
    CHECK(bus.attachEE(cpu.ram));
    cpu.install(ee::fixture);
    cpu.state.r[29] = 0x80001000u;
    cpu.state.r[31] = 0x1234567887654321ull;
    for (int i = 0; i < 8; ++i)
        cpu.step(ee::fixture, bus);
    CHECK(cpu.state.pc == 0x80000024 && cpu.state.slot == 0x87654321);
    CHECK(!cpu.state.r[0] && cpu.state.r[3] == 0x1234567887654321ull);
    CHECK(cpu.state.r[4] == 0xffffffffffffffffull);
    CHECK(bus.peek(0xbd000020) == 0u);
    cpu.step(ee::fixture, bus);
    CHECK(cpu.state.pc == 0x87654321 && !cpu.state.slot);
    CHECK(bus.peek(0xbd000020) == 0x10000u);
    cpu.state.pc = 0x80000028;
    cpu.state.r[5] = ee::extend(0xfffffff5);
    cpu.state.r[6] = 4;
    cpu.ram[0x100 / 4] = 0x23;
    cpu.ram[0x10c / 4] = 0xfa65beef;
    for (int i = 0; i < 11; ++i)
        cpu.step(ee::fixture, bus);
    CHECK(cpu.ram[0x110 / 4] == 0xbeeffa23 && cpu.ram[0x11c / 4] == 0xfa65beef);
    CHECK(cpu.state.r[8] == 0xfffffffffffffffdull);
    cpu.state.pc = 0x80000080;
    cpu.step(ee::fixture, bus);
    CHECK(cpu.state.pc == 0x80000180 && cpu.state.cop[12] == 2 && cpu.state.cop[13] == 0x20);
    CHECK(cpu.state.cop[14] == 0x80000080 && !cpu.state.slot);
    for (int i = 0; i < 5; ++i)
        cpu.step(ee::fixture, bus);
    CHECK(cpu.state.pc == 0x80000084 && !cpu.state.slot && !cpu.state.cop[12]);
    CHECK(cpu.state.r[3] == 0xffffffff80000084ull);
    for (Word status : {2u, 4u, 0x400000u}) {
        cpu.state.pc = 0x80000080;
        cpu.state.cop[12] = status;
        const auto before = cpu.state;
        try {
            cpu.step(ee::fixture, bus);
            CHECK(false);
        } catch (const std::runtime_error& e) {
            CHECK(std::string_view(e.what()).find("syscall") != std::string_view::npos);
            CHECK(cpu.state == before);
        }
    }
    cpu.state.cop[12] = 0;
    cpu.state.pc = 0x80000000;
    cpu.ram[0] ^= 1;
    try {
        cpu.step(ee::fixture, bus);
        CHECK(false);
    } catch (const std::runtime_error& e) {
        CHECK(std::string_view(e.what()).find("mutated") != std::string_view::npos);
    }
}

void eeSuspend() {
    using namespace iop;
    Bus bus;
    std::array<Word, 16> ram{0, 0x40};
    CHECK(bus.attachEE(ram) && bus.eeRead(0x1000f520) == 0x1201u);
    CHECK(!bus.eeRead(0x1000f590) && !bus.eeWrite(0x1000f520, 0));
    CHECK(bus.eeWrite(0x1000e000, 1) && bus.eeWrite(0x1000f590, 0x11201));
    CHECK(bus.eeWrite(0x1000c400, 0x184)); // fixed outbound channel, DIR clear
    bus.tick();
    CHECK(bus.eeRead(0x1000c430) == 0u && bus.eeRead(0x1000f520) == 0x11201u);
    CHECK(bus.eeWrite(0x1000f590, 0x1201));
    bus.tick();
    CHECK(bus.eeRead(0x1000c430) == 16u && bus.eeRead(0x1000e010) == 0u);
    bus.tick();
    CHECK(bus.eeRead(0x1000e010) == 0x40u);
    CHECK(bus.eeWrite(0x1000c020, 0) && bus.eeWrite(0x1000c000, 0x184));
    CHECK(!bus.eeWrite(0x1000c020, 0));
    bus.resetHardware();
    CHECK(bus.eeRead(0x1000f520) == 0x1201u);
}
