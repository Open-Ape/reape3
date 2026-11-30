// IOP heap reuse and SIF DMA source rules.
//
// Regression for the AE3 post-movie-skip hang: the heap allocator never reused freed blocks, so a long session
// handed out address 0 (sceSifAllocIopHeap failure). AE3's file3.irx then sent CD data from IOP address 0 with
// sceSifSendCmdIntr, the bridge rejected the "null" source, and file3 retried forever at priority 0x22, starving
// every lower-priority IOP thread (the sg2iopm1 sound RPC handlers).

#include "MiniTest.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"
#include "../../ps2xIOP/src/emulator/core/iop_cpu.h"
#include "../../ps2xIOP/src/emulator/core/iop_kernel.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"
#include "../../ps2xIOP/src/emulator/services/iop_rpc.h"

#include <cstdint>
#include <cstring>

using ps2x::iop::detail::IopCpuState;
using ps2x::iop::detail::IopKernel;
using ps2x::iop::detail::IopMemory;
using ps2x::iop::detail::IopRpcBridge;

void register_ps2_iop_alloc_sif_tests()
{
    MiniTest::Case("IOPAllocSif", [](TestCase &tc)
    {
        tc.Run("freed heap blocks are reused first-fit", [](TestCase &t)
        {
            IopMemory memory;
            const uint32_t a = memory.allocate(0x1000u, 16u);
            const uint32_t b = memory.allocate(0x1000u, 16u);
            const uint32_t c = memory.allocate(0x1000u, 16u);
            t.Equals(a, IopMemory::HeapBase, "first block starts at the heap base");
            t.IsTrue(b > a && c > b, "blocks are laid out upwards");
            t.IsTrue(memory.freeAllocation(b), "middle block frees");
            t.Equals(memory.allocate(0x800u, 16u), b, "a smaller request reuses the freed hole");
            t.Equals(memory.allocate(0x800u, 16u), b + 0x800u, "the rest of the hole is reused too");
            const uint32_t d = memory.allocate(0x800u, 16u);
            t.IsTrue(d >= c + 0x1000u, "once the hole is full, allocation continues above the last block");
        });

        tc.Run("the heap survives unbounded allocate/free cycles", [](TestCase &t)
        {
            IopMemory memory;
            uint32_t failures = 0u;
            for (int i = 0; i < 10000; ++i)
            {
                const uint32_t block = memory.allocate(0x8000u, 16u);
                if (block == 0u)
                    ++failures;
                else
                    (void)memory.freeAllocation(block);
            }
            t.Equals(failures, 0u, "a freed 32 KiB block is always available again");
        });

        tc.Run("free-size queries report the largest hole and the total", [](TestCase &t)
        {
            IopMemory memory;
            const uint32_t heap = IopMemory::HeapLimit - IopMemory::HeapBase;
            t.Equals(memory.maxFreeMemory(), heap, "empty heap: one block");
            t.Equals(memory.totalFreeMemory(), heap, "empty heap: total = heap");
            const uint32_t a = memory.allocate(0x1000u, 16u);
            const uint32_t b = memory.allocate(0x2000u, 16u);
            (void)memory.allocate(0x1000u, 16u);
            (void)memory.freeAllocation(b);
            (void)a;
            t.Equals(memory.totalFreeMemory(), heap - 0x2000u, "total counts the hole and the tail");
            t.Equals(memory.maxFreeMemory(), heap - 0x4000u, "largest block is the tail, not the 8 KiB hole");
        });

        tc.Run("oversized and wrapping requests fail instead of aliasing live blocks", [](TestCase &t)
        {
            IopMemory memory;
            const uint32_t live = memory.allocate(0x100u, 16u);
            t.Equals(live, IopMemory::HeapBase, "a live block sits at the heap base");
            t.Equals(memory.allocate(0xFFFFFFF8u, 16u), 0u, "a size that would round to 0 is refused");
            t.Equals(memory.allocate(0x100u, 16u, 0xFFFFFF80u), 0u, "a fixed address whose end wraps is refused");
            t.Equals(memory.allocate(0x100u, 16u, IopMemory::HeapLimit), 0u, "a fixed block past the heap is refused");
        });

        tc.Run("QueryMaxFreeMemSize is always allocatable", [](TestCase &t)
        {
            IopMemory memory;
            (void)memory.allocate(0x10u, 16u, IopMemory::HeapBase + 0x30008u); // unaligned fixed block
            const uint32_t largest = memory.maxFreeMemory();
            t.Equals(largest % 16u, 0u, "reported in 16-byte units");
            t.IsTrue(memory.allocate(largest, 16u) != 0u, "a block of the reported size can be allocated");
        });

        tc.Run("a full heap continues in the gap between the loaded modules and the heap base", [](TestCase &t)
        {
            // AE3: modules end at 0x64400 while the heap proper (0x120000..0x1F0000) fills up; the game's
            // 0x2D000 and 0x10000 sceSifAllocIopHeap requests got address 0 and its stream data went there.
            IopMemory memory;
            const uint32_t heap = IopMemory::HeapLimit - IopMemory::HeapBase;
            t.Equals(memory.allocate(heap, 16u), IopMemory::HeapBase, "one block takes the whole heap proper");
            t.Equals(memory.allocate(0x10000u, 64u), 0u, "without a module end there is no gap: the request fails");

            memory.setModuleEnd(0x64400u);
            t.Equals(memory.maxFreeMemory(), IopMemory::HeapBase - 0x64400u, "the gap is reported as free memory");
            const uint32_t first = memory.allocate(0x2D000u, 64u);
            t.Equals(first, IopMemory::HeapBase - 0x2D000u, "the gap is filled from its top, away from the modules");
            const uint32_t second = memory.allocate(0x10000u, 64u);
            t.Equals(second, first - 0x10000u, "the next block goes below the first");
            t.IsTrue(memory.ownsRamRange(second, 0x10000u), "gap blocks are owned RAM like any heap block");
            t.Equals(memory.totalFreeMemory(), second - 0x64400u, "free total shrinks by the two blocks");
            t.IsTrue(memory.freeAllocation(first), "a gap block frees");
            t.Equals(memory.allocate(0x2D000u, 64u), first, "and its hole is reused");
            t.Equals(memory.allocate(IopMemory::HeapBase, 16u), 0u, "a request larger than the gap still fails");

            memory.reset();
            t.Equals(memory.moduleEnd(), IopMemory::HeapBase, "reset forgets the module end");
        });

        tc.Run("gap blocks never reach below the module end and the heap proper is still preferred", [](TestCase &t)
        {
            IopMemory memory;
            memory.setModuleEnd(0x100000u); // gap of 0x20000
            const uint32_t normal = memory.allocate(0x1000u, 16u);
            t.Equals(normal, IopMemory::HeapBase, "while the heap proper has room it is used first");
            const uint32_t heap = IopMemory::HeapLimit - IopMemory::HeapBase;
            t.IsTrue(memory.allocate(heap - 0x1000u, 16u) != 0u, "fill the rest of the heap proper");
            t.Equals(memory.allocate(0x18000u, 16u), IopMemory::HeapBase - 0x18000u, "first gap block");
            t.Equals(memory.allocate(0x10000u, 16u), 0u, "what is left of the gap (0x8000) is too small");
            t.Equals(memory.allocate(0x8000u, 16u), 0x100000u, "an exact fit ends at the module end");
            t.Equals(memory.allocate(0x10u, 16u), 0u, "nothing is placed below the module end");
        });

        tc.Run("SIF DMA ranges cover all physical IOP RAM, including address 0", [](TestCase &t)
        {
            t.IsTrue(IopMemory::isRamRange(0u, 49u), "IOP address 0 is RAM");
            t.IsTrue(IopMemory::isRamRange(IopMemory::RamSize - 16u, 16u), "last 16 bytes are RAM");
            t.IsFalse(IopMemory::isRamRange(IopMemory::RamSize - 15u, 16u), "a range past the end is not");
        });

        tc.Run("sceSifSendCmdIntr with extra data from IOP address 0 is sent, not refused", [](TestCase &t)
        {
            iop_test::Host host;
            IopMemory memory;
            IopKernel kernel(memory);
            IopRpcBridge rpc(host, memory, kernel);
            rpc.reset();

            const uint32_t packet = memory.allocate(0x30u, 16u);
            const uint8_t pattern[49] = {0x5A, 0x11, 0x22, 0x33};
            t.IsTrue(memory.writeRam(0u, pattern, sizeof(pattern)), "seed IOP address 0");

            IopCpuState cpu{};
            const uint32_t sp = memory.allocate(0x40u, 16u);
            constexpr uint32_t kEeDestination = 0x4000u;
            cpu.gpr[4] = 1u;      // command id
            cpu.gpr[5] = packet;  // packet
            cpu.gpr[6] = 0x30u;   // packet size
            cpu.gpr[7] = 0u;      // extra source: IOP address 0
            cpu.gpr[29] = sp;
            memory.write32(sp + 16u, kEeDestination); // extra destination (EE)
            memory.write32(sp + 20u, 49u);            // extra size
            (void)rpc.dispatchSifCmdImport(12, cpu);   // sceSifSendCmd (no completion callback)
            t.IsTrue(cpu.gpr[2] != 0u, "a DMA id is returned, so callers stop retrying");
            t.Equals(static_cast<uint32_t>(host.guest[kEeDestination]), 0x5Au, "the extra data reached the EE");
            t.Equals(static_cast<uint32_t>(host.guest[kEeDestination + 3u]), 0x33u, "all of it");
        });
    });
}
