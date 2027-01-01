# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeForwardCases Private/Cases.cpp
    "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeForwardCases)
target_link_libraries(ComputeForwardCases PRIVATE ComputeSnow Maho::Runtime Maho::ForwardRenderFeature)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeForwardCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeForwardCases Log Paths Config RHI ShaderCompiler RDG)
add_test(NAME Graphics.ComputeForward COMMAND ComputeForwardCases
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeForwardCases>")
set_tests_properties(Graphics.ComputeForward PROPERTIES TIMEOUT 120 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
