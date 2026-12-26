# Copyright (c) 2026 Maho Engine contributors.
# Default Lua 5.4.7 backend for the `Script` logical module (`MahoScriptLua54`).
#
# Third-party isolation (R0-1 approved):
#   - `Maho::ThirdParty::Lua54` (MIT, pure ANSI C) is linked PRIVATE to `MahoScriptLua54` only.
#   - Consumers depend solely on `Maho::Script` and logical module `"Script"`.

include(MahoThirdParty)
maho_ensure_lua54()

maho_add_plugin(
    NAME MahoScriptLua54
    MODULE Script
    DEFAULT
    SOURCES
        Private/Lua54ScriptModule.cpp
    PRIVATE_DEPS
        Maho::Script
        Maho::Log
        Maho::VFS
        Maho::Reflect
        Maho::ThirdParty::Lua54
)
