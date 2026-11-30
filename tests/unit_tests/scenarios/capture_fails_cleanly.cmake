# Runs scenario_capture on a script whose outbound line does not match and checks that it fails cleanly: exit code 1,
# nothing on standard output, and the failing line named on standard error.
#
#     cmake -DCAPTURE=<scenario_capture> -DSCRIPT=<script.pkt> -DLINE=<n> -P capture_fails_cleanly.cmake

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
if (NOT error MATCHES ":${LINE}: ")
    message(FATAL_ERROR "scenario_capture's error does not name line ${LINE}: ${error}")
endif ()
