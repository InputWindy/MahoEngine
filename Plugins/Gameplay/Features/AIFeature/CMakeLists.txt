# Copyright (c) 2026 Maho Engine contributors.
maho_add_gameplay_backend(AI MahoAI Private Maho::Math Maho::SimulationClock)

maho_add_gameplay_component(AI Maho::AssetTypes)

add_library(MahoAIFeature STATIC EXCLUDE_FROM_ALL Private/AIFeature.cpp)
add_library(Maho::AIFeature ALIAS MahoAIFeature)
maho_configure_target(MahoAIFeature)
set_target_properties(MahoAIFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoAIFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAIFeature PUBLIC Maho::GameplayFramework Maho::AIComponent Maho::AI)
