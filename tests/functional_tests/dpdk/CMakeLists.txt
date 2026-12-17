##############################################################################
# The guards in cmake/dpdk.cmake, exercised with made-up pkg-config data
##############################################################################
add_test(
        NAME ${FUNCTIONAL_TESTING_TARGET}.Dpdk.target_guards
        COMMAND ${CMAKE_COMMAND}
        -DDPDK_MODULE=${CMAKE_SOURCE_DIR}/cmake/dpdk.cmake
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/target_guards
        -P ${CMAKE_CURRENT_SOURCE_DIR}/dpdk_target_guards.cmake
)
set_tests_properties(${FUNCTIONAL_TESTING_TARGET}.Dpdk.target_guards PROPERTIES LABELS "functional")
##############################################################################

add_test(
        NAME ${FUNCTIONAL_TESTING_TARGET}.Dpdk.rss_default_algorithm
        COMMAND ${CMAKE_COMMAND}
        -DFEATURES=${CMAKE_SOURCE_DIR}/cmake/features.cmake
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/rss_default_algorithm
        -P ${CMAKE_CURRENT_SOURCE_DIR}/rss_default_algorithm.cmake
)
set_tests_properties(${FUNCTIONAL_TESTING_TARGET}.Dpdk.rss_default_algorithm PROPERTIES LABELS "functional")
