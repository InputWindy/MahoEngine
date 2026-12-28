# Copyright (c) 2026 Maho Engine contributors.
# Same consumer and logical module, alternative sequential key lookup for short tracks.
maho_add_plugin(NAME TestAnimationLinear MODULE Animation
                SOURCES "${MAHO_ROOT}/Plugins/Gameplay/Features/AnimationFeature/Private/Animation/AnimationModule.cpp"
                PRIVATE_DEPS Maho::Animation)
target_compile_definitions(TestAnimationLinear PRIVATE MAHO_ANIMATION_LINEAR_SEARCH=1)

function(maho_animation_contract target test_name)
    add_executable(${target} AnimationTests.cpp)
    maho_configure_target(${target})
    target_link_libraries(${target} PRIVATE Maho::Animation)
    maho_link_plugins(${target} Animation ${ARGN})
    add_test(NAME ${test_name} COMMAND ${target} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${target}>")
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 60)
endfunction()

maho_animation_contract(MahoAnimationTests Gameplay.Animation)
maho_animation_contract(MahoAnimationReplacementTests Gameplay.Animation.Alternative
                        OVERRIDES Animation=TestAnimationLinear)

# Exercise the opt-in gameplay trait without linking Asset or graphics services.
maho_animation_contract(MahoAnimationGameplayTests Gameplay.Animation.Framework ECS)
target_compile_definitions(MahoAnimationGameplayTests PRIVATE MAHO_ANIMATION_GAMEPLAY=1)
target_link_libraries(MahoAnimationGameplayTests PRIVATE Maho::AnimationFeature)

include(IKTests.cmake)
