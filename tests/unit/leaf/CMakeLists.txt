# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Leaf unit and golden-vector tests (docs/leaf-concentrator-design.md §7.1,
# §7.2). One binary per backend, from the same sources:
#
#   microtel_leaf_upb_test      against the upb backend
#   microtel_leaf_wire_test     against the wire backend
#
# The configured backend (MICROTEL_LEAF_ENCODER) is tested through the shipped
# `microtel_leaf` archive; the others through the test-only
# `microtel_leaf_<backend>` that leaf/CMakeLists.txt builds beside it. The
# sources see MICROTEL_LEAF_TEST_BACKEND_UPB or _WIRE for the few
# tests that belong to one backend.
#
# microtel_leaf_backend_diff_test links `microtel_leaf_dual` (every backend in
# one binary, with every signal) and compares their bytes for every
# golden vector of each signal and for a fixed set of random builder
# programs, the deterministic half of the leaf_backend_diff_fuzz target
# (tests/fuzz/).
#
# microtel_leaf_metrics_<backend>_test runs the metrics tests
# (docs/leaf-metrics-logs-design.md §2) against the metrics-only profile with
# each backend, microtel_leaf_metrics_histogram_<backend>_test against the
# same profile with the histogram kind on, and microtel_leaf_metrics_dual_test
# against traces with metrics (every kind), for what the two signals share.
#
# microtel_leaf_logs_<backend>_test runs the logs tests
# (docs/leaf-metrics-logs-design.md §3) against the logs-only profile with each
# backend, and microtel_leaf_logs_dual_test against every signal, for trace
# correlation and what the signals share.
#
# microtel_leaf_no_traces_test links `microtel_leaf_no_traces`, the core with
# MICROTEL_LEAF_TRACES=0 and MICROTEL_LEAF_METRICS=1
# (docs/leaf-metrics-logs-design.md §1.1): what a leaf without traces keeps.
#
# The golden-vector scenarios (tests/leaf/vectors/) are C11 and are compiled as
# such, with the same no-extensions posture as the leaf itself.
#
# microtel_leaf_target_<backend>_test is the C runner of tests/leaf/target/ (no
# gtest, no heap), which ci/scripts/leaf-target.sh also runs on bare-metal
# Cortex-M under QEMU; here it runs on the host, like the rest of the suite.
# microtel_leaf_target_<profile>_<backend>_test is the same runner built against
# another profile: metrics, metrics_histogram (metrics only, without and with
# the histogram), logs (logs only) and all_on.
#
# Paths are relative to this directory, not CMAKE_SOURCE_DIR, because
# tests/leaf/target/CMakeLists.txt also adds this directory to a project of its
# own when it cross-builds the suite for aarch64 and i686.

get_filename_component(MICROTEL_LEAF_TEST_REPO ${CMAKE_CURRENT_SOURCE_DIR}/../../.. ABSOLUTE)
set(MICROTEL_LEAF_VECTORS_SOURCE ${MICROTEL_LEAF_TEST_REPO}/tests/leaf/vectors/leaf_vectors.c)
set(MICROTEL_LEAF_METRICS_VECTORS_SOURCE
    ${MICROTEL_LEAF_TEST_REPO}/tests/leaf/vectors/leaf_metrics_vectors.c)
set(MICROTEL_LEAF_LOGS_VECTORS_SOURCE
    ${MICROTEL_LEAF_TEST_REPO}/tests/leaf/vectors/leaf_logs_vectors.c)

# The tests decode each payload with upb; they reach gen/ and the upb runtime
# headers, with the rename header forced in exactly as the encoder's tests do.
set(MICROTEL_LEAF_TEST_CXX_SOURCES
    leaf_test.cpp
    leaf_golden_test.cpp
    leaf_metrics_test.cpp
    leaf_logs_test.cpp
    leaf_backend_diff_test.cpp
    ${MICROTEL_LEAF_TEST_REPO}/tests/leaf/diff/leaf_diff_program.cpp)
set_source_files_properties(${MICROTEL_LEAF_TEST_CXX_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-include;${MICROTEL_UPB_RENAME_HEADER};-Wno-missing-field-initializers")

set_source_files_properties(
    ${MICROTEL_LEAF_VECTORS_SOURCE}
    ${MICROTEL_LEAF_METRICS_VECTORS_SOURCE}
    ${MICROTEL_LEAF_LOGS_VECTORS_SOURCE}
    PROPERTIES
    COMPILE_OPTIONS "-std=c11;-pedantic-errors;-Wvla")

function(microtel_leaf_test name)
    cmake_parse_arguments(LT "" "" "SOURCES;LIBS;DEFINES" ${ARGN})
    microtel_add_test(
        NAME    ${name}
        SOURCES ${LT_SOURCES}
        LIBS    ${LT_LIBS} microtel_upb_gen)
    target_include_directories(${name}
        PRIVATE
            ${MICROTEL_LEAF_TEST_REPO}/gen
            ${MICROTEL_LEAF_TEST_REPO}/third_party/upb)
    target_compile_definitions(${name} PRIVATE
        MICROTEL_LEAF_VECTORS_DIR="${MICROTEL_LEAF_TEST_REPO}/tests/leaf/vectors"
        ${LT_DEFINES})
endfunction()

foreach(backend upb wire)
    if(backend STREQUAL MICROTEL_LEAF_ENCODER)
        set(backend_lib microtel_leaf)
    else()
        set(backend_lib microtel_leaf_${backend})
    endif()
    string(TOUPPER ${backend} backend_upper)
    microtel_leaf_test(microtel_leaf_${backend}_test
        SOURCES leaf_test.cpp leaf_golden_test.cpp ${MICROTEL_LEAF_VECTORS_SOURCE}
        LIBS    ${backend_lib}
        DEFINES MICROTEL_LEAF_TEST_BACKEND_${backend_upper}=1)
endforeach()

microtel_leaf_test(microtel_leaf_backend_diff_test
    SOURCES leaf_backend_diff_test.cpp
            ${MICROTEL_LEAF_TEST_REPO}/tests/leaf/diff/leaf_diff_program.cpp
            ${MICROTEL_LEAF_VECTORS_SOURCE}
            ${MICROTEL_LEAF_METRICS_VECTORS_SOURCE}
            ${MICROTEL_LEAF_LOGS_VECTORS_SOURCE}
    LIBS    microtel_leaf_dual)
# It also calls both backends directly, through the internal contract.
target_include_directories(microtel_leaf_backend_diff_test PRIVATE
    ${MICROTEL_LEAF_TEST_REPO}/leaf/src)

microtel_leaf_test(microtel_leaf_no_traces_test
    SOURCES leaf_no_traces_test.cpp
    LIBS    microtel_leaf_no_traces)

# Metrics (docs/leaf-metrics-logs-design.md §2): the metrics-only profile
# against each backend, and traces with metrics through the dual archive.
foreach(backend upb wire)
    string(TOUPPER ${backend} backend_upper)
    microtel_leaf_test(microtel_leaf_metrics_${backend}_test
        SOURCES leaf_metrics_test.cpp ${MICROTEL_LEAF_METRICS_VECTORS_SOURCE}
        LIBS    microtel_leaf_metrics_${backend}
        DEFINES MICROTEL_LEAF_TEST_BACKEND_${backend_upper}=1)
    microtel_leaf_test(microtel_leaf_metrics_histogram_${backend}_test
        SOURCES leaf_metrics_test.cpp ${MICROTEL_LEAF_METRICS_VECTORS_SOURCE}
        LIBS    microtel_leaf_metrics_histogram_${backend}
        DEFINES MICROTEL_LEAF_TEST_BACKEND_${backend_upper}=1)
endforeach()
microtel_leaf_test(microtel_leaf_metrics_dual_test
    SOURCES leaf_metrics_test.cpp ${MICROTEL_LEAF_METRICS_VECTORS_SOURCE}
    LIBS    microtel_leaf_dual
    DEFINES MICROTEL_LEAF_TEST_BACKEND_DUAL=1)
# The histogram kind's internal helpers, through the internal contract: the
# integer-only int64 / uint64 to double conversions, bit for bit against the
# C conversion, and the count derived from the buckets.
microtel_leaf_test(microtel_leaf_histogram_internal_test
    SOURCES leaf_histogram_internal_test.cpp
    LIBS    microtel_leaf_metrics_histogram_wire)
target_include_directories(microtel_leaf_histogram_internal_test PRIVATE
    ${MICROTEL_LEAF_TEST_REPO}/leaf/src)

# Logs (docs/leaf-metrics-logs-design.md §3): the logs-only profile against
# each backend, and every signal through the dual archive.
foreach(backend upb wire)
    string(TOUPPER ${backend} backend_upper)
    microtel_leaf_test(microtel_leaf_logs_${backend}_test
        SOURCES leaf_logs_test.cpp ${MICROTEL_LEAF_LOGS_VECTORS_SOURCE}
        LIBS    microtel_leaf_logs_${backend}
        DEFINES MICROTEL_LEAF_TEST_BACKEND_${backend_upper}=1)
endforeach()
microtel_leaf_test(microtel_leaf_logs_dual_test
    SOURCES leaf_logs_test.cpp ${MICROTEL_LEAF_LOGS_VECTORS_SOURCE}
    LIBS    microtel_leaf_dual
    DEFINES MICROTEL_LEAF_TEST_BACKEND_DUAL=1)

include(${MICROTEL_LEAF_TEST_REPO}/tests/leaf/target/leaf_target.cmake)
foreach(backend upb wire)
    if(backend STREQUAL MICROTEL_LEAF_ENCODER)
        set(backend_lib microtel_leaf)
    else()
        set(backend_lib microtel_leaf_${backend})
    endif()
    microtel_leaf_target_runner(microtel_leaf_target_${backend}_test
        BACKEND ${backend} LIB ${backend_lib} PLATFORM hosted)
    add_test(NAME microtel_leaf_target_${backend}_test COMMAND microtel_leaf_target_${backend}_test)
    set_tests_properties(microtel_leaf_target_${backend}_test PROPERTIES LABELS "unit")
endforeach()
# The same runner for the other profiles: metrics only, without and with the
# histogram kind, logs only, and every signal.
foreach(backend upb wire)
    foreach(profile metrics metrics_histogram logs all_on)
        microtel_leaf_target_runner(microtel_leaf_target_${profile}_${backend}_test
            BACKEND ${backend} LIB microtel_leaf_${profile}_${backend} PLATFORM hosted)
        add_test(NAME microtel_leaf_target_${profile}_${backend}_test
            COMMAND microtel_leaf_target_${profile}_${backend}_test)
        set_tests_properties(microtel_leaf_target_${profile}_${backend}_test
            PROPERTIES LABELS "unit")
    endforeach()
endforeach()
