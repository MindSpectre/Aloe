add_executable(${EXAMPLES}.ReconnectingClient reconnecting_client.cpp)
target_include_directories(${EXAMPLES}.ReconnectingClient PRIVATE ../support)
target_link_libraries(${EXAMPLES}.ReconnectingClient PRIVATE Aloe::Common::Runtime Aloe::Fixtures::Fabric)
