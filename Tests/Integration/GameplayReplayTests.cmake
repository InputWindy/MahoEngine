# Copyright (c) 2026 Maho Engine contributors.
add_executable(MahoGameplayReplayTests GameplayReplayTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoGameplayReplayTests)
target_link_libraries(MahoGameplayReplayTests PRIVATE
    Maho::Runtime Maho::SceneFeature Maho::PhysicsFeature Maho::NavigationFeature
    Maho::AIFeature Maho::AnimationFeature Maho::Archive Maho::Reflect Maho::Log)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoGameplayReplayTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoGameplayReplayTests ECS SpatialAccel Physics Navigation AI Animation Log Reflect Archive)
add_test(NAME Gameplay.Replay COMMAND MahoGameplayReplayTests
         WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGameplayReplayTests>")
set_tests_properties(Gameplay.Replay PROPERTIES TIMEOUT 60)
