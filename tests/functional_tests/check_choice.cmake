# Exercise the feature selection without configuring a second copy of the stack.
file(MAKE_DIRECTORY "${WORK_DIR}/src")
file(WRITE "${WORK_DIR}/src/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.30.5)\n"
        "project(feature_options NONE)\n"
        "include(\"${FEATURES}\")\n")

function(check_choice expected)
    execute_process(
            COMMAND "${CMAKE_COMMAND}" -G Ninja -S "${WORK_DIR}/src" -B "${WORK_DIR}/build"
            -DUSE_TSC_CLOCK=OFF -U${OPTION} ${ARGN}
            RESULT_VARIABLE result
            OUTPUT_VARIABLE output
            ERROR_VARIABLE output
    )
    if (expected STREQUAL "REJECT")
        if (result EQUAL 0 OR NOT output MATCHES "${OPTION}")
            message(FATAL_ERROR "Expected a configuration error for ${ARGN}\n${output}")
        endif ()
    else ()
        file(STRINGS "${WORK_DIR}/build/CMakeCache.txt" selected REGEX "^${OPTION}:STRING=")
        if (NOT result EQUAL 0 OR NOT selected STREQUAL "${OPTION}:STRING=${expected}")
            message(FATAL_ERROR "Expected ${expected}, got '${selected}'\n${output}")
        endif ()
    endif ()
endfunction()

check_choice("${DEFAULT_VALUE}")
check_choice("${ALTERNATIVE}" "-D${OPTION}=${ALTERNATIVE}")
check_choice("${DEFAULT_VALUE}" "-D${OPTION}=${DEFAULT_VALUE}")
check_choice(REJECT "-D${OPTION}=ON")
check_choice(REJECT "-D${OPTION}=UNSUPPORTED")
