# Copyright (c) 2026 Maho Engine contributors.
# Only FAssetGuid is needed. The component does not acquire an Asset service.
add_library(MahoAnimationComponent INTERFACE)
add_library(Maho::AnimationComponent ALIAS MahoAnimationComponent)
target_include_directories(MahoAnimationComponent INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAnimationComponent INTERFACE Maho::Asset)
target_compile_features(MahoAnimationComponent INTERFACE cxx_std_20)
