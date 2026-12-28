# Copyright (c) 2026 Maho Engine contributors.
set(_storage "${MAHO_ROOT}/Plugins/Gameplay/ECS/Private")
maho_add_plugin(NAME TestGameplayStorage MODULE ECS
    SOURCES "${_storage}/ECSModule.cpp" "${_storage}/ArchetypeStorage.cpp"
    PRIVATE_DEPS Maho::ECS)
unset(_storage)

# Same storage contract in a tools-style host with no simulation, presets, or rendering.
add_executable(MahoECSStandalone ECSStandalone.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoECSStandalone)
target_link_libraries(MahoECSStandalone PRIVATE Maho::ECS)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoECSStandalone PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoECSStandalone ECS)
add_test(NAME Gameplay.ECSStandalone COMMAND MahoECSStandalone
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoECSStandalone>")

function(maho_gameplay_isolation target name)
    add_executable(${target} GameplayIsolationTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::GameplayFramework)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${target} ECS ${ARGN})
    add_test(NAME ${name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 30)
endfunction()
maho_gameplay_isolation(MahoGameplayIsolation Gameplay.Isolation)
maho_gameplay_isolation(MahoGameplayIsolationReplacement Gameplay.IsolationReplacement
    OVERRIDES ECS=TestGameplayStorage)
target_compile_definitions(MahoGameplayIsolation PRIVATE MAHO_REPLAY_WORKERS=1)
target_compile_definitions(MahoGameplayIsolationReplacement PRIVATE MAHO_REPLAY_WORKERS=4)
