# Test suite registration.
#
# Copyright 2026 Titan Virtual Corp.
# SPDX-License-Identifier: Apache-2.0

# ------------------------------------------------------------ support library

# The mock gateway is a real HTTP server on a real loopback port, so it needs
# the platform socket libraries. eventium_internal already carries those
# PUBLIC on Windows; linking it here propagates them.
add_library(eventium_test_support STATIC support/mock_gateway.c)
target_include_directories(eventium_test_support PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/support)
target_link_libraries(eventium_test_support PUBLIC eventium_internal)
target_compile_options(eventium_test_support PRIVATE
    ${EVENTIUM_C_WARNINGS} ${EVENTIUM_SANITIZE_FLAGS})

# ------------------------------------------------------------- discovery

# Globbed on purpose, and this is the one place where that is the right call:
# tests/docker/run-tests.sh discovers the same tests/test_*.c pattern, and a
# hand-kept list here would let a new test run in one path and be silently
# absent from the other. CONFIGURE_DEPENDS re-globs at build time, so adding a
# file does not require remembering to re-run cmake.
file(GLOB EVENTIUM_TEST_SOURCES CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/test_*.c")

# A glob that matches nothing produces an empty test suite, and an empty
# suite passes. That failure reads as green, which is worse than a build
# error, so it is one.
if(NOT EVENTIUM_TEST_SOURCES)
    message(FATAL_ERROR
        "No tests matched ${CMAKE_CURRENT_SOURCE_DIR}/test_*.c. Either the "
        "suite moved or the pattern is wrong -- an empty test suite must not "
        "be allowed to pass.")
endif()

list(SORT EVENTIUM_TEST_SOURCES)

foreach(source IN LISTS EVENTIUM_TEST_SOURCES)
    get_filename_component(name "${source}" NAME_WE)
    add_executable(${name} "${source}")
    target_link_libraries(${name} PRIVATE eventium_test_support)
    target_compile_options(${name} PRIVATE
        ${EVENTIUM_C_WARNINGS} ${EVENTIUM_SANITIZE_FLAGS})
    add_test(NAME ${name} COMMAND ${name})
    # The network tests talk to a loopback server; if one wedges, a hung test
    # must fail the run rather than hold the build open indefinitely.
    set_tests_properties(${name} PROPERTIES TIMEOUT 180)
endforeach()

list(LENGTH EVENTIUM_TEST_SOURCES EVENTIUM_TEST_COUNT)
message(STATUS "eventium: registered ${EVENTIUM_TEST_COUNT} test executables")
