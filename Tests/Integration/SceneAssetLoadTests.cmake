# Copyright (c) 2026 Maho Engine contributors.
if(MAHO_TEST_EXTERNAL_PROVIDERS)
    add_executable(MahoSceneAssetLoadTests SceneAssetLoadTests.cpp
        "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoSceneAssetLoadTests)
    target_link_libraries(MahoSceneAssetLoadTests PRIVATE Maho::Runtime Maho::Asset Maho::VFS Maho::SceneFeature)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoSceneAssetLoadTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoSceneAssetLoadTests VFS Asset)
    add_test(NAME Gameplay.SceneAssetLoad COMMAND MahoSceneAssetLoadTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoSceneAssetLoadTests>")
    set_tests_properties(Gameplay.SceneAssetLoad PROPERTIES TIMEOUT 60)
endif()
