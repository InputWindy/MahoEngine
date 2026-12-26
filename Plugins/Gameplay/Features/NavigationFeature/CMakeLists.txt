# Copyright (c) 2026 Maho Engine contributors.
add_subdirectory(Backends/Navigation)
maho_add_gameplay_component(Navigation Maho::Math Maho::NavigationTypes)

add_library(MahoNavigationFeature STATIC EXCLUDE_FROM_ALL Private/NavigationFeature.cpp)
add_library(Maho::NavigationFeature ALIAS MahoNavigationFeature)
maho_configure_target(MahoNavigationFeature)
set_target_properties(MahoNavigationFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoNavigationFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoNavigationFeature
    PUBLIC Maho::GameplayFramework Maho::NavigationComponent Maho::Navigation
    PRIVATE Maho::SceneComponent)
