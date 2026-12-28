set(MACHINE ${BENCHMARKS}.Machine)
add_executable(${MACHINE} main.cpp ../tick_to_trade/machine_info.cpp)
target_include_directories(${MACHINE} PRIVATE ../tick_to_trade)
target_link_libraries(${MACHINE} PRIVATE benchmark::benchmark Threads::Threads)
target_compile_definitions(${MACHINE} PRIVATE
        ALOE_MACHINE_BUILD="${CMAKE_BUILD_TYPE}"
        ALOE_MACHINE_COMPILER="${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}"
)
set_target_properties(${MACHINE} PROPERTIES OUTPUT_NAME machine)
