set(SCENARIO ${FIXTURES}.Scenario)

##############################################################################
# The script language: the model, the parser and the notation
##############################################################################
add_library(${SCENARIO}.Script STATIC
        script/script.hpp
        script/parse_script.hpp
        script/parse_script.cpp
        script/notation.hpp
        script/notation.cpp
)
target_include_directories(${SCENARIO}.Script PUBLIC
        script/
)
target_link_libraries(${SCENARIO}.Script PUBLIC
        Aloe::Common::Core
        Aloe::Common::Wire
)
##############################################################################

##############################################################################
# The run side: the peer's numbers and the matcher
##############################################################################
add_library(${SCENARIO}.Run STATIC
        run/peer.hpp
        run/peer.cpp
        run/match.hpp
        run/match.cpp
        run/harness.hpp
        run/harness.cpp
        run/runner.hpp
        run/runner.cpp
        run/scenario_names.hpp
        run/scenario_names.cpp
)
target_include_directories(${SCENARIO}.Run PUBLIC
        run/
)
target_link_libraries(${SCENARIO}.Run PUBLIC
        ${SCENARIO}.Script
        Aloe::Fixtures::Frames
        Aloe::Fixtures::Fabric
        Aloe::Common::Tcp
        Aloe::Common::Net
        Aloe::Common::Loop
        Aloe::Common::Core
        Aloe::Common::Stream
        Aloe::Common::Wire
)
##############################################################################

##############################################################################
# Scenario exported library
##############################################################################
add_library(${SCENARIO}.Capture STATIC
        capture/capture.hpp
        capture/capture.cpp
)

target_include_directories(${SCENARIO}.Capture PUBLIC
        capture/
)

target_link_libraries(${SCENARIO}.Capture PUBLIC
        ${SCENARIO}.Run
        ${SCENARIO}.Script
        Aloe::Common::Core
        Aloe::Common::Wire
)

add_combined_library(${SCENARIO}
        DIRECTORIES
        export
        SOURCES
        export/aloe/scenario
        LIBRARIES
        ${SCENARIO}.Script
        ${SCENARIO}.Run
        ${SCENARIO}.Capture
)

add_library(Aloe::Fixtures::Scenario ALIAS ${SCENARIO})
##############################################################################

# Compile the runner and observer together so all TCP instantiations in the reference
# executable use the general ACK and queue-retirement paths. Never link both into one process.
if (PROJECT_IS_TOP_LEVEL AND USE_TESTS)
    get_target_property(SCENARIO_RUN_SOURCES ${SCENARIO}.Run SOURCES)
    add_library(${SCENARIO}.AckReference STATIC ${SCENARIO_RUN_SOURCES} capture/capture.cpp)
    target_compile_definitions(${SCENARIO}.AckReference PUBLIC ALOE_TEST_GENERAL_ACKS)
    target_include_directories(${SCENARIO}.AckReference PUBLIC export/ run/ capture/)
    get_target_property(SCENARIO_RUN_LIBRARIES ${SCENARIO}.Run INTERFACE_LINK_LIBRARIES)
    target_link_libraries(${SCENARIO}.AckReference PUBLIC ${SCENARIO_RUN_LIBRARIES})
    add_library(Aloe::Fixtures::Scenario::AckReference ALIAS ${SCENARIO}.AckReference)
endif ()
