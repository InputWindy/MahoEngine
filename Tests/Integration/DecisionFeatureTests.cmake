# Copyright (c) 2026 Maho Engine contributors.
# Both targets run the same ECS consumer without requiring Asset, graphics or a scene module.
function(maho_decision_feature_contract host name)
    add_executable(${host} DecisionFeatureTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE Maho::Runtime Maho::AIFeature Maho::AnimationFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${host} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(${host} ECS AI Animation ${ARGN})
    add_test(NAME ${name} COMMAND ${host} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endfunction()

maho_decision_feature_contract(MahoDecisionFeatureTests Gameplay.DecisionFeatures)
maho_decision_feature_contract(MahoDecisionFeatureReplacementTests Gameplay.DecisionFeatures.Alternative
    OVERRIDES AI=SegmentedAI Animation=TestAnimationLinear)

function(maho_perception_contract host name)
    add_executable(${host} AIPerceptionTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(${host})
    target_link_libraries(${host} PRIVATE Maho::Runtime Maho::AIPerceptionFeature Maho::SceneComponent)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(${host} PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    if(ARGN)
        target_link_libraries(${host} PRIVATE Maho::AIFeature Maho::SceneFeature)
    else()
        target_compile_definitions(${host} PRIVATE MAHO_TEST_PERCEPTION_ECS_ONLY=1)
    endif()
    maho_link_plugins(${host} ECS ${ARGN})
    add_test(NAME ${name} COMMAND ${host} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${host}>")
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endfunction()

maho_perception_contract(MahoAIPerceptionECSTests Gameplay.AIPerception.ECSOnly)
maho_perception_contract(MahoAIPerceptionTests Gameplay.AIPerception AI SpatialAccel)
maho_perception_contract(MahoAIPerceptionReplacementTests Gameplay.AIPerception.Alternative
    AI SpatialAccel OVERRIDES AI=SegmentedAI)
