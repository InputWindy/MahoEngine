# Copyright (c) 2026 Maho Engine contributors.
if(MAHO_TEST_EXTERNAL_PROVIDERS AND TARGET Maho::AssetCompiler)
    add_executable(MahoMaterialXAssetTests MaterialXAssetTests.cpp
        "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(MahoMaterialXAssetTests)
    target_link_libraries(MahoMaterialXAssetTests PRIVATE Maho::Runtime Maho::VFS Maho::SurfaceAsset Maho::AssetCompiler)
    target_compile_definitions(MahoMaterialXAssetTests PRIVATE MAHO_ASSET_MATERIALX=$<BOOL:${MAHO_ASSET_MATERIALX}>)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(MahoMaterialXAssetTests PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
    maho_link_plugins(MahoMaterialXAssetTests VFS Asset)
    add_test(NAME Integration.MaterialXAsset COMMAND MahoMaterialXAssetTests
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoMaterialXAssetTests>")
    set_tests_properties(Integration.MaterialXAsset PROPERTIES TIMEOUT 120)
endif()
