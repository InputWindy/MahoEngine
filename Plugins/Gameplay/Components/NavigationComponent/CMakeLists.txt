# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoNavigationComponent INTERFACE)
add_library(Maho::NavigationComponent ALIAS MahoNavigationComponent)
target_include_directories(MahoNavigationComponent INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoNavigationComponent INTERFACE Maho::Navigation)
target_compile_features(MahoNavigationComponent INTERFACE cxx_std_20)
