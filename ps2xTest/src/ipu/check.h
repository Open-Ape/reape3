#pragma once

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>

#ifdef _MSC_VER
#include <crtdbg.h>
// A debug build of Microsoft's library shows a window when one of its own checks fails. A test prints the text and ends.
inline const int no_window = _CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, [](int, char* text, int*) -> int {
    std::fputs(text, stderr);
    std::_Exit(3);
});
#endif

// Stays on in optimised builds.
#define CHECK(expression) \
    do { \
        if (!(expression)) throw std::runtime_error(std::string(__FILE__) + ':' + std::to_string(__LINE__) + ": " #expression); \
    } while (false)
