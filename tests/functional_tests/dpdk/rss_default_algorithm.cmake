# Exercise the feature selection without configuring a second copy of the stack.
file(MAKE_DIRECTORY "${WORK_DIR}/src")
file(WRITE "${WORK_DIR}/src/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.30.5)\n"
        "project(rss_options NONE)\n"
        "include(\"${FEATURES}\")\n")

function(check_algorithm expected)
    execute_process(
            COMMAND "${CMAKE_COMMAND}" -G Ninja -S "${WORK_DIR}/src" -B "${WORK_DIR}/build"
            -DUSE_TSC_CLOCK=OFF -UASSUME_RSS_DEFAULT_ALGORITHM ${ARGN}
            RESULT_VARIABLE result
            OUTPUT_VARIABLE output
            ERROR_VARIABLE output
    )
    if (expected STREQUAL "REJECT")
        if (result EQUAL 0 OR NOT output MATCHES "ASSUME_RSS_DEFAULT_ALGORITHM")
            message(FATAL_ERROR "Expected a configuration error for ${ARGN}\n${output}")
        endif ()
    else ()
        file(STRINGS "${WORK_DIR}/build/CMakeCache.txt" selected REGEX "^ASSUME_RSS_DEFAULT_ALGORITHM:STRING=")
        if (NOT result EQUAL 0 OR NOT selected STREQUAL "ASSUME_RSS_DEFAULT_ALGORITHM:STRING=${expected}")
            message(FATAL_ERROR "Expected ${expected}, got '${selected}'\n${output}")
        endif ()
    endif ()
endfunction()

check_algorithm(UNKNOWN)
check_algorithm(TOEPLITZ -DASSUME_RSS_DEFAULT_ALGORITHM=TOEPLITZ)
check_algorithm(UNKNOWN -DASSUME_RSS_DEFAULT_ALGORITHM=UNKNOWN)
check_algorithm(REJECT -DASSUME_RSS_DEFAULT_ALGORITHM=ON)
check_algorithm(REJECT -DASSUME_RSS_DEFAULT_ALGORITHM=UNSUPPORTED)
