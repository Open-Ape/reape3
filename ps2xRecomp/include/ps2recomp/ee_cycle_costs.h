#ifndef PS2RECOMP_EE_CYCLE_COSTS_H
#define PS2RECOMP_EE_CYCLE_COSTS_H

#include "ps2recomp/types.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace ps2recomp
{
    // EE (R5900) cycles charged for recompiled code, in eighths of an EE cycle (294.912 MHz).
    // The rates follow PCSX2's interpreter/recompiler cycle table (pcsx2/R5900OpcodeTables.cpp, namespace
    // Opcodes::Cycles, PCSX2 team): about 1.1 cycles for an ordinary instruction, more for branches and memory
    // accesses, and the multi-cycle latencies of the integer and FPU multiply/divide units. Only the values are
    // used: the recompiler sums them per basic block, the generated code adds a block's sum when it enters the
    // block, and pays the total at the next loop back-edge checkpoint.
    namespace ee_cycles
    {
        inline constexpr uint32_t kDefault = 9;
        inline constexpr uint32_t kBranch = 11;
        inline constexpr uint32_t kCopDefault = 7;
        inline constexpr uint32_t kMult = 2 * 8;
        inline constexpr uint32_t kDiv = 14 * 8;
        inline constexpr uint32_t kMmiMult = 3 * 8;
        inline constexpr uint32_t kMmiDiv = 22 * 8;
        inline constexpr uint32_t kMmiDefault = 14;
        inline constexpr uint32_t kFpuMult = 4 * 8;
        inline constexpr uint32_t kFpuDiv = 6 * 8;   // DIV.S, SQRT.S
        inline constexpr uint32_t kFpuRsqrt = 8 * 8; // RSQRT.S
        inline constexpr uint32_t kLoadStore = 14;
    }

    // Cost of one instruction, decoded from its raw word.
    inline uint32_t eeInstructionCostEighths(uint32_t raw) noexcept
    {
        using namespace ee_cycles;
        const uint32_t op = raw >> 26;
        const uint32_t rs = (raw >> 21) & 0x1Fu;
        const uint32_t sa = (raw >> 6) & 0x1Fu;
        const uint32_t fn = raw & 0x3Fu;
        switch (op)
        {
        case 0x00: // SPECIAL
            if (fn == 0x18u || fn == 0x19u) return kMult;              // MULT, MULTU
            if (fn == 0x1Au || fn == 0x1Bu) return kDiv;               // DIV, DIVU
            if (fn == 0x08u || fn == 0x09u) return kBranch;            // JR, JALR
            return kDefault;
        case 0x01: // REGIMM: branches (and traps)
        case 0x02: case 0x03: // J, JAL
        case 0x04: case 0x05: case 0x06: case 0x07: // BEQ, BNE, BLEZ, BGTZ
        case 0x14: case 0x15: case 0x16: case 0x17: // branch likely
            return kBranch;
        case 0x10: // COP0
            return kCopDefault;
        case 0x11: // COP1 (FPU)
            if (rs == 0x08u) return kBranch; // BC1x
            if (rs == 0x10u)                 // S format
            {
                switch (fn)
                {
                case 0x02u: case 0x1Au: case 0x1Cu: case 0x1Du: case 0x1Eu: case 0x1Fu:
                    return kFpuMult; // MUL, MULA, MADD, MSUB, MADDA, MSUBA
                case 0x03u: case 0x04u:
                    return kFpuDiv; // DIV, SQRT
                case 0x16u:
                    return kFpuRsqrt; // RSQRT
                default:
                    return kCopDefault;
                }
            }
            return kCopDefault;
        case 0x12: // COP2 (VU0 macro)
            return rs == 0x08u ? kBranch : kCopDefault;
        case 0x1C: // MMI
            switch (fn)
            {
            case 0x00u: case 0x01u: // MADD, MADDU
            case 0x18u: case 0x19u: case 0x20u: case 0x21u: // MULT1, MULTU1, MADD1, MADDU1
                return kMult;
            case 0x1Au: case 0x1Bu: // DIV1, DIVU1
                return kDiv;
            case 0x09u: // MMI2
                if (sa == 0x0Du || sa == 0x1Du) return kMmiDiv; // PDIVW, PDIVBW
                if (sa == 0x00u || sa == 0x04u || sa == 0x0Cu || sa == 0x10u || sa == 0x11u ||
                    sa == 0x14u || sa == 0x15u || sa == 0x1Cu)
                    return kMmiMult; // PMADDW, PMSUBW, PMULTW, PMADDH, PHMADH, PMSUBH, PHMSBH, PMULTH
                return kMmiDefault;
            case 0x29u: // MMI3
                if (sa == 0x0Du) return kMmiDiv; // PDIVUW
                if (sa == 0x00u || sa == 0x0Cu) return kMmiMult; // PMADDUW, PMULTUW
                return kMmiDefault;
            default:
                return kMmiDefault;
            }
        case 0x1A: case 0x1B: // LDL, LDR
        case 0x1E: case 0x1F: // LQ, SQ
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E:
        case 0x31: case 0x36: case 0x37: case 0x39: case 0x3E: case 0x3F: // LWC1, LQC2, LD, SWC1, SQC2, SD
            return kLoadStore;
        default:
            return kDefault;
        }
    }

    // EE cost, in eighths of a cycle, of the basic block that starts at instructions[first]: every instruction up to
    // the next block start (a label, see isBlockStart) or up to and including the delay slot of the first branch.
    // The generated function adds this when control enters the block, so it pays for the path that actually runs.
    template <typename IsBlockStart>
    inline uint32_t eeBlockCostEighths(const std::vector<Instruction> &instructions, size_t first,
                                       IsBlockStart isBlockStart) noexcept
    {
        uint64_t eighths = 0u;
        for (size_t i = first; i < instructions.size(); ++i)
        {
            const Instruction &inst = instructions[i];
            if (i != first && isBlockStart(inst.address))
                break;
            eighths += eeInstructionCostEighths(inst.raw);
            if (inst.hasDelaySlot)
            {
                if (i + 1 < instructions.size() && instructions[i + 1].address == inst.address + 4u)
                    eighths += eeInstructionCostEighths(instructions[i + 1].raw);
                break;
            }
        }
        return static_cast<uint32_t>(std::min<uint64_t>(eighths, 0x0FFFFFFFu));
    }
}

#endif // PS2RECOMP_EE_CYCLE_COSTS_H
