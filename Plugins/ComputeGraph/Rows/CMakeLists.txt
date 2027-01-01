# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeRows STATIC Private/Rows.cpp)
add_library(Maho::ComputeRows ALIAS ComputeRows)
maho_configure_target(ComputeRows)
target_include_directories(ComputeRows PUBLIC Public)
target_link_libraries(ComputeRows PUBLIC Maho::ComputeExpression)
