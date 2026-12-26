# Copyright (c) 2026 Maho Engine contributors.
# Default Lua 5.4.7 backend for the `Script` logical module (`MahoScriptLua54`).
#
# Third-party isolation (R0-1 approved):
#   - `Maho::ThirdParty::Lua54` (MIT, pure ANSI C) is linked PRIVATE to `MahoScriptLua54` only.
#   - Consumers depend solely on `Maho::Script` and logical module `"Script"`.

add_subdirectory(ThirdParty)

maho_add_plugin(
    NAME MahoScriptLua54
    MODULE Script
    DEFAULT
    SOURCES
        Lua54/Lua54ScriptModule.cpp
    PRIVATE_DEPS
        Maho::Script
        Maho::Log
        Maho::VFS
        Maho::Reflect
        Maho::ThirdParty::Lua54
)

set_property(TARGET MahoScriptLua54 PROPERTY MAHO_RUNTIME_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/LICENSE.lua.txt")
