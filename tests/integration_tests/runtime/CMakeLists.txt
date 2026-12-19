##############################################################################
# The runtime over the ring driver: the echo per queue with real mbufs and registered threads
##############################################################################
add_integration_test(${INTEGRATION_TESTING_TARGET}.Runtime.Ring
        test_runtime_ring.cpp
)
target_link_libraries(${INTEGRATION_TESTING_TARGET}.Runtime.Ring
        PRIVATE
        Aloe::Common::Runtime
        Aloe::Devices::Ethdev
        ${SHARED_TESTING_TARGET}.Device
        ${SHARED_TESTING_TARGET}.Ethdev
        ${SHARED_TESTING_TARGET}.Runtime
        ${SHARED_TESTING_TARGET}.Log
        ${TEST_LIBS}
)
##############################################################################

##############################################################################
# ICMP routed between TCP shards on the multi-queue fabric
##############################################################################
add_integration_test(${INTEGRATION_TESTING_TARGET}.Runtime.Icmp
        test_runtime_icmp.cpp
)
target_compile_definitions(${INTEGRATION_TESTING_TARGET}.Runtime.Icmp PRIVATE
        ALOE_EXPECTED_FAIL_FAST_ICMP=$<STREQUAL:${DEFAULT_ICMP_ERROR_POLICY},FAIL_FAST>
)
target_link_libraries(${INTEGRATION_TESTING_TARGET}.Runtime.Icmp
        PRIVATE
        Aloe::Common::Runtime
        Aloe::Common::Tcp
        Aloe::Common::Net
        Aloe::Fixtures::Fabric
        Aloe::Fixtures::Frames
        ${SHARED_TESTING_TARGET}.Net
        ${SHARED_TESTING_TARGET}.Tcp
        ${SHARED_TESTING_TARGET}.Log
        Threads::Threads
        ${TEST_LIBS}
)
##############################################################################
