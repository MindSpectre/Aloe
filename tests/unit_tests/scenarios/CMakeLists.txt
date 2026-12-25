##############################################################################
# The scenario scripts: one gtest per script and checksum mode, discovered under tests/scenarios at run time
##############################################################################
add_unit_test(${UNIT_TESTING_TARGET}.Scenarios
        scenario_main.cpp
)
target_compile_definitions(${UNIT_TESTING_TARGET}.Scenarios
        PRIVATE
        ALOE_SCENARIOS_DIR="${CMAKE_SOURCE_DIR}/tests/scenarios"
)
target_link_libraries(${UNIT_TESTING_TARGET}.Scenarios
        PRIVATE
        Aloe::Fixtures::Scenario
        Aloe::Fixtures::Fabric
        GTest::gtest
        GTest::gmock
)
##############################################################################

##############################################################################
# scenario_capture: one script's state after every line, as JSON, for the design page under docs/design
##############################################################################
add_executable(${UNIT_TESTING_TARGET}.ScenarioCapture
        scenario_capture.cpp
)

target_link_libraries(${UNIT_TESTING_TARGET}.ScenarioCapture
        PRIVATE
        Aloe::Fixtures::Scenario
        Aloe::Fixtures::Fabric
)

set_target_properties(${UNIT_TESTING_TARGET}.ScenarioCapture PROPERTIES OUTPUT_NAME scenario_capture)

set(CAPTURE_PASSIVE_OPEN ${CMAKE_SOURCE_DIR}/tests/scenarios/tcp/handshake/passive-open.pkt)

add_test(NAME ${UNIT_TESTING_TARGET}.ScenarioCapture.PassiveOpen
        COMMAND ${UNIT_TESTING_TARGET}.ScenarioCapture ${CAPTURE_PASSIVE_OPEN}
)

# The same script with the SYN-ACK, line 10, expecting `ack 2`: the capture must fail there and print nothing.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CAPTURE_PASSIVE_OPEN})
file(READ ${CAPTURE_PASSIVE_OPEN} CAPTURE_PASSIVE_OPEN_TEXT)
string(REPLACE "> S. 0:0(0) ack 1" "> S. 0:0(0) ack 2" CAPTURE_MISMATCH "${CAPTURE_PASSIVE_OPEN_TEXT}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/capture-mismatch.pkt "${CAPTURE_MISMATCH}")

add_test(NAME ${UNIT_TESTING_TARGET}.ScenarioCapture.FailsCleanlyOnAMismatch
        COMMAND ${CMAKE_COMMAND}
        -DCAPTURE=$<TARGET_FILE:${UNIT_TESTING_TARGET}.ScenarioCapture>
        -DSCRIPT=${CMAKE_CURRENT_BINARY_DIR}/capture-mismatch.pkt
        -DMATCH=:10:
        -P ${CMAKE_CURRENT_SOURCE_DIR}/capture_fails_cleanly.cmake
)

# The same script under a configuration the stack refuses: the harness throws, and the capture must still exit 1 with
# the message and print nothing.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/capture-throws.pkt "--tcp_receive_segments=100000\n${CAPTURE_PASSIVE_OPEN_TEXT}")

add_test(NAME ${UNIT_TESTING_TARGET}.ScenarioCapture.FailsCleanlyOnAThrow
        COMMAND ${CMAKE_COMMAND}
        -DCAPTURE=$<TARGET_FILE:${UNIT_TESTING_TARGET}.ScenarioCapture>
        -DSCRIPT=${CMAKE_CURRENT_BINARY_DIR}/capture-throws.pkt
        -DMATCH=receive_segments
        -P ${CMAKE_CURRENT_SOURCE_DIR}/capture_fails_cleanly.cmake
)

set_tests_properties(${UNIT_TESTING_TARGET}.ScenarioCapture.PassiveOpen
        ${UNIT_TESTING_TARGET}.ScenarioCapture.FailsCleanlyOnAMismatch
        ${UNIT_TESTING_TARGET}.ScenarioCapture.FailsCleanlyOnAThrow
        PROPERTIES LABELS "unit"
)

# Compare each successful scenario step against the same script with both ACK shortcuts disabled.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_executable(${UNIT_TESTING_TARGET}.AckReference scenario_main.cpp)
target_compile_definitions(${UNIT_TESTING_TARGET}.AckReference PRIVATE ALOE_SCENARIOS_DIR="${CMAKE_SOURCE_DIR}/tests/scenarios")
target_link_libraries(${UNIT_TESTING_TARGET}.AckReference PRIVATE Aloe::Fixtures::Scenario::AckReference GTest::gtest)
add_test(NAME ${UNIT_TESTING_TARGET}.AckEquivalence
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/compare_acks.py
        $<TARGET_FILE:${UNIT_TESTING_TARGET}.Scenarios> $<TARGET_FILE:${UNIT_TESTING_TARGET}.AckReference>)
set_tests_properties(${UNIT_TESTING_TARGET}.AckEquivalence PROPERTIES LABELS "unit")
