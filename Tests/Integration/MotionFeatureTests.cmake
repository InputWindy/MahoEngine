# Copyright (c) 2026 Maho Engine contributors.
# Compile the same solver under a different floating-point policy, using only the public API
# from the consumer. Navigation's second implementation is defined by NavigationTests.cmake.
set(_motion_physics "${MAHO_ROOT}/Plugins/Gameplay/Features/PhysicsFeature/Private/Physics")
maho_add_plugin(NAME TestPhysicsStrict MODULE Physics
    SOURCES "${_motion_physics}/PhysicsModule.cpp" "${_motion_physics}/PhysicsWorld.cpp"
            "${_motion_physics}/PhysicsCollision.cpp" "${_motion_physics}/PhysicsOverlap.cpp"
    PRIVATE_DEPS Maho::Physics)
unset(_motion_physics)
if(MSVC)
    target_compile_options(TestPhysicsStrict PRIVATE /fp:strict)
else()
    target_compile_options(TestPhysicsStrict PRIVATE -ffp-contract=off)
endif()

function(maho_motion_feature_contract target name)
    add_executable(${target} MotionFeatureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::PhysicsFeature Maho::NavigationFeature
        Maho::SceneComponent)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${target} ECS Physics Navigation ${ARGN})
    add_test(NAME ${name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endfunction()

maho_motion_feature_contract(MahoMotionFeatureTests Gameplay.MotionFeatures)
maho_motion_feature_contract(MahoMotionFeatureReplacementTests Gameplay.MotionFeatures.Replacement
    OVERRIDES Physics=TestPhysicsStrict Navigation=AlternativeNavigationProvider)
