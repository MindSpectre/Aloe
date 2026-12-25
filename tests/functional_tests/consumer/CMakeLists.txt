cmake_minimum_required(VERSION 3.30.5)
project(Consumer LANGUAGES CXX)

# A parent project's own switches must not pull in Aloe's development targets.
set(USE_TESTS ON)
set(DO_BENCHMARKS ON)
set(BUILD_EXAMPLES ON)
add_subdirectory("${ALOE_SOURCE}" aloe EXCLUDE_FROM_ALL)
if (TARGET Aloe.Examples.Hello OR TARGET Aloe.Benchmarks.TickToTrade OR TARGET Aloe::Fixtures::Scenario::AckReference)
    message(FATAL_ERROR "Aloe added development targets to the application")
endif ()

add_executable(consumer main.cpp)
set_property(TARGET consumer PROPERTY CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(consumer PRIVATE Aloe::Common::Runtime)
target_compile_definitions(consumer PRIVATE
        EXPECT_TSC=$<BOOL:${USE_TSC_CLOCK}>
        EXPECT_STATIC_ARP=$<BOOL:${USE_STATIC_ARP}>
)
