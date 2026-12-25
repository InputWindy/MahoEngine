# Copyright (c) 2026 Maho Engine contributors.
function(check_invocation expected)
    execute_process(COMMAND "${APP}" ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE errors TIMEOUT 5)
    set(log "${output}${errors}")
    if(NOT "${result}" STREQUAL "${expected}" OR NOT log MATCHES "Gameplay is unavailable"
        OR log MATCHES "entities=|simTicks=|headless run:")
        message(FATAL_ERROR "Unexpected ClassicRTS result ${result} for [${ARGN}]\n${log}")
    endif()
endfunction()

check_invocation(0)
check_invocation(2 --ra2)
check_invocation(2 --classic-mode)
check_invocation(2 --headless-frames 15)
check_invocation(2 --ra2-map missing.map)
