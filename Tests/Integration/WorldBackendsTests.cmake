# Copyright (c) 2026 Maho Engine contributors.
add_executable(MahoWorldBackendsTests WorldBackendsTests.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(MahoWorldBackendsTests)
target_link_libraries(MahoWorldBackendsTests PRIVATE Maho::Runtime Maho::SceneFeature Maho::PhysicsFeature Maho::NavigationFeature Maho::AIFeature Maho::AnimationFeature)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(MahoWorldBackendsTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(MahoWorldBackendsTests ECS SpatialAccel Physics Navigation AI Animation)
add_test(NAME Gameplay.WorldBackends COMMAND MahoWorldBackendsTests
         WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoWorldBackendsTests>")
set_tests_properties(Gameplay.WorldBackends PROPERTIES TIMEOUT 60)
