# Copyright (c) 2026 Maho Engine contributors.
if(MAHO_APPLICATION_DIR)
    maho_add_application(NAME OpenWorld SOURCES Source/Main.cpp IDENTIFIER org.maho.openworld)
elseif(BUILD_TESTING AND MAHO_TEST_EXTERNAL_PROVIDERS)
    add_executable(OpenWorld Source/Main.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
    maho_configure_target(OpenWorld)
    target_link_libraries(OpenWorld PRIVATE Maho::Runtime)
    if(MAHO_PLATFORM STREQUAL "MacOS")
        target_sources(OpenWorld PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
    endif()
else()
    # Configuring unrelated samples must not select the default graphics providers.
    return()
endif()

target_link_libraries(OpenWorld PRIVATE Maho::GameplayFramework Maho::RenderFramework)
maho_link_plugins(OpenWorld ECS Log Paths Config VFS Reflect Archive RHI ShaderCompiler RDG Material)

if(BUILD_TESTING AND NOT MAHO_MOBILE AND MAHO_TEST_EXTERNAL_PROVIDERS)
    add_test(NAME OpenWorld.Frameworks COMMAND OpenWorld WORKING_DIRECTORY "$<TARGET_FILE_DIR:OpenWorld>")
    set_tests_properties(OpenWorld.Frameworks PROPERTIES TIMEOUT 60 RESOURCE_LOCK GraphicsPC
        ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
    add_test(NAME OpenWorld.RejectUnknownArguments COMMAND OpenWorld --unknown
        WORKING_DIRECTORY "$<TARGET_FILE_DIR:OpenWorld>")
    set_tests_properties(OpenWorld.RejectUnknownArguments PROPERTIES TIMEOUT 10 WILL_FAIL TRUE)
endif()
