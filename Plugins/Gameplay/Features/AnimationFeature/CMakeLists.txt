# Copyright (c) 2026 Maho Engine contributors.
maho_add_gameplay_backend(Animation MahoAnimation Private Maho::Math Maho::SimulationClock Maho::Asset)

maho_add_gameplay_component(Animation Maho::AssetTypes)

# Independent read-only search, with a separate opt-in driver for Gameplay.
add_library(MahoMotionMatchingInterface INTERFACE)
add_library(Maho::MotionMatchingInterface ALIAS MahoMotionMatchingInterface)
target_include_directories(MahoMotionMatchingInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoMotionMatchingInterface INTERFACE Maho::Animation)

add_library(MahoMotionMatching STATIC EXCLUDE_FROM_ALL Private/MotionMatching.cpp)
add_library(Maho::MotionMatching ALIAS MahoMotionMatching)
maho_configure_target(MahoMotionMatching)
set_target_properties(MahoMotionMatching PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoMotionMatching PUBLIC Maho::MotionMatchingInterface)

add_library(MahoMotionPlayback STATIC EXCLUDE_FROM_ALL Private/MotionPlayback.cpp)
add_library(Maho::MotionPlayback ALIAS MahoMotionPlayback)
maho_configure_target(MahoMotionPlayback)
set_target_properties(MahoMotionPlayback PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoMotionPlayback PUBLIC Maho::MotionMatchingInterface Maho::AnimationFeature)

add_library(MahoAnimationFeature STATIC EXCLUDE_FROM_ALL Private/AnimationFeature.cpp)
add_library(Maho::AnimationFeature ALIAS MahoAnimationFeature)
maho_configure_target(MahoAnimationFeature)
set_target_properties(MahoAnimationFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoAnimationFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAnimationFeature PUBLIC Maho::GameplayFramework Maho::AnimationComponent Maho::Animation)

# Link-time solver selection, independent of gameplay attachment and rendering.
add_library(MahoIKTypes INTERFACE)
add_library(Maho::IKTypes ALIAS MahoIKTypes)
target_include_directories(MahoIKTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_link_libraries(MahoIKTypes INTERFACE Maho::Math)
maho_add_gameplay_component(IK Maho::AssetTypes Maho::IKTypes)

add_library(MahoIKInterface INTERFACE)
add_library(Maho::IKInterface ALIAS MahoIKInterface)
target_include_directories(MahoIKInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Backend")
target_link_libraries(MahoIKInterface INTERFACE Maho::Animation Maho::IKTypes)

add_library(MahoIK STATIC EXCLUDE_FROM_ALL Private/IK/IKSolver.cpp)
add_library(Maho::IK ALIAS MahoIK)
maho_configure_target(MahoIK)
set_target_properties(MahoIK PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoIK PUBLIC Maho::IKInterface)

add_library(MahoIKFeature STATIC EXCLUDE_FROM_ALL Private/IKFeature.cpp)
add_library(Maho::IKFeature ALIAS MahoIKFeature)
maho_configure_target(MahoIKFeature)
set_target_properties(MahoIKFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoIKFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoIKFeature PUBLIC Maho::IKInterface Maho::IKComponent Maho::AnimationFeature
    PRIVATE Maho::RenderComponent)

add_library(MahoIKGraphics INTERFACE)
add_library(Maho::IKGraphics ALIAS MahoIKGraphics)
target_include_directories(MahoIKGraphics INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/IKGraphics")
target_link_libraries(MahoIKGraphics INTERFACE Maho::IKFeature Maho::RenderFeature Maho::GPUDrivenTypes)
