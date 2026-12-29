cmake_minimum_required(VERSION 3.25)

# This script is the only worker, including for steps tagged "agent".
# External counters let the test distinguish an actual launch from a log message.
file(APPEND "${ROOT}/${ID}.calls" "x")
set(value "${ID}")
if(DEFINED SOURCE)
    file(READ "${SOURCE}" value)
endif()
if(DEFINED OTHER)
    string(APPEND value "+${OTHER}")
endif()

if(ID STREQUAL "fail")
    file(WRITE "${OUT}" "partial output from a failed attempt")
    message(FATAL_ERROR "Expected nonzero exit")
elseif(ID STREQUAL "empty")
    file(WRITE "${OUT}" "")
    return()
elseif(ID STREQUAL "flaky")
    file(SIZE "${ROOT}/${ID}.calls" count)
    if(count EQUAL 1)
        message(FATAL_ERROR "Expected transient failure")
    endif()
elseif(ID STREQUAL "slow")
    # The test driver holds this lock. No grandchild survives a timeout.
    file(LOCK "${ROOT}/busy.lock" TIMEOUT 6 RESULT_VARIABLE ignored)
    file(WRITE "${ROOT}/ran-to-end" "timeout was not enforced")
elseif(ID MATCHES "^(left|right|witness)$")
    # Never wait for a sibling. Record actual overlap with unrelated work
    # while a nonblocking lock catches simultaneous use of the shared device.
    if(NOT ID STREQUAL "witness")
        file(LOCK "${ROOT}/exclusive.lock" TIMEOUT 0 RESULT_VARIABLE lock_result)
        if(NOT lock_result STREQUAL "0")
            message(FATAL_ERROR "Two workers used the shared resource concurrently")
        endif()
    endif()
    file(WRITE "${ROOT}/${ID}.live" "x")
    if(EXISTS "${ROOT}/witness.live" AND
       (EXISTS "${ROOT}/left.live" OR EXISTS "${ROOT}/right.live"))
        file(WRITE "${ROOT}/${ID}.concurrent" "x")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 0.5)
    file(REMOVE "${ROOT}/${ID}.live")
endif()

file(WRITE "${OUT}" "${value}")
file(WRITE "${ROOT}/${ID}.observed" "${value}")
