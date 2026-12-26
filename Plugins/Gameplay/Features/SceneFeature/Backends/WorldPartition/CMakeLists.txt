# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoWorldPartitionInterface INTERFACE)
add_library(Maho::WorldPartition ALIAS MahoWorldPartitionInterface)
target_include_directories(MahoWorldPartitionInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoWorldPartitionInterface INTERFACE Maho::Core Maho::Math Maho::EntityTypes Maho::Asset)

maho_add_plugin(NAME MahoWorldPartition MODULE WorldPartition DEFAULT
                SOURCES
                    Private/DataLayerEvaluator.cpp
                    Private/SpatialHash.cpp
                    Private/StreamingStateMachine.cpp
                    Private/WorldPartitionService.cpp
                    Private/WorldPartitionModule.cpp
                PRIVATE_DEPS Maho::WorldPartition)
