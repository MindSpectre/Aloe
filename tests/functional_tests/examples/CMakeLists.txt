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
