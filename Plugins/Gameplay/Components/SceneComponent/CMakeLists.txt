# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoSceneComponent INTERFACE)
add_library(Maho::SceneComponent ALIAS MahoSceneComponent)
target_include_directories(MahoSceneComponent INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoSceneComponent INTERFACE Maho::EntityTypes Maho::Math)
target_compile_features(MahoSceneComponent INTERFACE cxx_std_20)
