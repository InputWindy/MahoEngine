# Copyright (c) 2026 Maho Engine contributors.
add_subdirectory(Backends/Animation)
maho_add_gameplay_component(Animation Maho::AssetTypes)

add_library(MahoAnimationFeature STATIC EXCLUDE_FROM_ALL Private/AnimationFeature.cpp)
add_library(Maho::AnimationFeature ALIAS MahoAnimationFeature)
maho_configure_target(MahoAnimationFeature)
set_target_properties(MahoAnimationFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoAnimationFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAnimationFeature PUBLIC Maho::GameplayFramework Maho::AnimationComponent Maho::Animation)
