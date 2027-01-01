# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeInteractionCases Cases.cpp)
maho_configure_target(ComputeInteractionCases)
target_link_libraries(ComputeInteractionCases PRIVATE Maho::ComputeGraph Maho::ComputeParticles Maho::ComputeField)
if(BUILD_TESTING)
    add_test(NAME Compute.Interaction COMMAND ComputeInteractionCases)
endif()
