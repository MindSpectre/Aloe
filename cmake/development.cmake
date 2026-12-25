# Settings for developers building Aloe itself. A parent project owns its
# compiler policy, developer tools and Git hooks.
include(cmake/utils.cmake)

option(USE_TESTS "Tests activated" ON)
option(DO_BENCHMARKS "Benchmarks activated" ON)
option(BUILD_EXAMPLES "Build example apps" ON)
option(KEEP_FRAME_POINTERS "Keep frame pointers in Release (perf call graphs)" OFF)
option(BUILD_DOCS "Generate API documentation with Doxygen (target: docs)" OFF)

# clang-tidy replays the compiler's command line through the clang front end, so
# it only runs when the compiler is clang. Under GCC it would reject GCC-only flags.
if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(CMAKE_CXX_CLANG_TIDY
            clang-tidy
            --header-filter=${CMAKE_SOURCE_DIR}/.*
            --warnings-as-errors=*
    )
endif ()

# ── Tool versions ────────────────────────────────────────────────────────────
query_tool_version(CLANG_VERSION clang++ --version)
query_tool_version(GCC_VERSION g++ --version)
query_tool_version(CMAKE_VER_STR cmake --version)
query_tool_version(NINJA_VERSION ninja --version)
query_tool_version(CCACHE_VERSION ccache --version)
query_tool_version(MOLD_VERSION mold --version)

# cmake/vcpkg-bootstrap.cmake (the toolchain file every preset points at) resolves
# the checkout and reports it here. Fall back to back-deriving the root for builds
# that aim CMAKE_TOOLCHAIN_FILE straight at vcpkg/scripts/buildsystems/vcpkg.cmake.
if (DEFINED ALOE_VCPKG_ROOT)
    set(_vcpkg_root "${ALOE_VCPKG_ROOT}")
else ()
    get_filename_component(_vcpkg_root "${CMAKE_TOOLCHAIN_FILE}" DIRECTORY)
    get_filename_component(_vcpkg_root "${_vcpkg_root}/../.." ABSOLUTE)
    set(ALOE_VCPKG_ORIGIN "CMAKE_TOOLCHAIN_FILE")
endif ()
vcpkg_commit_hash(VCPKG_COMMIT "${_vcpkg_root}")

PrintLineSeparator()
message("\tTOOLCHAIN")
message("Clang:    ${CLANG_VERSION}")
message("GCC:      ${GCC_VERSION}")
message("CMake:    ${CMAKE_VER_STR}")
message("Ninja:    ${NINJA_VERSION}")
message("ccache:   ${CCACHE_VERSION}")
message("mold:     ${MOLD_VERSION}")
PrintLineSeparator()

message("\tBUILD CONFIGURATION")
message("Build type:   ${CMAKE_BUILD_TYPE}")
message("C++ standard: ${CMAKE_CXX_STANDARD} (required: ${CMAKE_CXX_STANDARD_REQUIRED})")
message("CXX flags:    ${CMAKE_CXX_FLAGS}")
message("Linker flags: ${CMAKE_EXE_LINKER_FLAGS}")
message("Compiler:     ${CMAKE_CXX_COMPILER} (${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION})")
PrintLineSeparator()

message("\tVCPKG")
message("Toolchain: ${CMAKE_TOOLCHAIN_FILE}")
message("Root:      ${_vcpkg_root} (via ${ALOE_VCPKG_ORIGIN})")
message("Triplet:   ${VCPKG_TARGET_TRIPLET}")
message("Commit:    ${VCPKG_COMMIT}")
PrintLineSeparator()

message("\tGIT HOOKS")
include(cmake/git_hooks.cmake)
install_git_hooks("${CMAKE_SOURCE_DIR}")
PrintLineSeparator()

list(APPEND general_compile_options
        -Wall -Wextra -Wpedantic
        -Wconversion -Wshadow
        -Wdouble-promotion -Wnull-dereference
        -Wnon-virtual-dtor
        -Werror
        -fno-stack-protector
        -fvisibility=hidden
        -g
)

# The thread-safety analysis exists only in clang.
if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    list(APPEND general_compile_options -Wthread-safety)
endif ()

# Target compile options land after CMAKE_CXX_FLAGS on the command line, so a
# preset that merely adds -fno-omit-frame-pointer to the flags loses to this.
# The `release-perf` preset flips this option instead.
if (KEEP_FRAME_POINTERS)
    list(APPEND general_compile_options -fno-omit-frame-pointer)
else ()
    list(APPEND general_compile_options $<$<CONFIG:Release>:-fomit-frame-pointer>)
endif ()

add_compile_options(
        ${general_compile_options}
)

message("\tCOMPILE OPTIONS")
message("Compile options are ${general_compile_options}")
PrintLineSeparator()

include(cmake/tests.cmake)
