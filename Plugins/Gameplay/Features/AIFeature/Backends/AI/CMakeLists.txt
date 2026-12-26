# Copyright (c) 2026 Maho Engine contributors.
# Interface contract for the parallel AI decision / perception mechanism (`AI` logical module).
add_library(MahoAIInterface INTERFACE)
add_library(Maho::AI ALIAS MahoAIInterface)
target_include_directories(MahoAIInterface INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAIInterface INTERFACE Maho::Core Maho::Math Maho::SimulationClock)

maho_add_plugin(NAME MahoAI MODULE AI DEFAULT
                SOURCES Private/AIModule.cpp
                PRIVATE_DEPS Maho::AI)
