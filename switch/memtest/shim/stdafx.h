#pragma once
// memtest stand-in for DAORecomp/stdafx.h: what kernel/memory.cpp and memory_switch.cpp need,
// without windows.h, fmt or the rest of the runtime.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <ppc_config.h>
#include <ppc_context.h>
#undef PPC_IMAGE_BASE
#undef PPC_IMAGE_SIZE
#undef PPC_CODE_BASE
#undef PPC_CODE_SIZE

#include <byteswap.h>

#include <switch.h>

// LOGI/LOGW/LOGE with "{}" and "{:X}" placeholders, to the debug output and stdout.
namespace memtest
{
    inline void FormatInto(std::ostringstream& o, std::string_view& f)
    {
        o << f;
        f = {};
    }
    template<typename T, typename... Rest>
    void FormatInto(std::ostringstream& o, std::string_view& f, const T& v, const Rest&... rest)
    {
        const size_t open = f.find('{');
        if (open == std::string_view::npos)
            return;
        const size_t close = f.find('}', open);
        o << f.substr(0, open);
        const bool hex = f.substr(open, close - open).find('X') != std::string_view::npos;
        if (hex)
            o << std::uppercase << std::hex;
        if constexpr (std::is_pointer_v<T>)
            o << (const void*)v;
        else
            o << v;
        if (hex)
            o << std::dec << std::nouppercase;
        f = f.substr(close + 1);
        FormatInto(o, f, rest...);
    }
    template<typename... Args>
    void Log(const char* level, std::string_view f, const Args&... args)
    {
        std::ostringstream o;
        FormatInto(o, f, args...);
        const std::string line = std::string("[") + level + "] " + o.str();
        printf("%s\n", line.c_str());
        svcOutputDebugString(line.c_str(), line.size());
    }
}
#define LOGI(...) ::memtest::Log("I", __VA_ARGS__)
#define LOGW(...) ::memtest::Log("W", __VA_ARGS__)
#define LOGE(...) ::memtest::Log("E", __VA_ARGS__)

// xbox.h's be<T> does not compile with GCC (constructors in anonymous structs); memory.cpp only
// needs the guest structures in types.h to declare, so a layout-only stand-in is enough.
template<typename T> struct be { T value; };
