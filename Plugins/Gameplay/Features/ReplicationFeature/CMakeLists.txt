# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoReplicationTypes INTERFACE)
add_library(Maho::ReplicationTypes ALIAS MahoReplicationTypes)
target_include_directories(MahoReplicationTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_compile_features(MahoReplicationTypes INTERFACE cxx_std_20)
maho_add_gameplay_component(Replication Maho::ReplicationTypes)
maho_add_gameplay_backend(Replication MahoReplication Private/Replication Maho::ReplicationTypes)

# Ordered decisions and time histories also work without a world, socket or service.
add_library(MahoReplicationCommands STATIC EXCLUDE_FROM_ALL Private/Commands.cpp)
add_library(Maho::ReplicationCommands ALIAS MahoReplicationCommands)
maho_configure_target(MahoReplicationCommands)
set_target_properties(MahoReplicationCommands PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoReplicationCommands PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public/Commands")
target_link_libraries(MahoReplicationCommands PUBLIC Maho::ReplicationTypes)

add_library(MahoReplicationSchema STATIC EXCLUDE_FROM_ALL Private/ReplicationSchema.cpp)
add_library(Maho::ReplicationSchema ALIAS MahoReplicationSchema)
maho_configure_target(MahoReplicationSchema)
set_target_properties(MahoReplicationSchema PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoReplicationSchema PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoReplicationSchema PUBLIC Maho::GameplaySchema)

add_library(MahoReplicationModel STATIC EXCLUDE_FROM_ALL
    Private/ReplicationModel.cpp Private/ReplicaProjection.cpp Private/ReplicaInstall.cpp
    Private/ReplicaReferences.cpp Private/PredictionMovement.cpp Private/ReplicationEvents.cpp)
add_library(Maho::ReplicationModel ALIAS MahoReplicationModel)
maho_configure_target(MahoReplicationModel)
set_target_properties(MahoReplicationModel PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoReplicationModel PUBLIC Maho::ReplicationSchema Maho::Replication
    Maho::ReplicationComponent Maho::ReplicationCommands PRIVATE Maho::SimulationClock)

add_library(MahoReplicationFeature INTERFACE)
add_library(Maho::ReplicationFeature ALIAS MahoReplicationFeature)
target_include_directories(MahoReplicationFeature INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoReplicationFeature INTERFACE Maho::GameplayFramework Maho::Replication
    Maho::ReplicationModel)

# Only the message adapter imports Network. No socket is required for a replay or simulation.
add_library(MahoReplicationNetwork INTERFACE)
add_library(Maho::ReplicationNetwork ALIAS MahoReplicationNetwork)
target_include_directories(MahoReplicationNetwork INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Network")
target_link_libraries(MahoReplicationNetwork INTERFACE Maho::ReplicationFeature Maho::Network)

# Optional scene query adapter. SpatialAccel remains a host choice.
add_library(MahoReplicationSpatial INTERFACE)
add_library(Maho::ReplicationSpatial ALIAS MahoReplicationSpatial)
target_include_directories(MahoReplicationSpatial INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Spatial")
target_link_libraries(MahoReplicationSpatial INTERFACE Maho::ReplicationFeature Maho::SpatialAccel)
