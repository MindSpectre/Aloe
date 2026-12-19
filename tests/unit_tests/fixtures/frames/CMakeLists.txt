##############################################################################
# Test Frames: frame builders, the parser and the scripted peer
##############################################################################
add_unit_test(${UNIT_TESTING_TARGET}.Frames
        test_tcp_frames.cpp
        test_icmp_frames.cpp
)
target_link_libraries(${UNIT_TESTING_TARGET}.Frames
        PRIVATE
        Aloe::Fixtures::Frames
        ${TEST_LIBS}
)
##############################################################################
