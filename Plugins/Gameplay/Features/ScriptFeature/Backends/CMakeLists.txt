# Copyright (c) 2026 Maho Engine contributors.
# Language-agnostic Scripting Abstraction Layer (`Script` logical module).
#
# Architectural separation (R1):
#   - `Maho::Script` is a pure header-only INTERFACE defining language-agnostic contracts
#     (`FScriptValue`, `FScriptBackendInfo`, `IScriptRuntime`, `IScriptVM`) usable across
#     Lua, Python, JavaScript, C#, or any custom scripting runtime.
#   - Concrete language runtimes live in their own subdirectories and publish logical module `"Script"`.
#   - Default backend: `Backends/Lua54` (`MahoScriptLua54`, Lua 5.4.7, MIT).
#     Projects may swap backends at build time via `maho_link_plugins(... OVERRIDES Script=<Backend>)`.

add_library(MahoScriptInterface INTERFACE)
add_library(Maho::Script ALIAS MahoScriptInterface)
target_include_directories(MahoScriptInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoScriptInterface INTERFACE Maho::Core)

maho_defer_default(Script MahoScriptLua54 Lua54)
