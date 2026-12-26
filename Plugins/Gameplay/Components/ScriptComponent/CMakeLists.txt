# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoScriptComponent INTERFACE)
add_library(Maho::ScriptComponent ALIAS MahoScriptComponent)
target_include_directories(MahoScriptComponent INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoScriptComponent INTERFACE Maho::Asset)
target_compile_features(MahoScriptComponent INTERFACE cxx_std_20)
