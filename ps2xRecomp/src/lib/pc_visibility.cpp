#include "ps2recomp/codegen_helpers.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace ps2recomp::codegen
{
    namespace
    {
        // Anything that ends the instruction early, calls the runtime, or names the fields themselves.
        constexpr std::array kVisible = {
            std::string_view("runtime->"), std::string_view("ctx->pc"), std::string_view("in_delay_slot"),
            std::string_view("branch_pc"), std::string_view("cop0_"), std::string_view("SignalException"),
            std::string_view("ps2_syscalls"), std::string_view("ps2_stubs"), std::string_view("label_"),
            std::string_view("FUN_"), std::string_view("entry_")};
        constexpr std::array kWords = {std::string_view("return"), std::string_view("goto"), std::string_view("throw")};

        // Macros and functions that work on their arguments and the register file only.
        constexpr std::array kPurePrefix = {
            std::string_view("GPR_"), std::string_view("SET_GPR_"), std::string_view("FAST_READ"), std::string_view("FAST_WRITE"),
            std::string_view("_mm_"), std::string_view("PS2_"), std::string_view("FPU_"), std::string_view("ps2_vu_"), std::string_view("Ps2")};
        constexpr std::array kPure = {
            std::string_view("ADD32"), std::string_view("SUB32"), std::string_view("MUL32"), std::string_view("AND32"),
            std::string_view("OR32"), std::string_view("XOR32"), std::string_view("NOR32"), std::string_view("SLL32"),
            std::string_view("SRL32"), std::string_view("SRA32"), std::string_view("SLT32"), std::string_view("SLTU32"),
            std::string_view("ps2TraceGuestWrite"), std::string_view("std::memcpy"), std::string_view("sizeof"),
            std::string_view("if"), std::string_view("while"), std::string_view("switch"), std::string_view("_MM_SHUFFLE"),
            std::string_view("ps2_clz32"), std::string_view("ps2_plzcw32"), std::string_view("ps2_vclipw"),
            std::string_view("ps2_vu0_fmac_flags"), std::string_view("ps2_paddu32"), std::string_view("ps2_psubu32"),
            std::string_view("sqrtf"), std::string_view("fabsf"), std::string_view("std::sqrt"), std::string_view("std::fabs"),
            std::string_view("std::abs"), std::string_view("std::min"), std::string_view("std::max"),
            std::string_view("std::bit_cast"), std::string_view("std::countl_zero"), std::string_view("defined")};

        bool isName(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == ':';
        }

        // READ8 .. WRITE128
        bool isGuestAccess(std::string_view name)
        {
            for (const std::string_view op : {std::string_view("READ"), std::string_view("WRITE")})
                if (name.starts_with(op))
                {
                    const std::string_view width = name.substr(op.size());
                    return width == "8" || width == "16" || width == "32" || width == "64" || width == "128";
                }
            return false;
        }

        bool isPure(std::string_view name)
        {
            return std::any_of(kPurePrefix.begin(), kPurePrefix.end(), [&](std::string_view p) { return name.starts_with(p); }) ||
                   std::find(kPure.begin(), kPure.end(), name) != kPure.end();
        }
    }

    std::optional<std::string> withoutPcStore(std::string_view code, uint32_t pc, std::optional<uint32_t> branchPc)
    {
        std::string out;
        out.reserve(code.size() + 64u);
        size_t lineStart = 0u;
        while (lineStart < code.size())
        {
            size_t lineEnd = code.find('\n', lineStart);
            lineEnd = lineEnd == std::string_view::npos ? code.size() : lineEnd;
            const std::string_view line = code.substr(lineStart, lineEnd - lineStart);
            const size_t comment = line.find("//");
            const std::string_view text = line.substr(0u, comment);
            if (text.find_first_not_of(" \t") != std::string_view::npos && text[text.find_first_not_of(" \t")] == '#')
                return std::nullopt;
            for (const std::string_view visible : kVisible)
                if (text.find(visible) != std::string_view::npos)
                    return std::nullopt;

            size_t copied = 0u;
            for (size_t i = 0u; i < text.size();)
            {
                if (!isName(text[i]) || text[i] == ':' || std::isdigit(static_cast<unsigned char>(text[i])) != 0)
                {
                    ++i;
                    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i - 1])) != 0 && isName(text[i]))
                        ++i; // the rest of a number such as 0x10u
                    continue;
                }
                size_t end = i;
                while (end < text.size() && isName(text[end]))
                    ++end;
                const std::string_view name = text.substr(i, end - i);
                if (std::find(kWords.begin(), kWords.end(), name) != kWords.end())
                    return std::nullopt;
                size_t paren = end;
                while (paren < text.size() && text[paren] == ' ')
                    ++paren;
                if (paren < text.size() && text[paren] == '(')
                {
                    const bool access = isGuestAccess(name);
                    if (!access && !isPure(name))
                        return std::nullopt;
                    if (access || name == "ps2TraceGuestWrite")
                    {
                        out.append(text.substr(copied, end - copied));
                        out += access ? (branchPc ? "_DS" : "_AT") : "At";
                        out += branchPc ? fmt::format("(0x{:X}u, ", pc) : fmt::format("(0x{:x}u, ", pc);
                        if (access && branchPc)
                            out += fmt::format("0x{:X}u, ", *branchPc);
                        copied = paren + 1u;
                    }
                }
                i = end;
            }
            out.append(line.substr(copied));
            if (lineEnd < code.size())
                out += '\n';
            lineStart = lineEnd + 1u;
        }
        return out;
    }
}
