##############################################################################
# scripts/check-design-traces.py, tested over small trees it is given; the design page itself is not checked here
##############################################################################
find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_test(
        NAME ${FUNCTIONAL_TESTING_TARGET}.Design.CheckTraces
        COMMAND ${Python3_EXECUTABLE} -m unittest -v test_check_design_traces
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

set_tests_properties(${FUNCTIONAL_TESTING_TARGET}.Design.CheckTraces PROPERTIES
        LABELS "functional"
        ENVIRONMENT "ALOE_CHECK_SCRIPT=${CMAKE_SOURCE_DIR}/scripts/check-design-traces.py;PYTHONDONTWRITEBYTECODE=1"
)
