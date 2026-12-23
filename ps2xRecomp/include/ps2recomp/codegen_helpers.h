#ifndef PS2RECOMP_CODEGEN_HELPERS_H
#define PS2RECOMP_CODEGEN_HELPERS_H

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <fmt/format.h>

namespace ps2recomp::codegen
{
    inline std::string formatFloatLiteral(float value)
    {
        if (!std::isfinite(value))
        {
            return (value < 0.0f) ? "-INFINITY" : "INFINITY";
        }

        std::string literal = fmt::format("{:.9g}", value);
        if (literal.find_first_of(".eE") == std::string::npos)
        {
            literal += ".0";
        }
        literal += 'f';
        return literal;
    }

    // ctx->pc holds the address of the instruction that runs, but only where something can see it: a call into the
    // runtime, a way out of the function, and the complete path of a load or store (an address error, a diagnostic).
    // For an instruction that has no other way than the last one this returns its code with the address handed to
    // that path (READ32(a) becomes READ32_AT(pc, a), in a delay slot READ32_DS(pc, branch pc, a)); it needs no store of
    // ctx->pc before it. Returns nothing for every other instruction, and for code this function does not know.
    std::optional<std::string> withoutPcStore(std::string_view code, uint32_t pc, std::optional<uint32_t> branchPc = std::nullopt);

    inline std::string vuMaskExpr(uint8_t dest_mask)
    {
        return fmt::format("_mm_castsi128_ps(_mm_set_epi32({}, {}, {}, {}))",
                           (dest_mask & 0x1) ? -1 : 0,
                           (dest_mask & 0x2) ? -1 : 0,
                           (dest_mask & 0x4) ? -1 : 0,
                           (dest_mask & 0x8) ? -1 : 0);
    }
}

#endif // PS2RECOMP_CODEGEN_HELPERS_H
