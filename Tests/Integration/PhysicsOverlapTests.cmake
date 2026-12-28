# Copyright (c) 2026 Maho Engine contributors.
function(maho_overlap_contract target name)
    add_executable(${target} PhysicsOverlapTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::PhysicsFeature Maho::SceneComponent)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${target} ECS Physics ${ARGN})
    add_test(NAME ${name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 90)
endfunction()

maho_overlap_contract(MahoPhysicsOverlapTests Gameplay.PhysicsOverlap)
maho_overlap_contract(MahoPhysicsOverlapReplacementTests Gameplay.PhysicsOverlap.Replacement
    OVERRIDES Physics=TestPhysicsStrict)
