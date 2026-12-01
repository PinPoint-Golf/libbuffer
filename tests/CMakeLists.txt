# SPDX-License-Identifier: MIT
# Copyright (C) 2026 PinPoint Golf

include(FetchContent)
# googletest, pinned. A machine without network can point FETCHCONTENT_SOURCE_DIR_GOOGLETEST at a local copy.
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
)
FetchContent_MakeAvailable(googletest)

# The seqlock's deliberate, validated races (tsan_suppressions.txt names exactly those functions).
set(LIBBUFFER_TSAN_ENV "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tsan_suppressions.txt halt_on_error=1")

function(libbuffer_add_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE libbuffer libbuffer_build_flags libbuffer_sanitize GTest::gtest_main)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${LIBBUFFER_TSAN_ENV}")
endfunction()

libbuffer_add_test(source_ring_test)
libbuffer_add_test(adversarial_fuzz_test)
libbuffer_add_test(timeline_index_test)
libbuffer_add_test(wait_flag_test)
libbuffer_add_test(event_buffer_test)
libbuffer_add_test(device_clock_mapper_test)
libbuffer_add_test(capture_window_test)
libbuffer_add_test(watchdog_test)
libbuffer_add_test(thread_policy_test)

# latency_benchmark: not a gtest and not a ctest (its numbers are what is read, not a pass). Run it on a Release
# build (the `release` preset): build/release/tests/latency_benchmark [--merger|--e2e]
add_executable(latency_benchmark latency_benchmark.cpp)
target_link_libraries(latency_benchmark PRIVATE libbuffer libbuffer_build_flags libbuffer_sanitize)

# No host application's names in the library (README, "Scope"): the check CI runs, as a ctest too.
add_test(NAME no_host_names
         COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -P ${PROJECT_SOURCE_DIR}/cmake/no_host_names.cmake)
