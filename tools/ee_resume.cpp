// Offline only. Feed the private, ELF-verified ranges from ee_resume.py to
// the ordinary EE recompiler. No guest instructions are decoded at runtime.
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/code_generator.h"

#include <fstream>
#include <iostream>
#include <stdexcept>

int main(int argc, char **argv)
try
{
    if (argc != 3)
        throw std::runtime_error("usage: ee_resume ranges.txt output.cpp");

    std::ifstream ranges(argv[1]);
    if (!ranges)
        throw std::runtime_error("cannot open input ranges");
    std::ofstream output;
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.open(argv[2]);
    output << "#include \"ps2_runtime_macros.h\"\n#include \"ps2_runtime.h\"\n"
              "#include \"ps2_syscalls.h\"\n#include \"ps2_stubs.h\"\n";

    const std::vector<ps2recomp::Section> sections;
    ps2recomp::CodeGenerator generator({}, sections);
    ps2recomp::R5900Decoder decoder;
    uint32_t start;
    while (ranges >> std::hex >> start)
    {
        ps2recomp::Function block{};
        block.start = start;
        block.name = "resume_" + std::to_string(start);
        if (!(ranges >> block.end) || block.end <= start || ((block.end | start) & 3u))
            throw std::runtime_error("invalid resume range");
        for (auto pc = start; pc < block.end; pc += 4)
        {
            uint32_t word;
            if (!(ranges >> word))
                throw std::runtime_error("short resume range");
            block.instructions.push_back(decoder.decodeInstruction(pc, word, false));
        }
        if (block.instructions.back().hasDelaySlot)
            throw std::runtime_error("missing delay slot in " + block.name);
        // Only name this block. All other transfers must use normal guest
        // dispatch, including calls to existing exact syscall entries.
        generator.setRenamedFunctions({{start, block.name}});
        const auto code = generator.generateFunction(block, block.instructions, false);
        if (code.find("throw std::runtime_error") != std::string::npos)
            throw std::runtime_error("unhandled instruction in " + block.name);
        output << code;
    }
    if (!ranges.eof())
        throw std::runtime_error("malformed resume range");
    output.close();
    return 0;
}
catch (const std::exception &error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
