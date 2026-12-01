# SPDX-License-Identifier: MIT
# Copyright (C) 2026 PinPoint Golf
cmake_minimum_required(VERSION 3.21)

project(libbuffer
    VERSION 0.1.1
    DESCRIPTION "Lock-free multi-source capture buffer: per-source seqlock rings merged onto one timeline"
    LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Top level, or embedded?
#
# ⚠ THE CACHE IS NOT DIRECTORY-SCOPED: one cache per build tree, so anything below that could reach into a
# consumer's build is gated on this. Embedding libbuffer must change nothing about the consumer: not its build type,
# its test registry or its install manifest.
# ---------------------------------------------------------------------------
set(LIBBUFFER_IS_TOP_LEVEL ${PROJECT_IS_TOP_LEVEL})

option(LIBBUFFER_BUILD_TESTS "Build the automated test suite and the latency benchmark" ${LIBBUFFER_IS_TOP_LEVEL})
# ⚠ -Werror is a CI gate, not a property of the code: a consumer's newer compiler must not break their build over
# a warning they cannot fix.
option(LIBBUFFER_WERROR      "Treat warnings as errors"                                 ${LIBBUFFER_IS_TOP_LEVEL})
option(LIBBUFFER_INSTALL     "Generate the install rules"                               ${LIBBUFFER_IS_TOP_LEVEL})
# A list: "address;undefined", "thread", or empty. Applied to the library and its tests. A consumer that
# instruments its own targets passes its list through, so the ring code it links is instrumented too.
set(LIBBUFFER_SANITIZE "" CACHE STRING "Sanitizers for the library and its tests (address;undefined, or thread)")

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(LIBBUFFER_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
endif()

find_package(Threads REQUIRED)

# Warnings through an INTERFACE target: never leaked to consumers.
add_library(libbuffer_build_flags INTERFACE)
if(MSVC)
    target_compile_options(libbuffer_build_flags INTERFACE /W4 /permissive-)
    if(LIBBUFFER_WERROR)
        target_compile_options(libbuffer_build_flags INTERFACE /WX)
    endif()
else()
    target_compile_options(libbuffer_build_flags INTERFACE -Wall -Wextra -Wpedantic)
    if(LIBBUFFER_WERROR)
        target_compile_options(libbuffer_build_flags INTERFACE -Werror)
    endif()
endif()

# Sanitizers, for the library and (through libbuffer_build_flags) its tests.
add_library(libbuffer_sanitize INTERFACE)
if(LIBBUFFER_SANITIZE AND NOT MSVC)
    string(REPLACE ";" "," _lb_san "${LIBBUFFER_SANITIZE}")
    target_compile_options(libbuffer_sanitize INTERFACE -fsanitize=${_lb_san} -fno-omit-frame-pointer)
    target_link_options(libbuffer_sanitize INTERFACE -fsanitize=${_lb_san})
    unset(_lb_san)
endif()

add_library(libbuffer STATIC
    src/source_ring.cpp
    src/timeline_index.cpp
    src/wait_flag.cpp
    src/thread_policy.cpp
    src/event_buffer.cpp
    src/capture_window.cpp
    src/device_clock_mapper.cpp
)
add_library(libbuffer::libbuffer ALIAS libbuffer)
target_include_directories(libbuffer PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(libbuffer PUBLIC cxx_std_20)
target_link_libraries(libbuffer
    PUBLIC  Threads::Threads
    PRIVATE $<BUILD_INTERFACE:libbuffer_build_flags> $<BUILD_INTERFACE:libbuffer_sanitize>)
if(WIN32)
    # The merger raises the timer resolution while capturing (timeBeginPeriod).
    target_link_libraries(libbuffer PRIVATE winmm)
endif()
set_target_properties(libbuffer PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(LIBBUFFER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(LIBBUFFER_INSTALL)
    include(GNUInstallDirs)
    install(TARGETS libbuffer EXPORT libbuffer-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/libbuffer DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(EXPORT libbuffer-targets NAMESPACE libbuffer:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libbuffer)
endif()
