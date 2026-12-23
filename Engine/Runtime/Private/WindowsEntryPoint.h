#pragma once
#include "MahoMain.h"
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <cstdlib>
#include <string>
#include <vector>

// The Windows CRT supplies UTF-16. Keep UTF-8 buffers alive for the entire call.
int wmain(int argc, wchar_t* wide[])
{
    std::vector<std::string> args(static_cast<std::size_t>(argc));
    std::vector<char*> argv(args.size() + 1, nullptr);
    for (int i = 0; i < argc; ++i)
    {
        const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1,
                                               nullptr, 0, nullptr, nullptr);
        if (bytes <= 0)
            return EXIT_FAILURE;
        args[i].resize(static_cast<std::size_t>(bytes));
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1,
                                 args[i].data(), bytes, nullptr, nullptr))
            return EXIT_FAILURE;
        argv[i] = args[i].data();
    }
    return MahoMain(argc, argv.data());
}
