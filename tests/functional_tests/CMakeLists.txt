function(add_feature_choice_test name option default_value alternative)
    add_test(
            NAME ${FUNCTIONAL_TESTING_TARGET}.${name}
            COMMAND ${CMAKE_COMMAND}
            -DFEATURES=${CMAKE_SOURCE_DIR}/cmake/features.cmake
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/${option}
            -DOPTION=${option} -DDEFAULT_VALUE=${default_value} -DALTERNATIVE=${alternative}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_choice.cmake
    )
    set_tests_properties(${FUNCTIONAL_TESTING_TARGET}.${name} PROPERTIES LABELS "functional")
endfunction()

add_feature_choice_test(Dpdk.rss_default_algorithm ASSUME_RSS_DEFAULT_ALGORITHM UNKNOWN TOEPLITZ)
add_feature_choice_test(Net.default_icmp_error_policy DEFAULT_ICMP_ERROR_POLICY FAIL_FAST IGNORE)

add_subdirectory(bootstrap)

add_subdirectory(design)
add_subdirectory(dpdk)

add_subdirectory(hooks)

if (DO_BENCHMARKS)
    add_subdirectory(benchmarks)
endif ()
