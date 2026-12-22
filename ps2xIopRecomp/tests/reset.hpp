#pragma once
#include "sif_peer.hpp"

namespace iop {
// Independent of the direct IOPBTCON2 fixture. Run from RESET and observe
// guest module entry, not just a transfer or a flag in the EE test peer.
class ResetTrace final : public Observer {
    static constexpr const Image* starts[] = {
        &ADDDRV, &SIO2MAN, &MCMAN, &UDNL,
        &UPD_SYSMEM, &UPD_LOADCORE, &UPD_TIMEMANI, &UPD_SYSCLIB, &UPD_THREADMAN, &UPD_IOMAN,
        &UPD_MODLOAD, &UPD_ROMDRV, &UPD_STDIO, &UPD_SIFMAN, &UPD_SIFCMD, &UPD_LOADFILE,
        &UPD_CDVDMAN, &UPD_CDVDFSV, &UPD_FILEIO, &UPD_EESYNC};
    static constexpr Word expectedVersion[] = {1, 6, 10, 0};
    enum class Probe { waiting, version, cancel, status, done };
    Probe probe{};
    unsigned entered{}, dvdReads{}, words{}, versionReads{};
    bool reboot{};
    Word loader{}, commandBuffer{}, flags{};
    // Updated CDVDFSV calls sifcmd:14 at +3C0. A notification alone
    // does not prove that the guest has returned from this call.
    Cycle rpcReturn{};
    struct Service {
        Word id;
        const Image* owner;
    };
    static constexpr Service services[] = {
        {0x80000592, &UPD_CDVDFSV}, {0x8000059a, &UPD_CDVDFSV}, {0x80000593, &UPD_CDVDFSV},
        {0x80000597, &UPD_CDVDFSV}, {0x80000595, &UPD_CDVDFSV}, {0x8000059c, &UPD_CDVDFSV},
        {0x80000006, &UPD_LOADFILE}, {0x80000001, &UPD_FILEIO}, {0x80000003, &UPD_FILEIO}};
    struct Registration {
        Word data{}, function{};
    };
    std::array<Registration, std::size(services)> servers{};
    unsigned registered{};

    void observeRpc(const Cpu& cpu, const Instance& block) {
        const auto offset = physical(cpu.pc) - block.base;
        if (block.image == &UPD_CDVDFSV && offset == 0x3c8) {
            require(!rpcReturn, "repeated RPC initialization");
            rpcReturn = cpu.cycles;
        }
        if (block.image == &UPD_SIFCMD && offset == 0x160c) { // sifcmd:17
            if (registered >= servers.size())
                throw std::runtime_error("extra RPC server");
            require(rpcReturn && cpu.r[5] == services[registered].id, "RPC registration");
            servers[registered++] = {cpu.r[4], cpu.r[6]};
        }
    }

    void observeDrive(const Machine& m, const Transaction& event) {
        if (event.write && physical(event.address) == 0x1f402014 && event.mask == 0xff0000) {
            if (event.value != 3u << 16 && event.value != 0x1bu << 16)
                return;
            const auto* issuer = m.locate(event.pc);
            require(issuer && issuer->image == &UPD_CDVDMAN, "drive issuer");
            if (event.value == 3u << 16) {
                require(probe == Probe::waiting, "repeated drive version");
                probe = Probe::version;
            } else {
                require(probe == Probe::cancel, "power-off cancel order");
                probe = Probe::status;
            }
        }
        if (event.write || physical(event.address) != 0x1f402018)
            return;
        if (probe == Probe::version) {
            require(event.mask == 255 && event.value == expectedVersion[versionReads], "version data");
            if (++versionReads == std::size(expectedVersion))
                probe = Probe::cancel;
        } else if (probe == Probe::status) {
            require(event.mask == 255 && !event.value, "power-off cancel status");
            probe = Probe::done;
        }
    }

    void observeSif(const Machine& m, const Transaction& event) {
        const auto port = physical(event.address);
        if (!event.write || (port != 0x1d000010 && port != 0x1d000030))
            return;
        const auto* issuer = m.locate(event.pc);
        require(issuer && issuer->image == &UPD_SIFMAN && event.mask == ~0u, "updated SIF issuer");
        if (port == 0x1d000010)
            commandBuffer = event.value;
        else
            flags |= event.value;
    }

    bool stopBefore(const Cpu& cpu, const Instance& block) override {
        if (block.epoch == 2)
            observeRpc(cpu, block);
        if (cpu.cycles < InitPeer::deadline || physical(cpu.pc) != block.base + block.image->entry)
            return false;
        if (block.image == &IOPBOOT)
            reboot = cpu.r[4] == 2 && cpu.r[5] == 2;
        if (reboot && entered < std::size(starts) && block.image == starts[entered]) {
            if (block.image == &UDNL)
                loader = block.base;
            if (block.image == &UPD_SYSMEM)
                require(block.epoch == 2 && cpu.r[31] == loader + 0xa70 && cpu.pc == 0x890 &&
                            !cpu.slot && words == 140 * 512, "UDNL handoff");
            ++entered;
        }
        return false;
    }

  public:
    static constexpr Cycle end = 9150000;
    bool replacementSlot(Word pc) const {
        return loader && pc == loader + 0xa6c;
    }
    static void attach(Bus& bus, const Media& media) {
        require(media.dvd && bus.mountDisc(media.disc.image()), "reset media");
        bus.enableTrace(true);
    }
    void observe(const Machine& m, const Media& media) {
        for (const auto& event : m.bus.events) {
            if (m.clock.epoch() == 2) {
                observeDrive(m, event);
                observeSif(m, event);
            }
            if (!event.write && m.bus.inRom1(event.address)) {
                const auto* issuer = m.locate(event.pc);
                require(issuer && issuer->image == &ROMDRV && !event.value, "ROM1 transaction");
                if (!dvdReads)
                    require(event.address == 0xbe000000 && event.mask == ~0u && m.cpu.load &&
                                !std::memcmp(&m.cpu.load->value, media.dvd->image().data(), 4),
                            "reset ROMDRV first load");
                ++dvdReads;
            }
            if (event.dmaChannel != 3 || !event.write)
                continue;
            // The PVD, path table and root precede 17 eight-sector reads.
            // CDVDMAN reads the last sector once more for the trailing bytes.
            constexpr Word prefix[] = {16, 257, 261};
            const Word sector = words / 512;
            const Word lsn = sector < 3 ? prefix[sector] : sector == 139 ? 3575 : 3440 + sector - 3;
            const auto offset = lsn * 2048 + (words % 512) * 4;
            require(loader && sector < 140 &&
                        !std::memcmp(&event.value, media.disc.slice(offset, 4).data(), 4),
                    "UDNL sector mismatch");
            ++words;
        }
    }
    void checkReady(const Machine& m) const {
        require(!rpcReturn && !registered && m.clock.epoch() == 2 && entered == std::size(starts) &&
                    dvdReads == 6 && words == 140 * 512 && probe == Probe::done &&
                    flags == 0x70000 && m.bus.eeRead(0x1000f230) == flags &&
                    commandBuffer && !(commandBuffer & 15) && commandBuffer <= 0x200000 - 32 &&
                    m.bus.eeRead(0x1000f210) == commandBuffer,
                "updated kernel readiness");
        std::cout << "Guest reset through updated EESYNC PASS\n";
    }
    void check(const Machine& m, const InitPeer& peer, unsigned requests) const {
        peer.check(m.bus);
        require(requests == 2 ? (rpcReturn > peer.rpc && registered == servers.size())
                              : (!rpcReturn && !registered), "updated RPC wait");
        for (unsigned i = 0; i < registered; ++i) {
            const auto [data, function] = servers[i];
            const auto* owner = m.locate(function);
            require(owner && owner->image == services[i].owner && owner->epoch == 2 &&
                        data && data <= 0x200000 - 8 && m.bus.peek(data) == services[i].id &&
                        m.bus.peek(data + 4) == function, "updated RPC server");
        }
        std::cout << "Updated SIF requests " << requests << " SET_SREG " << peer.received
                  << " RPC resume " << rpcReturn << " registrations " << registered << "\n";
    }
};
} // namespace iop
