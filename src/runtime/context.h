#pragma once

#include <cstdint>
#include <string>

namespace tol
{
    // Default start PC: Tales of Legendia's crt0 lives at 0x00100008, the same
    // address the corpus function table is based at (see main.cpp history).
    inline constexpr uint32_t kDefaultEntryPoint = 0x00100008u;

    // Parsed command-line options and the paths the launcher works with.
    struct Context
    {
        std::string elfPath;
        std::string isoPath;
        std::string cdRoot;
        uint32_t entryPoint = kDefaultEntryPoint;
        bool tracePrintf = false;
        bool sound = true;
        std::string rasterBackend = "sw";
        uint32_t resolutionScale = 0u; // 0: the menu's saved setting
    };
}
