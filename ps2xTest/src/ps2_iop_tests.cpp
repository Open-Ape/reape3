#include "MiniTest.h"
#include "ps2x/iop/ps2_path.h"
#include "../../ps2xIOP/tests/iop_compat_test_support.h"
#include "../../ps2xIOP/src/emulator/core/iop_cpu.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"

#include <initializer_list>

void register_ps2_iop_tests()
{
    MiniTest::Case("PS2IopSubsystem", [](TestCase &tc)
    {
        tc.Run("PS2 path parsing is shared and normalizes ISO/module names", [](TestCase &t)
        {
            const ps2x::iop::ParsedPs2Path cd = ps2x::iop::parsePs2Path("CDROM0:\\MODULES\\LIBSD.IRX;1");
            t.Equals(cd.device, ps2x::iop::Ps2PathDevice::Cdrom,
                     "device names should be case-insensitive");
            t.Equals(cd.path, std::string("MODULES/LIBSD.IRX"),
                     "separators and ISO version suffixes should normalize once");
            t.Equals(ps2x::iop::ps2PathLeafKey(cd), std::string("libsd"),
                     "module lookup should use a normalized IRX leaf key");

            const ps2x::iop::ParsedPs2Path rom = ps2x::iop::parsePs2Path("rom0:ROMVER");
            t.Equals(rom.device, ps2x::iop::Ps2PathDevice::Rom0,
                     "ROM0 should remain a distinct virtual device");
            t.IsFalse(static_cast<bool>(ps2x::iop::parsePs2Path("unknown0:file.irx")),
                      "unsupported devices must not fall through to cdrom0");
        });

        tc.Run("HLE services activate only after a recognized module load", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "LIBSD RPC must not exist before LIBSD is loaded");

            const ps2x::iop::ModuleLoadResult unknown = subsystem.loadModule("rom0:NOT_A_REAL_MODULE");
            t.IsTrue(unknown.handled, "the module manager should return a real load result");
            t.IsTrue(unknown.moduleId < 0, "unknown ROM modules must fail instead of receiving fake IDs");

            const ps2x::iop::ModuleLoadResult loaded = subsystem.loadModule("rom0:LIBSD");
            t.IsTrue(loaded.moduleId > 0, "a registered no-BIOS HLE module should load");
            t.IsTrue(subsystem.canBindRpc(0x80000701u),
                     "loading LIBSD should activate its HLE RPC endpoint");

            ps2x::iop::RpcRequest request{};
            request.sid = 0x80000701u;
            request.function = 3u;
            t.IsTrue(subsystem.handleRpc(request).handled,
                     "the activated LIBSD service should handle its RPC");
            t.Equals(host.audioCalls, 1u, "the RPC should reach the HLE audio contract");

            int32_t stopResult = -1;
            t.IsTrue(subsystem.stopModule(loaded.moduleId, &stopResult),
                     "an HLE module should have a real stoppable lifecycle");
            t.Equals(stopResult, 0, "stopping an HLE module should report success");
            t.IsFalse(subsystem.canBindRpc(0x80000701u),
                      "stopping LIBSD should deactivate its RPC endpoint");
        });

        tc.Run("LWL and LWR take what a load before them is still bringing", [](TestCase &t)
        {
            using namespace ps2x::iop::detail;
            IopMemory memory;
            constexpr uint32_t kCode = 0x10000u, kData = 0x10800u;
            static constexpr uint8_t bytes[] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
            t.IsTrue(memory.writeRam(kData, bytes, sizeof(bytes)), "stage data");
            const auto access = [](uint32_t opcode, uint32_t rt, uint32_t offset) { return opcode << 26u | 4u << 21u | rt << 16u | offset; };
            constexpr uint32_t kLw = 0x23u, kLwl = 0x22u, kLwr = 0x26u, kNop = 0u;
            constexpr uint32_t kBefore = 0xAABBCCDDu;
            // $4 = kData, $2 = kBefore; the value of $2 after the program and one more instruction, when every load has arrived.
            const auto run = [&](std::initializer_list<uint32_t> program)
            {
                IopCpuCore core(memory);
                IopCpuState cpu{};
                cpu.pc = kCode;
                cpu.gpr[4] = kData;
                cpu.gpr[2] = kBefore;
                uint32_t address = kCode;
                for (const uint32_t instruction : program)
                {
                    memory.write32(address, instruction);
                    address += 4u;
                }
                memory.write32(address, kNop);
                memory.write32(address + 4u, kNop);
                for (size_t i = 0u; i < program.size() + 1u; ++i)
                    (void)core.executeInstruction(cpu);
                return cpu.gpr[2];
            };
            const auto word = [&](uint32_t offset)
            {
                return static_cast<uint32_t>(bytes[offset]) | static_cast<uint32_t>(bytes[offset + 1u]) << 8u |
                       static_cast<uint32_t>(bytes[offset + 2u]) << 16u | static_cast<uint32_t>(bytes[offset + 3u]) << 24u;
            };
            for (uint32_t offset = 0u; offset < 4u; ++offset)
            {
                t.Equals(run({access(kLwl, 2u, offset + 3u), access(kLwr, 2u, offset)}), word(offset), "LWL, LWR read a word from any address");
                t.Equals(run({access(kLwr, 2u, offset), access(kLwl, 2u, offset + 3u)}), word(offset), "so do LWR, LWL");
                t.Equals(run({access(kLwl, 2u, offset + 3u), kNop, access(kLwr, 2u, offset)}), word(offset), "and with an instruction between them");
            }
            t.Equals(run({access(kLw, 2u, 0u), access(kLwr, 2u, 6u)}), 0x44338877u, "LWR leaves the upper half of the word that LW brings");
            t.Equals(run({access(kLwl, 2u, 1u)}), 0x2211CCDDu, "LWL alone leaves the lower half of the register");
            t.Equals(run({access(kLw, 3u, 4u), access(kLwl, 2u, 1u)}), 0x2211CCDDu, "a load of another register is not taken");
        });

        tc.Run("unknown SID remains unhandled without a loaded IRX", [](TestCase &t)
        {
            iop_test::Host host;
            ps2x::iop::IopSubsystem subsystem(host);

            ps2x::iop::RpcRequest request{};
            request.sid = 0xDEADC0DEu;
            request.function = 0x99u;
            const ps2x::iop::RpcResult result = subsystem.handleRpc(request);
            t.IsFalse(result.handled, "an unknown SID should not be claimed by the IOP subsystem");
            t.Equals(result.resultAddress, 0u, "an unknown SID should not return a guest result address");
            t.IsFalse(result.signalNowaitCompletion, "an unknown SID should not signal nowait completion");
            t.Equals(result.callbackPolicy, ps2x::iop::CallbackPolicy::RuntimeDefault,
                     "an unknown SID should preserve runtime callback handling");

        });

    });
}
