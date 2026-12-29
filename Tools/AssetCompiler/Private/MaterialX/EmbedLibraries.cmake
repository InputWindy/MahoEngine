# Copyright (c) 2026 Maho Engine contributors.
# Preserve the XML bytes (including copyright headers) and avoid MSVC's
# string-literal length limit. All output belongs to the build tree.
cmake_minimum_required(VERSION 3.25)
file(WRITE "${OUTPUT}" [=[
// Generated MaterialX definitions. Copyright Contributors to the MaterialX Project.
// SPDX-License-Identifier: Apache-2.0
#include "Libraries.h"

namespace Maho::AssetCompiler::Detail
{
std::string_view MaterialXLibrary(std::string_view Name) noexcept
{
]=])
foreach(name IN LISTS NAMES)
    file(READ "${ROOT}/${name}" hex HEX)
    string(REGEX REPLACE "(................................)" "\\1\n" lines "${hex}")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${lines}")
    file(APPEND "${OUTPUT}" "    if (Name == \"${name}\")\n    {\n"
        "        static constexpr unsigned char Data[] = {\n${bytes}\n        };\n"
        "        return {reinterpret_cast<const char*>(Data), sizeof(Data)};\n    }\n")
endforeach()
file(APPEND "${OUTPUT}" "    return {};\n}\n} // namespace Maho::AssetCompiler::Detail\n")
