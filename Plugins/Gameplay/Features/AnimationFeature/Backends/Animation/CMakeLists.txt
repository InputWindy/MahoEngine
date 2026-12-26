# Copyright (c) 2026 Maho Engine contributors.
# Only the value types from AssetFormat are needed. No Asset service or decoder is required.
add_library(MahoAnimationInterface INTERFACE)
add_library(Maho::Animation ALIAS MahoAnimationInterface)
target_include_directories(MahoAnimationInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAnimationInterface INTERFACE Maho::Core Maho::Math Maho::SimulationClock Maho::Asset)

maho_add_plugin(NAME MahoAnimation MODULE Animation DEFAULT
                SOURCES Private/AnimationModule.cpp
                PRIVATE_DEPS Maho::Animation)
