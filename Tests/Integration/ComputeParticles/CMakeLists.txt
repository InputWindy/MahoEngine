# Copyright (c) 2026 Maho Engine contributors.
add_executable(ComputeParticleCases Cases.cpp)
maho_configure_target(ComputeParticleCases)
target_link_libraries(ComputeParticleCases PRIVATE Maho::ComputeParticles Maho::ComputeGraph)
if(BUILD_TESTING)
    add_test(NAME ComputeParticleCases COMMAND ComputeParticleCases)
endif()
