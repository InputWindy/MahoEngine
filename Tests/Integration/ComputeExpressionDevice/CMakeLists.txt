# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeExpressionDeviceCases Cases.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeExpressionDeviceCases)
target_link_libraries(ComputeExpressionDeviceCases PRIVATE Maho::ComputeExpression Maho::ComputeRDG
    Maho::Runtime Maho::StreamingGPU Maho::RDG Maho::RHI Maho::ShaderCompiler)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeExpressionDeviceCases PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeExpressionDeviceCases RDG RHI ShaderCompiler Log Config Paths)
add_test(NAME Compute.ExpressionDevice COMMAND ComputeExpressionDeviceCases
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:ComputeExpressionDeviceCases>")
set_tests_properties(Compute.ExpressionDevice PROPERTIES TIMEOUT 90 RESOURCE_LOCK GraphicsPC
    ENVIRONMENT "VK_LAYER_VALIDATE_SYNC=1")
