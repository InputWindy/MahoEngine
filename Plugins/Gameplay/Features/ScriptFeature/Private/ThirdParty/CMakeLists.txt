# Copyright (c) 2026 Maho Engine contributors.
# Lua v5.4.7, https://github.com/lua/lua/tree/1ab3208a1fceb12fca8f24ba57d6e13c5bff15e3
# VM and standard libraries with a local Windows path macro adjustment. See LICENSE.lua.txt.
include(MahoThirdParty)

set(_lua_core_sources
    "lua/lapi.c"
    "lua/lcode.c"
    "lua/lctype.c"
    "lua/ldebug.c"
    "lua/ldo.c"
    "lua/ldump.c"
    "lua/lfunc.c"
    "lua/lgc.c"
    "lua/llex.c"
    "lua/lmem.c"
    "lua/lobject.c"
    "lua/lopcodes.c"
    "lua/lparser.c"
    "lua/lstate.c"
    "lua/lstring.c"
    "lua/ltable.c"
    "lua/ltm.c"
    "lua/lundump.c"
    "lua/lvm.c"
    "lua/lzio.c"
    "lua/lauxlib.c"
    "lua/lbaselib.c"
    "lua/lcorolib.c"
    "lua/ldblib.c"
    "lua/liolib.c"
    "lua/lmathlib.c"
    "lua/loadlib.c"
    "lua/loslib.c"
    "lua/lstrlib.c"
    "lua/ltablib.c"
    "lua/lutf8lib.c"
    "lua/linit.c"
)

add_library(maho_lua54_static STATIC ${_lua_core_sources})
target_include_directories(maho_lua54_static PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/lua")
if(MAHO_PLATFORM STREQUAL "IOS")
    # iOS forbids system()/popen(); avoid calling unavailable POSIX process APIs.
    target_compile_definitions(maho_lua54_static PRIVATE LUA_USE_IOS)
elseif(UNIX AND NOT APPLE)
    target_compile_definitions(maho_lua54_static PRIVATE LUA_USE_POSIX)
elseif(APPLE)
    target_compile_definitions(maho_lua54_static PRIVATE LUA_USE_MACOSX)
endif()
_maho_configure_third_party_target(maho_lua54_static)
if(UNIX AND NOT APPLE)
    target_link_libraries(maho_lua54_static PRIVATE m)
endif()
add_library(Maho::ThirdParty::Lua54 ALIAS maho_lua54_static)
