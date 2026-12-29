# Exercise the shipped CLI, including its process boundary, without an AI service.
foreach(scenario IN ITEMS Graph Resume Failures Timeout Resources Review Agent)
    add_test(NAME AIScheduler.${scenario}
        COMMAND "${CMAKE_COMMAND}" "-DTOOL=$<TARGET_FILE:MahoAIScheduler>"
                "-DSCENARIO=${scenario}" -P "${CMAKE_CURRENT_SOURCE_DIR}/Verify.cmake")
    set_tests_properties(AIScheduler.${scenario} PROPERTIES TIMEOUT 45)
endforeach()
add_executable(MahoPoolExecutorTests PoolExecutorTest.cpp ../Private/PoolExecutor.cpp ../Private/Process.cpp)
target_include_directories(MahoPoolExecutorTests PRIVATE ../Private)
maho_configure_target(MahoPoolExecutorTests)
target_link_libraries(MahoPoolExecutorTests PRIVATE Maho::Runtime)
if(MSVC)
    target_compile_options(MahoPoolExecutorTests PRIVATE /utf-8)
endif()
find_package(Git QUIET)
if(Git_FOUND)
    add_test(NAME AIScheduler.PoolExecutor COMMAND MahoPoolExecutorTests "${CMAKE_CURRENT_BINARY_DIR}" "${GIT_EXECUTABLE}")
else()
    add_test(NAME AIScheduler.PoolExecutor COMMAND MahoPoolExecutorTests "${CMAKE_CURRENT_BINARY_DIR}")
endif()
set_tests_properties(AIScheduler.PoolExecutor PROPERTIES TIMEOUT 45)
if(Python3_Interpreter_FOUND)
    foreach(scenario IN ITEMS Planning Pool Skills SingleDispatch ChildPolicy GoalRun GoalWatch)
        add_test(NAME AIScheduler.${scenario} COMMAND "${Python3_EXECUTABLE}" -X utf8 -B
            "${CMAKE_CURRENT_SOURCE_DIR}/${scenario}.py" "$<TARGET_FILE:MahoAIScheduler>")
        set_tests_properties(AIScheduler.${scenario} PROPERTIES TIMEOUT 120)
    endforeach()
    add_test(NAME AIScheduler.Provider COMMAND "${Python3_EXECUTABLE}" -X utf8 -B "${CMAKE_CURRENT_SOURCE_DIR}/Provider.py")
    add_test(NAME AIScheduler.Goals COMMAND "${Python3_EXECUTABLE}" -X utf8 -B
        "${CMAKE_CURRENT_SOURCE_DIR}/Goals.py" "$<TARGET_FILE:MahoAIScheduler>")
    set_tests_properties(AIScheduler.Goals PROPERTIES TIMEOUT 120)
    add_test(NAME AIScheduler.Journey
        COMMAND "${Python3_EXECUTABLE}" -B -X utf8 -m unittest discover -s Journey -p "test_*.py" -t .
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../Pipelines/Recovery/Architecture")
    set_tests_properties(AIScheduler.Journey PROPERTIES TIMEOUT 240
        ENVIRONMENT "JOURNEY_SCHEDULER=$<TARGET_FILE:MahoAIScheduler>")
endif()
