add_executable(${EXAMPLES}.HttpGet http_get.cpp http_options.hpp)
target_include_directories(${EXAMPLES}.HttpGet PRIVATE . ../support)
target_link_libraries(${EXAMPLES}.HttpGet PRIVATE Aloe::Common::Runtime Aloe::Fixtures::Fabric Aloe::Devices::Ethdev)
