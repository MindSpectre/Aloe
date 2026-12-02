# Runs scenario_capture on a script that fails and checks that it fails cleanly: exit code 1, nothing on standard
# output, and standard error matching MATCH, a regular expression (the failing line, or the exception's message).
#
#     cmake -DCAPTURE=<scenario_capture> -DSCRIPT=<script.pkt> -DMATCH=<regex> -P capture_fails_cleanly.cmake

execute_process(
        COMMAND ${CAPTURE} ${SCRIPT}
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
)
if (NOT result EQUAL 1)
    message(FATAL_ERROR "scenario_capture exited ${result}, expected 1; stderr: ${error}")
endif ()
if (NOT output STREQUAL "")
    message(FATAL_ERROR "scenario_capture printed on standard output after a failure: ${output}")
endif ()
if (NOT error MATCHES "${MATCH}")
    message(FATAL_ERROR "scenario_capture's error does not match '${MATCH}': ${error}")
endif ()
