execute_process(COMMAND "${PROGRAM}" test-exit RESULT_VARIABLE code TIMEOUT 10)
if(NOT code STREQUAL "37")
    message(FATAL_ERROR "MahoMain returned 37 but the host reported ${code}")
endif()
