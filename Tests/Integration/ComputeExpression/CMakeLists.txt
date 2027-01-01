# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeExpressionCases Cases.cpp)
maho_configure_target(ComputeExpressionCases)
target_link_libraries(ComputeExpressionCases PRIVATE Maho::ComputeBinding)
add_test(NAME Compute.Expression COMMAND ComputeExpressionCases)
set_tests_properties(Compute.Expression PROPERTIES TIMEOUT 30)
