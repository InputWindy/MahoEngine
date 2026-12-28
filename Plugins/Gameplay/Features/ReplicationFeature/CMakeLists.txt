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

add_library(MahoReplicationFeature INTERFACE)
add_library(Maho::ReplicationFeature ALIAS MahoReplicationFeature)
target_include_directories(MahoReplicationFeature INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoReplicationFeature INTERFACE Maho::GameplayFramework Maho::Replication
    Maho::ReplicationCommands Maho::ReplicationComponent)

# Only the message adapter imports Network. No socket is required for a replay or simulation.
add_library(MahoReplicationNetwork INTERFACE)
add_library(Maho::ReplicationNetwork ALIAS MahoReplicationNetwork)
target_include_directories(MahoReplicationNetwork INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Network")
target_link_libraries(MahoReplicationNetwork INTERFACE Maho::ReplicationFeature Maho::Network)
