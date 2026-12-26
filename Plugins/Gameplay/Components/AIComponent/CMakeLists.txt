# Copyright (c) 2026 Maho Engine contributors.
# Only FAssetGuid is needed. The component does not acquire an Asset service.
add_library(MahoAIComponent INTERFACE)
add_library(Maho::AIComponent ALIAS MahoAIComponent)
target_include_directories(MahoAIComponent INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAIComponent INTERFACE Maho::Asset)
target_compile_features(MahoAIComponent INTERFACE cxx_std_20)
