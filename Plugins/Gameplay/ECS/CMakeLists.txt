# Copyright (c) 2026 Maho Engine contributors.
# Components need entity values only. No registry, scheduler, or world dependency.
add_library(MahoEntityTypes INTERFACE)
add_library(Maho::EntityTypes ALIAS MahoEntityTypes)
target_include_directories(MahoEntityTypes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public/Types")
target_compile_features(MahoEntityTypes INTERFACE cxx_std_20)

add_library(MahoECSInterface INTERFACE)
add_library(Maho::ECS ALIAS MahoECSInterface)
target_include_directories(MahoECSInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoECSInterface INTERFACE Maho::Core Maho::Runtime Maho::EntityTypes)

maho_add_plugin(NAME MahoECS MODULE ECS DEFAULT
                SOURCES Private/ArchetypeStorage.cpp Private/ECSModule.cpp
                PRIVATE_DEPS Maho::ECS)
