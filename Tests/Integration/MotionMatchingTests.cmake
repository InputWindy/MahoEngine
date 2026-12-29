# Copyright (c) 2026 Maho Engine contributors.
# The search-only host has no ECS or Gameplay dependency.
function(maho_motion_contract host name gameplay)
    add_executable(${host} MotionMatchingTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE Maho::Runtime Maho::MotionMatching)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${host} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    if(gameplay)
        target_compile_definitions(${host} PRIVATE MAHO_TEST_MOTION_GAMEPLAY=1)
        target_link_libraries(${host} PRIVATE Maho::MotionPlayback)
        maho_link_plugins(${host} ECS Animation ${ARGN})
    else()
        maho_link_plugins(${host} Animation)
    endif()
    add_test(NAME ${name} COMMAND ${host} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endfunction()

maho_motion_contract(MahoMotionMatchingTests Gameplay.MotionMatching OFF)
maho_motion_contract(MahoMotionPlaybackTests Gameplay.MotionMatching.Playback ON)
maho_motion_contract(MahoMotionPlaybackReplacementTests Gameplay.MotionMatching.Alternative ON
    OVERRIDES Animation=TestAnimationLinear)
