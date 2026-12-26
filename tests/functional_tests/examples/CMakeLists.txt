find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_test(
        NAME ${FUNCTIONAL_TESTING_TARGET}.Examples.Clients
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_examples.py
        $<TARGET_FILE:Aloe.Examples.TickToOrder>
        $<TARGET_FILE:Aloe.Examples.HttpGet>
        $<TARGET_FILE:Aloe.Examples.ReconnectingClient>
        $<TARGET_FILE:Aloe.Examples.TcpEcho>
        $<TARGET_FILE:Aloe.Examples.TcpEchoTasks>
)
set_tests_properties(${FUNCTIONAL_TESTING_TARGET}.Examples.Clients PROPERTIES LABELS "functional" TIMEOUT 60)

add_functional_test(${FUNCTIONAL_TESTING_TARGET}.Examples.Echo
        test_echo_client.cpp
        LINK_LIBS Aloe::Common::Runtime Aloe::Fixtures::Fabric ${TEST_LIBS}
)
target_include_directories(${FUNCTIONAL_TESTING_TARGET}.Examples.Echo PRIVATE
        ${PROJECT_SOURCE_DIR}/examples/support
        ${PROJECT_SOURCE_DIR}/examples/tcp_echo_tasks
)
