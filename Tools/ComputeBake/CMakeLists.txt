# Copyright (c) 2026 Maho Engine contributors.
if(TARGET Maho::AssetCompiler)
    add_library(ComputeBakeData STATIC Private/Data.cpp)
    add_library(Maho::ComputeBakeData ALIAS ComputeBakeData)
    maho_configure_target(ComputeBakeData)
    target_include_directories(ComputeBakeData PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/PublicData")
    target_link_libraries(ComputeBakeData PUBLIC Maho::Asset PRIVATE Maho::AssetCompiler)

    add_library(ComputeBakeGraph INTERFACE)
    add_library(Maho::ComputeBakeGraph ALIAS ComputeBakeGraph)
    target_include_directories(ComputeBakeGraph INTERFACE PublicGraph)
    target_link_libraries(ComputeBakeGraph INTERFACE Maho::ComputeGraph Maho::ComputeBakeData)

    add_library(ComputeBakeOffline STATIC Private/Bake.cpp)
    add_library(Maho::ComputeBakeOffline ALIAS ComputeBakeOffline)
    maho_configure_target(ComputeBakeOffline)
    target_include_directories(ComputeBakeOffline PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
    target_link_libraries(ComputeBakeOffline PUBLIC Maho::ComputeFieldBake Maho::ComputeBakeData)

    add_executable(MahoComputeBake Private/Main.cpp)
    maho_configure_target(MahoComputeBake)
    target_link_libraries(MahoComputeBake PRIVATE ComputeBakeOffline)
endif()
