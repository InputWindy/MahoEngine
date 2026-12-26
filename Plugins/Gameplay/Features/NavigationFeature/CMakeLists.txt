# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoNavigationTypes INTERFACE)
add_library(Maho::NavigationTypes ALIAS MahoNavigationTypes)
target_include_directories(MahoNavigationTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_compile_features(MahoNavigationTypes INTERFACE cxx_std_20)

maho_add_gameplay_backend(Navigation MahoNavigation Private Maho::Math Maho::NavigationTypes)

maho_add_gameplay_component(Navigation Maho::Math Maho::NavigationTypes)

add_library(MahoNavigationFeature STATIC EXCLUDE_FROM_ALL Private/NavigationFeature.cpp)
add_library(Maho::NavigationFeature ALIAS MahoNavigationFeature)
maho_configure_target(MahoNavigationFeature)
set_target_properties(MahoNavigationFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoNavigationFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoNavigationFeature
    PUBLIC Maho::GameplayFramework Maho::NavigationComponent Maho::Navigation
    PRIVATE Maho::SceneComponent)
