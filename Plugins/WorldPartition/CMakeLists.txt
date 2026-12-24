# Adapted from Maho2 (73e19235), copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
add_library(MahoWorldPartitionInterface INTERFACE)
add_library(Maho::WorldPartition ALIAS MahoWorldPartitionInterface)
target_include_directories(MahoWorldPartitionInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoWorldPartitionInterface INTERFACE Maho::Core Maho::Math)

maho_add_plugin(NAME MahoWorldPartition MODULE WorldPartition DEFAULT
                SOURCES
                    Private/DataLayerEvaluator.cpp
                    Private/SpatialHash.cpp
                    Private/SpatialLeaseManager.cpp
                    Private/StreamingStateMachine.cpp
                    Private/WorldOriginTracker.cpp
                    Private/WorldPartitionService.cpp
                    Private/WorldPartitionModule.cpp
                PRIVATE_DEPS Maho::WorldPartition)
