# Copyright (c) 2026 Maho Engine contributors.
include_guard(GLOBAL)

# A source may belong to exactly one group. Compare actual paths, including
# symlink aliases. An excluded file can be absent from a role-only checkout.
function(_maho_role_path out path base)
    if(path MATCHES "[$<>;]" OR path STREQUAL "")
        message(FATAL_ERROR "Expected a literal gameplay file path, got '${path}'")
    endif()
    file(REAL_PATH "${path}" real BASE_DIRECTORY "${base}")
    if(WIN32)
        string(TOLOWER "${real}" real)
    endif()
    set(${out} "${real}" PARENT_SCOPE)
endfunction()

# Check the final target as well. Later target_sources calls must not put
# excluded translation units back into an otherwise correct role.
function(_maho_validate_gameplay_sources)
    get_property(apps DIRECTORY PROPERTY MAHO_GAMEPLAY_TARGETS)
    foreach(app IN LISTS apps)
        get_property(excluded TARGET "${app}" PROPERTY MAHO_EXCLUDED_GAMEPLAY_FILES)
        get_property(root TARGET "${app}" PROPERTY SOURCE_DIR)
        get_property(inputs TARGET "${app}" PROPERTY SOURCES)
        foreach(source IN LISTS inputs)
            if(NOT source MATCHES "[$<>;]")
                _maho_role_path(real "${source}" "${root}")
                if(real IN_LIST excluded)
                    message(FATAL_ERROR "Excluded gameplay file added to ${app}: ${source}")
                endif()
            endif()
        endforeach()
    endforeach()
endfunction()

# Attach to a single application after maho_add_application. Lua entries
# are Name=source.lua. They run once in list order, common before private.
function(maho_gameplay_role target)
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "Unknown gameplay target '${target}'")
    endif()
    get_property(kind TARGET "${target}" PROPERTY TYPE)
    get_property(imported TARGET "${target}" PROPERTY IMPORTED)
    get_property(alias TARGET "${target}" PROPERTY ALIASED_TARGET)
    get_property(configured TARGET "${target}" PROPERTY MAHO_GAMEPLAY_ROLE SET)
    if(imported OR alias OR NOT kind MATCHES "^(EXECUTABLE|SHARED_LIBRARY)$")
        message(FATAL_ERROR "Expected an application target for gameplay role '${target}'")
    endif()
    if(configured)
        message(FATAL_ERROR "Gameplay role already set for ${target}")
    endif()
    set(keys SHARED_SOURCES SERVER_SOURCES CLIENT_SOURCES SHARED_LUA SERVER_LUA CLIENT_LUA)
    set(seen "")
    foreach(arg IN LISTS ARGN)
        if(arg STREQUAL "ROLE" OR arg IN_LIST keys)
            if(arg IN_LIST seen)
                message(FATAL_ERROR "Repeated gameplay keyword ${arg} in ${target}")
            endif()
            list(APPEND seen "${arg}")
        endif()
    endforeach()
    cmake_parse_arguments(PARSE_ARGV 1 game "" "ROLE" "${keys}")
    if(game_UNPARSED_ARGUMENTS OR game_KEYWORDS_MISSING_VALUES OR
       NOT "${game_ROLE}" MATCHES "^(GameServer|GameClient|GameHost)$")
        message(FATAL_ERROR "Expected ROLE GameServer, GameClient or GameHost for ${target}")
    endif()
    set(server 1)
    set(client 1)
    set(groups SHARED)
    if(game_ROLE STREQUAL "GameClient")
        set(server 0)
    else()
        list(APPEND groups SERVER)
    endif()
    if(game_ROLE STREQUAL "GameServer")
        set(client 0)
    else()
        list(APPEND groups CLIENT)
    endif()
    set(paths "")
    get_property(root TARGET "${target}" PROPERTY SOURCE_DIR)
    get_property(existing TARGET "${target}" PROPERTY SOURCES)
    foreach(source IN LISTS existing)
        if(NOT source MATCHES "[$<>;]")
            _maho_role_path(real "${source}" "${root}")
            list(APPEND paths "${real}")
        endif()
    endforeach()

    set(sources "")
    set(excluded "")
    set(names _G maho package coroutine table io os string math utf8 debug)
    set(data "")
    set(modules "")
    set(count 0)
    foreach(group IN ITEMS SHARED SERVER CLIENT)
        foreach(type IN ITEMS SOURCES LUA)
            foreach(item IN LISTS game_${group}_${type})
                if(type STREQUAL "LUA")
                    if(NOT item MATCHES "^([a-zA-Z_][a-zA-Z_0-9]*(\\.[a-zA-Z_][a-zA-Z_0-9]*)*)=(.+\\.lua)$")
                        message(FATAL_ERROR "Expected Lua Name=file.lua in ${target}, got '${item}'")
                    endif()
                    set(name "${CMAKE_MATCH_1}")
                    set(path "${CMAKE_MATCH_3}")
                    if(name IN_LIST names)
                        message(FATAL_ERROR "Duplicate or reserved gameplay module '${name}' in ${target}")
                    endif()
                    list(APPEND names "${name}")
                else()
                    set(path "${item}")
                    if(NOT path MATCHES "\\.(c|C|cc|cpp|cxx|m|mm)$")
                        message(FATAL_ERROR "Expected native gameplay source in ${target}, got '${path}'")
                    endif()
                endif()
                _maho_role_path(real "${path}" "${CMAKE_CURRENT_SOURCE_DIR}")
                if(real IN_LIST paths)
                    message(FATAL_ERROR "Duplicate gameplay file or conflicting role for '${path}' in ${target}")
                endif()
                list(APPEND paths "${real}")
                if(NOT group IN_LIST groups)
                    list(APPEND excluded "${real}")
                    continue()
                endif()
                cmake_path(ABSOLUTE_PATH path NORMALIZE)
                if(NOT EXISTS "${path}" OR IS_DIRECTORY "${path}")
                    message(FATAL_ERROR "Missing gameplay source '${path}' for ${target}")
                endif()
                if(type STREQUAL "SOURCES")
                    list(APPEND sources "${path}")
                    continue()
                endif()

                # Store bytes, not C++ literals. Quotes, delimiter sequences,
                # UTF-8, backslashes and long Lua chunks survive unchanged.
                set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
                file(READ "${path}" bytes HEX)
                string(REPEAT "[0-9a-f]" 32 row)
                string(REGEX REPLACE "(${row})" "\\1\n" bytes "${bytes}")
                string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${bytes}")
                string(APPEND data "constexpr unsigned char Text${count}[] = {\n${bytes}0};\n")
                string(APPEND modules
                    "    {\"${name}\", EGroup::${group}, Text${count}, sizeof(Text${count})-1},\n")
                math(EXPR count "${count}+1")
            endforeach()
        endforeach()
    endforeach()
    if(NOT count AND NOT sources)
        message(FATAL_ERROR "No selected gameplay inputs for ${target}")
    endif()
    set_property(TARGET "${target}" PROPERTY MAHO_GAMEPLAY_ROLE "${game_ROLE}")
    if(excluded)
        get_property(scheduled DIRECTORY PROPERTY MAHO_GAMEPLAY_TARGETS SET)
        if(NOT scheduled)
            cmake_language(DEFER CALL _maho_validate_gameplay_sources)
        endif()
        set_property(DIRECTORY APPEND PROPERTY MAHO_GAMEPLAY_TARGETS "${target}")
        set_property(TARGET "${target}" PROPERTY MAHO_EXCLUDED_GAMEPLAY_FILES "${excluded}")
    endif()
    target_compile_definitions("${target}" PRIVATE MAHO_GAME_SERVER=${server} MAHO_GAME_CLIENT=${client})
    if(sources)
        target_sources("${target}" PRIVATE ${sources})
    endif()
    if(NOT count)
        return()
    endif()

    set(dir "${CMAKE_CURRENT_BINARY_DIR}/MahoGameplayRoles/${target}")
    file(MAKE_DIRECTORY "${dir}")
    file(CONFIGURE OUTPUT "${dir}/MahoGameplayScripts.h" @ONLY CONTENT [=[
#pragma once
#include <ReplicationFeature/ReplicationModel.h>
#include <ScriptFeature/GameplayScripts.h>
#include <optional>
#include <string>

namespace Maho::Gameplay
{
struct FGameplayProgram
{
    std::string Entry;
    FScriptSourceLoader SourceLoader;
};
[[nodiscard]] std::optional<FGameplayProgram> GameplayProgram(EReplicationRole Role);
}
]=])
    file(CONFIGURE OUTPUT "${dir}/MahoGameplayScripts.cpp" @ONLY CONTENT [=[
#include "MahoGameplayScripts.h"
#include <string_view>

namespace Maho::Gameplay
{
namespace
{
enum class EGroup { SHARED, SERVER, CLIENT };
struct FModule
{
    std::string_view Name;
    EGroup Group;
    const unsigned char* Text;
    std::size_t Size;
};
@data@
constexpr FModule Modules[] = {
@modules@};
}

std::optional<FGameplayProgram> GameplayProgram(EReplicationRole Role)
{
    EGroup Side;
    switch (Role)
    {
#if MAHO_GAME_SERVER
    case EReplicationRole::Publisher: Side = EGroup::SERVER; break;
#endif
#if MAHO_GAME_CLIENT
    case EReplicationRole::Subscriber: Side = EGroup::CLIENT; break;
#endif
    default: return {};
    }
    FGameplayProgram Program;
    for (const auto& M : Modules)
    {
        if (M.Group == EGroup::SHARED || M.Group == Side)
            Program.Entry.append("require('").append(M.Name).append("')\n");
    }
    if (Program.Entry.empty()) return {};
    Program.SourceLoader = [Side](std::string_view Name, std::string& Source, std::string& Path)
    {
        for (const auto& M : Modules)
        {
            if (M.Name == Name && (M.Group == EGroup::SHARED || M.Group == Side))
            {
                Path = std::string(Name) + ".lua";
                Source.assign(reinterpret_cast<const char*>(M.Text), M.Size);
                return true;
            }
        }
        // Returning false would permit the script provider to fall back to VFS.
        Path = "GameplayModules";
        Source = "error('module outside the gameplay manifest', 0)";
        return true;
    };
    return Program;
}
}
]=])
    target_sources("${target}" PRIVATE "${dir}/MahoGameplayScripts.cpp")
    target_include_directories("${target}" PRIVATE "${dir}")
    target_link_libraries("${target}" PRIVATE Maho::ScriptFeature Maho::ReplicationModel)
endfunction()
