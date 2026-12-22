#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

namespace
{
    constexpr uint32_t stat = 0x10003c00, fbrst = 0x10003c10, err = 0x10003c20;
    constexpr uint32_t mark = 0x10003c30, code = 0x10003c80, intc = 0x1000f000;
    constexpr uint32_t chcr = 0x10009000, dstat = 0x1000e010, source = 0x10000;
    constexpr uint32_t irq = 1u << 5, vis = 1u << 10, interrupt = 1u << 11;

    void require(bool ok, const char *message)
    {
        if (!ok)
            throw std::runtime_error(message);
    }

    void send(PS2Memory &memory, const std::vector<uint32_t> &words)
    {
        memory.processVIF1Data(reinterpret_cast<const uint8_t *>(words.data()),
                               static_cast<uint32_t>(words.size() * sizeof(uint32_t)));
    }

    void checkDma(PS2Memory &memory, bool chain)
    {
        memory.write32(fbrst, 1);
        memory.write32(intc, irq);
        memory.write32(dstat, 2);
        const uint32_t packet[] = {
            0x70000002, 0, 0, 0, // END, two qwords
            0x07004000, 0x91000000, 0x07002000, 0xa0000000, // FLUSH-I, then STMASK-I
            0x87654321, 0x07001000, 0, 0};
        std::memcpy(memory.getRDRAM() + source, packet, sizeof(packet));
        memory.write32(chcr + 0x30, source);
        memory.write32(chcr + 0x10, source + 16);
        memory.write32(chcr + 0x20, chain ? 0 : 2);
        memory.write32(chcr, chain ? 0x105 : 0x101);
        require(memory.read32(mark) == 0x4000, "FLUSH-I lost the first MARK");
        require(memory.read32(code) == 0x91000000, "CODE advanced past the interrupt");
        require((memory.read32(stat) & (vis | interrupt)) == (vis | interrupt), "VIS/INT not latched");
        require((memory.read32(intc) & irq) != 0, "VIF1 interrupt missing");
        require((memory.read32(chcr) & 0x100) && !(memory.read32(dstat) & 2), "D1 completed early");
        require(memory.consumeCompletedDmacCauses().empty(), "D1 callback queued early");
        memory.write32(intc, irq);
        memory.write32(mark, 0);
        require(memory.read32(mark) == 0 && (memory.read32(stat) & vis), "acknowledge resumed VIF1");
        memory.write32(fbrst, 8);
        require(memory.read32(mark) == 0x2000 && (memory.read32(intc) & irq), "second interrupt missing");
        require(memory.read32(0x10003c70) == 0x87654321, "STMASK-I interrupted before payload");
        require(memory.read32(chcr) & 0x100, "D1 released at second stall");
        memory.write32(fbrst, 8);
        require(memory.read32(mark) == 0x1000 && !(memory.read32(stat) & (vis | interrupt)), "tail lost");
        require(!(memory.read32(chcr) & 0x100) && (memory.read32(dstat) & 2), "D1 not retired");
        memory.write32(fbrst, 8);
        require(memory.consumeCompletedDmacCauses() == std::vector<uint32_t>{1}, "D1 completion count");
    }

    void checkEffects(PS2Memory &memory)
    {
        memory.write32(fbrst, 1);
        memory.write32(intc, irq);
        memory.write32(dstat, 2);
        memory.write32(PS2_VU1_DATA_BASE, 0);
        const uint32_t packet[] = {
            0x70000003, 0, 0, 0, // END, three qwords
            0x07004000, 0x91000000, 0x01000101, 0x6c010000, // FLUSH-I before UNPACK V4-32
            0x12345678, 2, 3, 4,
            0, 0, 0, 0x80000000}; // NOP-I at the end of the transfer
        std::memcpy(memory.getRDRAM() + source, packet, sizeof(packet));
        memory.write32(chcr + 0x30, source);
        memory.write32(chcr + 0x20, 0);
        memory.write32(chcr, 0x105);
        require(memory.read32(PS2_VU1_DATA_BASE) == 0, "effects pass unpacked past VIS");
        memory.write32(intc, irq);
        memory.write32(fbrst, 8);
        require(memory.read32(PS2_VU1_DATA_BASE) == 0x12345678, "STC lost the pending UNPACK");
        require((memory.read32(stat) & vis) && (memory.read32(intc) & irq), "terminal IRQ lost");
        require(!(memory.read32(chcr) & 0x100) && (memory.read32(dstat) & 2), "empty D1 stalled");
        memory.write32(fbrst, 8);
        require(memory.consumeCompletedDmacCauses() == std::vector<uint32_t>{1}, "terminal D1 count");
    }

    void checkFifo(PS2Memory &memory)
    {
        memory.write32(fbrst, 1);
        memory.write32(intc, irq);
        send(memory, {0x87001234, 0x07005678});
        require(memory.read32(mark) == 0x5678 && (memory.read32(intc) & irq), "MARK-I stalled or lost IRQ");
        require((memory.read32(stat) & (vis | interrupt)) == interrupt, "MARK-I set VIS");
        memory.write32(fbrst, 8);
        memory.write32(intc, irq);
        memory.write32(err, 1);
        send(memory, {0x91000000, 0x07001111});
        require(memory.read32(mark) == 0x1111 && !(memory.read32(intc) & irq), "MII failed");
        memory.write32(err, 0);
        send(memory, {0xa0000000});
        require(!(memory.read32(intc) & irq), "split STMASK-I fired before the payload");
        send(memory, {0x12345678});
        require((memory.read32(stat) & vis) && memory.read32(0x10003c70) == 0x12345678,
                "terminal STMASK-I failed");
        send(memory, {0x07002222});
        require(memory.read32(mark) == 0x1111, "new FIFO data bypassed VIS");
        memory.write32(fbrst, 8);
        require(memory.read32(mark) == 0x2222, "FIFO suffix not resumed");
        require(memory.consumeCompletedDmacCauses().empty(), "CPU FIFO input completed a DMA");
        send(memory, {0x80000000, 0x07003333});
        memory.write32(fbrst, 1);
        memory.write32(fbrst, 8);
        require(memory.read32(mark) == 0 && memory.read32(stat) == 0, "reset replayed stale FIFO data");
    }
}

int main()
try
{
    auto runtime = std::make_unique<PS2Runtime>();
    auto &memory = runtime->memory();
    require(memory.initialize() && runtime->syncCoreSubsystems(), "runtime initialization");
    R5900Context mainContext{};
    mainContext.pc = 0x100000;
    runtime->eeScheduler().bindMainContextForSyscall(mainContext, memory.getRDRAM());
    send(memory, {0x07004000});
    require(memory.read32(mark) == 0x4000 && !(memory.read32(intc) & irq), "plain MARK raised an IRQ");
    checkDma(memory, true);
    checkDma(memory, false);
    checkEffects(memory);
    checkFifo(memory);
    std::cout << "PASS: VIF1 interrupt stalls and D1 completion\n";
    return 0;
}
catch (const std::exception &error)
{
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
}
