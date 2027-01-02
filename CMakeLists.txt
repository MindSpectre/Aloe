cmake_minimum_required(VERSION 3.30.5)

project("Aloe" LANGUAGES CXX VERSION 0.1.0)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Aloe uses no C++ modules. With the scan left on, CMake compiles every file in
# modules mode, which costs a scanning step per file and makes GCC 16 crash
# inside the stdexec headers.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include(cmake/features.cmake)
if (PROJECT_IS_TOP_LEVEL)
    include(cmake/development.cmake)
endif ()

include(cmake/combined_library.cmake)

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(stdexec CONFIG REQUIRED)
find_package(quill CONFIG REQUIRED)
include(cmake/dpdk.cmake)
message("Using DPDK ${ALOE_DPDK_VERSION}")

add_subdirectory(common)
add_subdirectory(devices)
add_subdirectory(fixtures)

if (NOT PROJECT_IS_TOP_LEVEL)
    return()
endif ()

##############################################################################
# TESTS
##############################################################################
if (USE_TESTS)
    message("Tests are enabled")
    enable_testing()
    find_package(GTest CONFIG REQUIRED)
    add_subdirectory(tests)
endif ()
##############################################################################
##############################################################################
# Benchmarks
##############################################################################
if (DO_BENCHMARKS)
    message("Benchmarks are enabled")
    find_package(benchmark CONFIG REQUIRED)
    add_subdirectory(benchmarks)
endif ()
##############################################################################

##############################################################################
# Examples
##############################################################################
if (BUILD_EXAMPLES)
    message("Examples are enabled")
    add_subdirectory(examples)
endif ()
##############################################################################
##############################################################################
# Documentation
##############################################################################
if (BUILD_DOCS)
    find_package(Doxygen REQUIRED)
    message("Documentation target enabled (doxygen ${DOXYGEN_VERSION})")
    add_custom_target(docs
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/build/docs
            COMMAND Doxygen::doxygen ${CMAKE_SOURCE_DIR}/docs/doxygen/Doxyfile
            COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
                    ${CMAKE_SOURCE_DIR}/docs/benchmarks/results
                    ${CMAKE_SOURCE_DIR}/build/docs/html/results
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            COMMENT "Generating API documentation with Doxygen"
            VERBATIM
    )
endif ()
##############################################################################

PrintLineSeparator()
