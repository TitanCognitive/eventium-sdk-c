# Copyright 2026 Titan Virtual Corp.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.16)

project(eventium
        VERSION 0.1.6
        DESCRIPTION "Official Eventium C SDK"
        HOMEPAGE_URL "https://developer.eventium.ai/sdks/"
        LANGUAGES C)

# The version lives in TWO places -- `project(... VERSION)` above and
# EVENTIUM_VERSION_STRING in the public header -- and until 2026-12-11 nothing
# held them together. They do not merely risk drifting: both sat at 0.1.0 while
# the published artifact was at 0.1.5, so the library reported a version it was
# not, in its own User-Agent, and no build or test noticed.
#
# Asserted at CONFIGURE time rather than in a test, because the test harnesses
# compile the sources directly and never see PROJECT_VERSION -- a test could
# not read it. A FATAL_ERROR here fails every build, including a consumer's.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/include/eventium/eventium.h"
     EVENTIUM_HEADER_TEXT)
string(REGEX MATCH "#define EVENTIUM_VERSION_STRING \"([0-9]+\\.[0-9]+\\.[0-9]+)\""
       EVENTIUM_HEADER_VERSION_MATCH "${EVENTIUM_HEADER_TEXT}")
# An empty match would compare "" against "" and pass, so the extraction is
# checked before the comparison it feeds. A guard whose input went missing
# reports a clean result, which is the failure this file is already about.
if(NOT CMAKE_MATCH_1)
    message(FATAL_ERROR
        "Could not read EVENTIUM_VERSION_STRING out of include/eventium/eventium.h. "
        "The version agreement check cannot run, and an unrunnable check must not "
        "pass silently.")
endif()
if(NOT CMAKE_MATCH_1 STREQUAL PROJECT_VERSION)
    message(FATAL_ERROR
        "Version mismatch: project(VERSION ${PROJECT_VERSION}) but the public "
        "header declares EVENTIUM_VERSION_STRING \"${CMAKE_MATCH_1}\". The header's "
        "value is what the library reports and sends in its User-Agent, and the "
        "project version is what names the shared object -- so a mismatch ships a "
        "library that misreports itself. Update both, including "
        "EVENTIUM_VERSION_MAJOR/MINOR/PATCH.")
endif()
unset(EVENTIUM_HEADER_TEXT)

include(GNUInstallDirs)
include(CMakeDependentOption)

# ---------------------------------------------------------------- options

# Tests and examples default ON only when this is the top-level project, so
# add_subdirectory() in someone else's build does not drag them in.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(EVENTIUM_IS_TOP_LEVEL ON)
else()
    set(EVENTIUM_IS_TOP_LEVEL OFF)
endif()

option(EVENTIUM_BUILD_TESTS "Build the test suite" ${EVENTIUM_IS_TOP_LEVEL})
option(EVENTIUM_BUILD_EXAMPLES "Build the examples" ${EVENTIUM_IS_TOP_LEVEL})
option(EVENTIUM_WERROR "Treat warnings as errors" ${EVENTIUM_IS_TOP_LEVEL})
set(EVENTIUM_SANITIZE "" CACHE STRING
    "Sanitizers to build with, e.g. address,undefined (GCC/Clang only)")

# -------------------------------------------------------------- toolchain

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# Extensions off so the published header is checked against ISO C11 rather
# than against whatever a given compiler also happens to accept.
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

# ---------------------------------------------------------------- sources

set(EVENTIUM_SOURCES
    src/util.c
    src/json.c
    src/error.c
    src/config.c
    src/client.c
    src/stream.c
    src/operations.c
    src/generated/contract.c)

set(EVENTIUM_PUBLIC_HEADERS include/eventium/eventium.h)

# src/generated/contract.c is COMMITTED on purpose: building this SDK must not
# require Python, and the embedded contract must be the pinned one rather than
# whatever a build host happens to fetch. This target regenerates it when the
# pin changes, and the `contract` job in .gitea/workflows/sdk-c.yml regenerates
# it and fails if the result differs from what is committed.
#
# The target is offered only when the authoritative snapshot is actually
# reachable. It lives beside this SDK in the monorepo and is absent from a
# release tarball of sdk/c alone, where there is nothing to regenerate FROM --
# and a target that cannot work is worse than no target, because it looks like
# a supported path until someone runs it.
set(EVENTIUM_CONTRACT_SNAPSHOT "${CMAKE_CURRENT_SOURCE_DIR}/../contract/openapi.json")
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND AND EXISTS "${EVENTIUM_CONTRACT_SNAPSHOT}")
    add_custom_target(eventium-regenerate-contract
        COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate_contract.py"
                --contract "${EVENTIUM_CONTRACT_SNAPSHOT}"
                --output "${CMAKE_CURRENT_SOURCE_DIR}/src/generated/contract.c"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Regenerating src/generated/contract.c from the pinned contract")
endif()

# ------------------------------------------------------------- warnings

# Collected once and applied to every target, so a test cannot be built under
# laxer flags than the library it exercises.
set(EVENTIUM_C_WARNINGS)
if(MSVC)
    list(APPEND EVENTIUM_C_WARNINGS /W4 /permissive-)
    if(EVENTIUM_WERROR)
        list(APPEND EVENTIUM_C_WARNINGS /WX)
    endif()
else()
    list(APPEND EVENTIUM_C_WARNINGS
        -Wall -Wextra -Wpedantic
        -Wshadow -Wconversion -Wsign-conversion
        -Wstrict-prototypes -Wmissing-prototypes
        -Wpointer-arith -Wwrite-strings -Wcast-qual)
    if(EVENTIUM_WERROR)
        list(APPEND EVENTIUM_C_WARNINGS -Werror)
    endif()
endif()

set(EVENTIUM_SANITIZE_FLAGS)
if(EVENTIUM_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR
            "EVENTIUM_SANITIZE is for GCC/Clang. On MSVC use /fsanitize=address "
            "through CMAKE_C_FLAGS.")
    endif()
    # -fno-omit-frame-pointer so a report names the frame that allocated, not
    # just the one that freed.
    set(EVENTIUM_SANITIZE_FLAGS -fsanitize=${EVENTIUM_SANITIZE}
                                -fno-omit-frame-pointer -g)
endif()

# ------------------------------------------------------------------ library

add_library(eventium ${EVENTIUM_SOURCES})
add_library(eventium::eventium ALIAS eventium)

target_include_directories(eventium
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_link_libraries(eventium PRIVATE CURL::libcurl Threads::Threads)
target_compile_options(eventium PRIVATE ${EVENTIUM_C_WARNINGS} ${EVENTIUM_SANITIZE_FLAGS})
target_link_options(eventium PUBLIC ${EVENTIUM_SANITIZE_FLAGS})

if(WIN32)
    # BCryptGenRandom, for the client_thread_id the gateway treats as an
    # identity. See ev_random_bytes.
    target_link_libraries(eventium PRIVATE bcrypt)
endif()

set_target_properties(eventium PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    PUBLIC_HEADER "${EVENTIUM_PUBLIC_HEADERS}")

target_compile_definitions(eventium PRIVATE EVENTIUM_BUILDING)
if(BUILD_SHARED_LIBS)
    target_compile_definitions(eventium PUBLIC EVENTIUM_SHARED)
endif()

# ------------------------------------------------------------ test library

# The same sources without hidden visibility, so the tests can reach the
# internal ev_* functions. Built only when tests are on, and never installed:
# the shipped library exports exactly the EVENTIUM_API surface.
if(EVENTIUM_BUILD_TESTS)
    add_library(eventium_internal STATIC ${EVENTIUM_SOURCES})
    target_include_directories(eventium_internal PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(eventium_internal PUBLIC CURL::libcurl Threads::Threads)
    target_compile_options(eventium_internal PRIVATE
        ${EVENTIUM_C_WARNINGS} ${EVENTIUM_SANITIZE_FLAGS})
    target_link_options(eventium_internal PUBLIC ${EVENTIUM_SANITIZE_FLAGS})
    if(WIN32)
        target_link_libraries(eventium_internal PUBLIC bcrypt ws2_32)
    endif()

    enable_testing()
    add_subdirectory(tests)
endif()

if(EVENTIUM_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

# ------------------------------------------------------------------ install

install(TARGETS eventium
        EXPORT eventiumTargets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/eventium)

install(FILES LICENSE NOTICE
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/licenses/eventium)

# pkg-config, because a C consumer is as likely to be a Makefile as a
# CMakeLists, and a library that only ships CMake config is awkward there.
set(EVENTIUM_PC_REQUIRES "libcurl")
configure_file(cmake/eventium.pc.in
               ${CMAKE_CURRENT_BINARY_DIR}/eventium.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/eventium.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/eventiumConfigVersion.cmake
    COMPATIBILITY SameMajorVersion)
configure_package_config_file(
    cmake/eventiumConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/eventiumConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/eventium)
install(FILES
            ${CMAKE_CURRENT_BINARY_DIR}/eventiumConfig.cmake
            ${CMAKE_CURRENT_BINARY_DIR}/eventiumConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/eventium)
install(EXPORT eventiumTargets
        FILE eventiumTargets.cmake
        NAMESPACE eventium::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/eventium)
