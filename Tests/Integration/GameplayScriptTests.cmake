# Copyright (c) 2026 Maho Engine contributors.
add_executable(MahoGameplayScriptTests GameplayScriptTests.cpp GameplaySchemaTests.cpp GameplayLuaContracts.cpp
    GameplayBindingsTests.cpp GameplayUITests.cpp GameplayScriptReplayTests.cpp
    "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoGameplayScriptTests)
target_link_libraries(MahoGameplayScriptTests PRIVATE Maho::Runtime Maho::GameplayScriptBindings
    Maho::GameplayScriptUI Maho::SceneFeature Maho::PhysicsFeature Maho::RenderFeature Maho::UIFeature
    Maho::NavigationComponent Maho::AIComponent Maho::AnimationComponent Maho::AudioComponent
    Maho::Archive Maho::Reflect)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoGameplayScriptTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoGameplayScriptTests ECS Script UI Physics RenderScene SpatialAccel Log VFS Reflect Archive)
add_test(NAME Gameplay.Scripts COMMAND MahoGameplayScriptTests
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameplayScriptTests>")
set_tests_properties(Gameplay.Scripts PROPERTIES TIMEOUT 120)
