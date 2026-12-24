option(USE_TESTS "Tests activated" ON)
option(DO_BENCHMARKS "Benchmarks activated" ON)
option(BUILD_EXAMPLES "Build example apps" ON)
option(KEEP_FRAME_POINTERS "Keep frame pointers in Release (perf call graphs)" OFF)
option(USE_TSC_CLOCK "core::Clock reads the TSC (x86-64, invariant TSC, kernel clocksource tsc)" ON)
option(USE_STATIC_ARP "net::Ipv4's default neighbour policy is the static table; OFF: learned on the wire" ON)
option(USE_TCP_LAST_FLOW_CACHE "Reuse the last TCP flow lookup on each receiver" OFF)
option(BUILD_DOCS "Generate API documentation with Doxygen (target: docs)" OFF)

# STRINGS offers choices in CMake GUIs. Validate command-line and preset values too.
function(aloe_feature_choice name default_value description)
    set(${name} "${default_value}" CACHE STRING "${description}")
    set(choices "${default_value}" ${ARGN})
    set_property(CACHE ${name} PROPERTY STRINGS ${choices})
    if (NOT "${${name}}" IN_LIST choices)
        list(JOIN choices ", " allowed)
        message(FATAL_ERROR "Invalid ${name}='${${name}}'. Choose one of ${allowed}.")
    endif ()
endfunction()

aloe_feature_choice(ASSUME_RSS_DEFAULT_ALGORITHM UNKNOWN
        "RSS algorithm to assume when a DPDK port reports DEFAULT" TOEPLITZ)
aloe_feature_choice(DEFAULT_ICMP_ERROR_POLICY FAIL_FAST
        "Default ICMP error handling for IPv4, TCP and the runtime" IGNORE)

# Build-wide flags the code reads, set for every target so that every
# translation unit sees the same choice.
if (USE_TSC_CLOCK)
    if (NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        message(FATAL_ERROR "USE_TSC_CLOCK reads the x86-64 time-stamp counter, and this target is "
                "${CMAKE_SYSTEM_PROCESSOR}; configure with -DUSE_TSC_CLOCK=OFF")
    endif ()
    add_compile_definitions(ALOE_USE_TSC_CLOCK)
endif ()

if (USE_STATIC_ARP)
    add_compile_definitions(ALOE_USE_STATIC_ARP)
endif ()
