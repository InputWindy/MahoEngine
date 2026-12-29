# Copyright (c) 2026 Maho Engine contributors.
maho_add_gameplay_backend(AI MahoAI Private Maho::Math Maho::SimulationClock)

maho_add_gameplay_component(AI Maho::AssetTypes)
maho_add_gameplay_component(AIPerception Maho::EntityTypes)

add_library(MahoAIFeature STATIC EXCLUDE_FROM_ALL Private/AIFeature.cpp)
add_library(Maho::AIFeature ALIAS MahoAIFeature)
maho_configure_target(MahoAIFeature)
set_target_properties(MahoAIFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoAIFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAIFeature PUBLIC Maho::GameplayFramework Maho::AIComponent Maho::AI)

# Optional ECS producer. Scene components are values, with no dependency on scene or AI services.
add_library(MahoAIPerceptionFeature STATIC EXCLUDE_FROM_ALL Private/AIPerceptionFeature.cpp)
add_library(Maho::AIPerceptionFeature ALIAS MahoAIPerceptionFeature)
maho_configure_target(MahoAIPerceptionFeature)
set_target_properties(MahoAIPerceptionFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoAIPerceptionFeature PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/Public")
target_link_libraries(MahoAIPerceptionFeature
    PUBLIC Maho::GameplayFramework Maho::AIComponent Maho::AIPerceptionComponent
    PRIVATE Maho::SceneComponent)
