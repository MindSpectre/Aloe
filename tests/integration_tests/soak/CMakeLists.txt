set(soak_target ${INTEGRATION_TESTING_TARGET}.Soak)
add_integration_test(${soak_target}
        soak.hpp
        test_tcp_soak.cpp
        test_runtime_soak.cpp
        LABELS soak
        LINK_LIBS
        Aloe::Common::Runtime
        Aloe::Common::Tcp
        Aloe::Fixtures::Fabric
        ${SHARED_TESTING_TARGET}.Net
        ${SHARED_TESTING_TARGET}.Log
        Threads::Threads
        ${TEST_LIBS}
)
target_include_directories(${soak_target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(${soak_target} PROPERTIES TIMEOUT 120 ENVIRONMENT "ALOE_SOAK_SECONDS=0")

# The same workloads run for a fixed amount of work in every preset. Only the
# manual entries hold connections and reuse the same stacks for hours.
set(ALOE_SOAK_SECONDS 0 CACHE STRING "Seconds per manual TCP soak (0 disables registration)")
if (ALOE_SOAK_SECONDS STREQUAL "0")
    return()
endif ()
if (NOT ALOE_SOAK_SECONDS MATCHES "^[1-9][0-9]*$" OR ALOE_SOAK_SECONDS GREATER 2147483647)
    message(FATAL_ERROR "ALOE_SOAK_SECONDS must be an integer from 0 through 2147483647")
endif ()
math(EXPR soak_timeout "${ALOE_SOAK_SECONDS} + 120")

function(add_soak name filter)
    set(test ${MANUAL_TESTING_TARGET}.Soak.${name})
    add_test(NAME ${test} COMMAND ${soak_target} --gtest_filter=${filter} --gtest_fail_if_no_test_selected)
    set_tests_properties(${test} PROPERTIES
            LABELS "manual;soak-long"
            ENVIRONMENT "ALOE_SOAK_SECONDS=${ALOE_SOAK_SECONDS}"
            TIMEOUT ${soak_timeout}
    )
endfunction()

add_soak(Direct TcpSoak.DirectEcho)
add_soak(Churn TcpSoak.Churn)
add_soak(ChurnChecksums TcpSoak.ChurnChecksums)
add_soak(Runtime RuntimeSoak.ShardedEcho)
