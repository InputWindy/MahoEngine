# Copyright (c) 2026 Maho Engine contributors.
# Explicit opt-in. No concrete backend, world feature or Lua dependency.
add_library(MahoGameplayScriptBindings STATIC EXCLUDE_FROM_ALL
    "${CMAKE_CURRENT_LIST_DIR}/Private/GameplayBindings.cpp")
add_library(Maho::GameplayScriptBindings ALIAS MahoGameplayScriptBindings)
maho_configure_target(MahoGameplayScriptBindings)
set_target_properties(MahoGameplayScriptBindings PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoGameplayScriptBindings PUBLIC "${CMAKE_CURRENT_LIST_DIR}/Public")
target_link_libraries(MahoGameplayScriptBindings
    PUBLIC Maho::ScriptFeature Maho::RenderComponent
    PRIVATE Maho::SceneComponent Maho::PhysicsComponent Maho::Physics Maho::NavigationComponent
        Maho::AIComponent Maho::AnimationComponent Maho::AudioComponent Maho::UIComponent)
