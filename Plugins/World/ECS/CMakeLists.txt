# Copyright (c) 2026 Maho Engine contributors.
add_library(MahoECSInterface INTERFACE)
add_library(Maho::ECS ALIAS MahoECSInterface)
target_include_directories(MahoECSInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoECSInterface INTERFACE Maho::Core Maho::Runtime Maho::WorldTypes)

maho_add_plugin(NAME MahoECS MODULE ECS DEFAULT
                SOURCES
                    Private/ArchetypeStorage.cpp
                    Private/ECSModule.cpp
                PRIVATE_DEPS Maho::ECS)
