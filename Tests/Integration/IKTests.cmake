# Copyright (c) 2026 Maho Engine contributors.
# Same contract with strict floating-point operations and the alternate animation sampler.
add_library(TestIKStrict STATIC
    "${MAHO_ROOT}/Plugins/Gameplay/Features/AnimationFeature/Private/IK/IKSolver.cpp")
maho_configure_target(TestIKStrict)
target_link_libraries(TestIKStrict PUBLIC Maho::IKInterface)
if(MSVC)
    target_compile_options(TestIKStrict PRIVATE /fp:strict)
else()
    target_compile_options(TestIKStrict PRIVATE -ffp-contract=off)
endif()

add_executable(MahoIKSolverTests IKTests.cpp)
maho_configure_target(MahoIKSolverTests)
target_link_libraries(MahoIKSolverTests PRIVATE Maho::IK)
add_test(NAME Gameplay.IK.Solver COMMAND MahoIKSolverTests
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoIKSolverTests>")

function(maho_ik_contract target name solver)
    add_executable(${target} IKTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    target_compile_definitions(${target} PRIVATE MAHO_TEST_IK_GAMEPLAY=1)
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::IKFeature ${solver})
    maho_link_plugins(${target} ECS Animation ${ARGN})
    add_test(NAME ${name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 90)
endfunction()

maho_ik_contract(MahoIKTests Gameplay.IK Maho::IK RenderScene)
target_compile_definitions(MahoIKTests PRIVATE MAHO_TEST_IK_GRAPHICS=1)
target_link_libraries(MahoIKTests PRIVATE Maho::IKGraphics Maho::SceneComponent Maho::GPUDrivenBackend)
maho_ik_contract(MahoIKReplacementTests Gameplay.IK.Alternative TestIKStrict
    OVERRIDES Animation=TestAnimationLinear)
