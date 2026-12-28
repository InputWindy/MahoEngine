# Copyright (c) 2026 Maho Engine contributors.
function(maho_animation_skin_contract target name)
    add_executable(${target} AnimationSkinTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Runtime Maho::AnimationSkin Maho::SceneComponent)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${target} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${target} ECS Animation RenderScene ${ARGN})
    add_test(NAME ${name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 90)
endfunction()

maho_animation_skin_contract(MahoAnimationSkinTests Gameplay.Animation.Skin)
target_link_libraries(MahoAnimationSkinTests PRIVATE Maho::AnimationSkinGPUDriven Maho::GPUDrivenBackend)
target_compile_definitions(MahoAnimationSkinTests PRIVATE MAHO_TEST_SKIN_GRAPHICS=1)

# Identical gameplay consumer with the alternative sampler and no Graphics.
maho_animation_skin_contract(MahoAnimationSkinReplacementTests Gameplay.Animation.Skin.Alternative
    OVERRIDES Animation=TestAnimationLinear)
