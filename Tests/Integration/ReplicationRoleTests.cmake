# Copyright (c) 2026 Maho Engine contributors.
set(role_fixture "${CMAKE_CURRENT_LIST_DIR}/ReplicationRoles")
set(role_rule "${MAHO_ROOT}/Plugins/Gameplay/Features/ScriptFeature/GameplayRoles.cmake")
add_test(NAME Gameplay.Replication.Roles.Configuration
    COMMAND "${CMAKE_COMMAND}" "-DFIXTURE=${role_fixture}" "-DRULE=${role_rule}"
        "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/RoleConfig" -P "${role_fixture}/CheckConfig.cmake")

if(NOT MAHO_TEST_EXTERNAL_PROVIDERS)
    return()
endif()

function(maho_test_game_role role)
    set(target "MahoRole${role}")
    add_executable(${target} "${role_fixture}/RoleApp.cpp" "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::ReplicationFeature)
    maho_gameplay_role(${target} ROLE ${role}
        SHARED_SOURCES "${role_fixture}/Shared.cpp"
        SERVER_SOURCES "${role_fixture}/Server.cpp"
        CLIENT_SOURCES "${role_fixture}/Client.cpp"
        SHARED_LUA "Game.Shared=${role_fixture}/Shared.lua"
        SERVER_LUA "Game.Server=${role_fixture}/Server.lua"
        CLIENT_LUA "Game.Client=${role_fixture}/Client.lua")
    maho_link_plugins(${target} ECS Replication Script Log VFS Reflect)
    set(prefix "${CMAKE_CURRENT_BINARY_DIR}/MahoGameplayRoles/${target}/${role}-$<CONFIG>")
    file(GENERATE OUTPUT "${prefix}.sources" CONTENT "$<TARGET_PROPERTY:${target},SOURCES>")
    if(MSVC)
        target_link_options(${target} PRIVATE "/MAP:${prefix}.map")
    elseif(APPLE)
        target_link_options(${target} PRIVATE "LINKER:-map,${prefix}.map")
    else()
        target_link_options(${target} PRIVATE "LINKER:-Map,${prefix}.map")
    endif()
    add_test(NAME Gameplay.Replication.Roles.${role}
        COMMAND "${CMAKE_COMMAND}" "-DROLE=${role}" "-DBIN=$<TARGET_FILE:${target}>" "-DPREFIX=${prefix}"
            -P "${role_fixture}/CheckRole.cmake")
    set_tests_properties(Gameplay.Replication.Roles.${role} PROPERTIES TIMEOUT 60)
endfunction()
maho_test_game_role(GameServer)
maho_test_game_role(GameClient)
maho_test_game_role(GameHost)
