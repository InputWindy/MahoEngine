# Copyright (c) 2026 Maho Engine contributors.
maho_add_gameplay_backend(Script MahoScriptLua54 Private Maho::GameplayValues)

maho_add_gameplay_component(Script Maho::AssetTypes)

add_library(MahoScriptFeature STATIC EXCLUDE_FROM_ALL "${CMAKE_CURRENT_LIST_DIR}/Private/ScriptFeature.cpp")
add_library(Maho::ScriptFeature ALIAS MahoScriptFeature)
maho_configure_target(MahoScriptFeature)
set_target_properties(MahoScriptFeature PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(MahoScriptFeature PUBLIC "${CMAKE_CURRENT_LIST_DIR}/Public")
target_link_libraries(MahoScriptFeature PUBLIC Maho::GameplayFramework Maho::ScriptComponent Maho::Script)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Private/Gameplay.lua")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/Private/Gameplay.lua" GAMEPLAY_API)
configure_file(Private/GameplayBootstrap.h.in GameplayBootstrap.h @ONLY)
target_include_directories(MahoScriptFeature PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(MahoScriptFeature PUBLIC Maho::GameplaySchema PRIVATE Maho::ReplicationModel)
target_sources(MahoScriptFeature PRIVATE Private/GameplayScripts.cpp Private/GameplayReplication.cpp Private/GameplayAccess.cpp)
include(GameplayBindings.cmake)
include(GameplayRoles.cmake)

add_library(MahoGameplayScriptUI STATIC EXCLUDE_FROM_ALL Private/GameplayUI.cpp)
add_library(Maho::GameplayScriptUI ALIAS MahoGameplayScriptUI)
maho_configure_target(MahoGameplayScriptUI)
set_target_properties(MahoGameplayScriptUI PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(MahoGameplayScriptUI PUBLIC Maho::ScriptFeature Maho::UI)
