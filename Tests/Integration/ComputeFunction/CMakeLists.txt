# Copyright (c) 2026 Maho Engine contributors.
if(TARGET ComputeCharge)
    add_executable(ComputeFunctionCases Cases.cpp)
    maho_configure_target(ComputeFunctionCases)
    target_link_libraries(ComputeFunctionCases PRIVATE ComputeCharge)
    add_test(NAME Compute.Function COMMAND ComputeFunctionCases)
endif()
if(TARGET ComputeFunctionBake AND TARGET ComputeFunctionQuery)
    add_executable(ComputeFunctionCookCases CookCases.cpp)
    maho_configure_target(ComputeFunctionCookCases)
    target_link_libraries(ComputeFunctionCookCases PRIVATE ComputeCharge Maho::ComputeBakeGraph)
    add_test(NAME Compute.FunctionCook COMMAND ComputeFunctionCookCases)
    add_test(NAME Compute.FunctionProcess COMMAND "${CMAKE_COMMAND}"
        "-DCOOK=$<TARGET_FILE:ComputeFunctionBake>" "-DQUERY=$<TARGET_FILE:ComputeFunctionQuery>"
        "-DROOT=${CMAKE_CURRENT_BINARY_DIR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/RoundTrip.cmake")
    set_tests_properties(Compute.FunctionProcess PROPERTIES TIMEOUT 90)
endif()
