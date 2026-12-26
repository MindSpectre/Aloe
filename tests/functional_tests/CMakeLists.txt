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

# Configure from the application's directory so it cannot inherit Aloe's directory
# settings. Reuse the packages already built for this preset, including in offline CI.
foreach (tsc IN ITEMS ON OFF)
    foreach (arp IN ITEMS ON OFF)
        set(name ${FUNCTIONAL_TESTING_TARGET}.Consumer.Tsc${tsc}.StaticArp${arp})
        set(build_dir "${CMAKE_CURRENT_BINARY_DIR}/consumer-${tsc}-${arp}")
        add_test(NAME ${name}
                COMMAND ${CMAKE_CTEST_COMMAND} --build-and-test "${CMAKE_CURRENT_SOURCE_DIR}/consumer" "${build_dir}"
                --build-generator "${CMAKE_GENERATOR}" --build-target consumer --build-noclean
                --build-options
                "-DALOE_SOURCE=${PROJECT_SOURCE_DIR}"
                "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                "-DCMAKE_PREFIX_PATH=${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}"
                -DUSE_TSC_CLOCK=${tsc} -DUSE_STATIC_ARP=${arp}
                --test-command "${build_dir}/consumer"
        )
        set_tests_properties(${name} PROPERTIES LABELS "functional" RESOURCE_LOCK consumer_build)
    endforeach ()
endforeach ()

add_subdirectory(bootstrap)

add_subdirectory(design)
add_subdirectory(dpdk)

add_subdirectory(hooks)

if (DO_BENCHMARKS)
    add_subdirectory(benchmarks)
endif ()

if (BUILD_EXAMPLES)
    add_subdirectory(examples)
endif ()
