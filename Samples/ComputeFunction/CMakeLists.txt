# Copyright (c) 2026 Maho Engine contributors.
add_library(ComputeCharge STATIC Private/Charge.cpp Private/Checkpoint.cpp)
maho_configure_target(ComputeCharge)
target_include_directories(ComputeCharge PUBLIC Public)
target_link_libraries(ComputeCharge PUBLIC Maho::ComputeRows Maho::ComputeGraph Maho::Asset)

if(BUILD_TESTING AND NOT MAHO_TEST_EXTERNAL_PROVIDERS AND NOT TARGET Maho::ComputeBakeGraph)
    return()
endif()

add_executable(ComputeFunctionQuery Private/Query.cpp "${MAHO_ROOT}/Engine/Runtime/Private/EntryPoint.cpp")
maho_configure_target(ComputeFunctionQuery)
target_link_libraries(ComputeFunctionQuery PRIVATE ComputeCharge Maho::ComputeAsset Maho::Runtime Maho::VFS)
if(MAHO_PLATFORM STREQUAL "MacOS")
    target_sources(ComputeFunctionQuery PRIVATE "${MAHO_ROOT}/Engine/Runtime/Private/MacOS/MacOSEntryPoint.cpp")
endif()
maho_link_plugins(ComputeFunctionQuery Asset VFS)

if(TARGET Maho::ComputeBakeGraph)
    add_executable(ComputeFunctionBake Private/Bake.cpp)
    maho_configure_target(ComputeFunctionBake)
    target_link_libraries(ComputeFunctionBake PRIVATE ComputeCharge Maho::ComputeBakeGraph)
endif()
