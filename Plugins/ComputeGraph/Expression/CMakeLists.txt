# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeExpression STATIC Private/Expression.cpp Private/Evaluation.cpp)
add_library(Maho::ComputeExpression ALIAS ComputeExpression)
maho_configure_target(ComputeExpression)
target_include_directories(ComputeExpression PUBLIC Public)
target_link_libraries(ComputeExpression PUBLIC Maho::ComputeTypes)

add_library(ComputeBinding STATIC Private/BoundFunction.cpp)
add_library(Maho::ComputeBinding ALIAS ComputeBinding)
maho_configure_target(ComputeBinding)
target_link_libraries(ComputeBinding PUBLIC Maho::ComputeExpression Maho::ComputeGraph)
