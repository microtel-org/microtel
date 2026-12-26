# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# microtel-leaf: the C span builder and OTLP encoder for constrained devices
# (docs/leaf-concentrator-design.md §1, §2.1).
#
# Works two ways:
#
#   - standalone:   cmake -S leaf -B build-leaf [-DMICROTEL_LEAF_ENCODER=wire|upb]
#                   [-DMICROTEL_LEAF_TRACES=ON|OFF -DMICROTEL_LEAF_METRICS=... ...]
#     Needs only a C compiler. Never enables CXX and never looks for nghttp2,
#     OpenSSL or zlib, so a cross toolchain with no C++ runtime can build it.
#   - in-tree:      cmake -S . -DMICROTEL_BUILD_LEAF=ON [-DMICROTEL_LEAF_ENCODER=wire|upb]
#     The top-level project adds this directory. `microtel_leaf` is exported
#     as `microtel::leaf` and is never a dependency of `microtel::microtel`.
#
# The upb backend links the project's own microtel_upb_gen / microtel_upb_runtime
# / microtel_utf8_range archives rather than compiling a second copy, so a process
# that links both the runtime and a upb leaf gets one upb. The wire backend
# (the default) writes protobuf itself and links nothing but libc (ICP 0051).

cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(microtel_leaf
            VERSION 1.4.0
            LANGUAGES C
            DESCRIPTION "microtel-leaf: OTLP span encoder for constrained devices")
    set(MICROTEL_LEAF_STANDALONE ON)
    include(GNUInstallDirs)
    # MICROTEL_WARNINGS_AS_ERRORS / ${MICROTEL_WERROR}; in-tree the top level
    # has already included it.
    include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/MicrotelWarnings.cmake)
else()
    set(MICROTEL_LEAF_STANDALONE OFF)
endif()

# In-tree the top-level CMakeLists defines (and validates) this option; the
# definition here only takes effect standalone. Same default: wire (§6.1).
set(MICROTEL_LEAF_ENCODER "wire" CACHE STRING "Leaf encoder backend: wire or upb")
set_property(CACHE MICROTEL_LEAF_ENCODER PROPERTY STRINGS wire upb)

# nanopb was retired in v1.4 (ICP 0051 Decision 7); wire writes the same bytes.
if(MICROTEL_LEAF_ENCODER STREQUAL "nanopb")
    message(FATAL_ERROR
        "MICROTEL_LEAF_ENCODER=nanopb was removed (ICP 0051 Decision 7): "
        "use MICROTEL_LEAF_ENCODER=wire, which encodes the same bytes")
endif()
if(NOT MICROTEL_LEAF_ENCODER MATCHES "^(wire|upb)$")
    message(FATAL_ERROR
        "MICROTEL_LEAF_ENCODER='${MICROTEL_LEAF_ENCODER}' invalid; expected wire or upb")
endif()

# Signal and metric-kind switches (docs/leaf-metrics-logs-design.md §1.3, ICP
# 0049 Decision 3). The contract is the plain C defines that
# include/microtel/leaf_config.h reads, defaults and validates; these options
# only pass them through, PUBLIC, so everything that links the leaf compiles
# leaf.h with the switches the library was built with. The three signal
# options always have a value (their option() default), so a CMake build
# always passes all three. A kind switch left unset is not passed, so the
# header's default applies: that is how the kind switches default to on only
# when metrics are. ON / OFF become 1 / 0; any other value is passed as it is,
# for the header to reject. A header named by MICROTEL_LEAF_CONFIG_FILE may
# therefore set only switches the CMake build does not pass; a build that
# selects signals in such a header compiles leaf/src itself (leaf/README.md).
option(MICROTEL_LEAF_TRACES "Leaf: build the trace signal" ON)
option(MICROTEL_LEAF_METRICS "Leaf: build the metric signal (experimental)" OFF)
option(MICROTEL_LEAF_LOGS "Leaf: build the log signal (experimental)" OFF)
set(MICROTEL_LEAF_SWITCHES "")
foreach(switch TRACES METRICS LOGS
               METRIC_COUNTER METRIC_UPDOWN_COUNTER METRIC_GAUGE METRIC_HISTOGRAM)
    set(value "${MICROTEL_LEAF_${switch}}")
    string(TOUPPER "${value}" upper)
    if(value STREQUAL "")
        continue()
    elseif(upper MATCHES "^(ON|TRUE|YES|Y)$")
        set(value 1)
    elseif(upper MATCHES "^(OFF|FALSE|NO|N)$")
        set(value 0)
    endif()
    list(APPEND MICROTEL_LEAF_SWITCHES MICROTEL_LEAF_${switch}=${value})
endforeach()

# In-tree, the test-only libraries below are built when the test tree or the
# fuzz harnesses are: every leaf test runs against every backend (§7.1), and
# the differential fuzz target links all of them into one binary (§7.2).
set(MICROTEL_LEAF_TEST_LIBS OFF)
if(NOT MICROTEL_LEAF_STANDALONE AND (MICROTEL_BUILD_TESTS OR MICROTEL_BUILD_FUZZ))
    set(MICROTEL_LEAF_TEST_LIBS ON)
    # The in-tree leaf tests, fuzz targets and examples exercise traces; other
    # profiles are built standalone (ci/scripts/leaf-config-matrix.sh), or by
    # tests/leaf/target/ for its C runners alone, which sets
    # MICROTEL_LEAF_TEST_LIBS_ANY_PROFILE.
    if(NOT MICROTEL_LEAF_TRACES AND NOT MICROTEL_LEAF_TEST_LIBS_ANY_PROFILE)
        message(FATAL_ERROR
            "MICROTEL_LEAF_TRACES=OFF needs MICROTEL_BUILD_TESTS=OFF and MICROTEL_BUILD_FUZZ=OFF: "
            "the in-tree leaf tests use traces; build other profiles with cmake -S leaf")
    endif()
endif()

# Standalone: build the vendored archives the chosen backend needs from the
# same sources the main project uses. In-tree they already exist. The wire
# backend needs none.
if(MICROTEL_LEAF_ENCODER STREQUAL "upb" AND NOT TARGET microtel_upb_gen)
    set(MICROTEL_UPB_RENAME_HEADER
        ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/upb/microtel_upb_rename.h)
    add_subdirectory(../third_party/utf8_range ${CMAKE_CURRENT_BINARY_DIR}/utf8_range)
    add_subdirectory(../third_party/upb ${CMAKE_CURRENT_BINARY_DIR}/upb)
    add_subdirectory(../gen ${CMAKE_CURRENT_BINARY_DIR}/gen)
endif()

# The leaf's files (docs/leaf-metrics-logs-design.md §1.1). Each is guarded by
# its switch and compiles to nothing when that is off, so every build compiles
# all of them, as a firmware build without CMake does (leaf/README.md).
set(MICROTEL_LEAF_CORE_SOURCES
    src/leaf_core.c
    src/leaf_time.c
    src/leaf_payload.c
    src/leaf_region.c
    src/leaf_arena.c
    src/leaf_trace.c
    src/leaf_metrics.c
    src/leaf_metrics_histogram.c
    src/leaf_logs.c)
set(MICROTEL_LEAF_UPB_SOURCES
    src/backend_upb.c src/backend_upb_trace.c src/backend_upb_metrics.c src/backend_upb_logs.c)
set(MICROTEL_LEAF_WIRE_SOURCES
    src/backend_wire.c src/backend_wire_trace.c src/backend_wire_metrics.c src/backend_wire_logs.c)

# Only the upb backend's files include upb headers; they need the rename
# header forced in so they call the renamed runtime (ICP 0020 Decision 4).
if(TARGET microtel_upb_gen)
    set_source_files_properties(${MICROTEL_LEAF_UPB_SOURCES} PROPERTIES
        COMPILE_OPTIONS "-include;${MICROTEL_UPB_RENAME_HEADER}")
endif()

# microtel_leaf_add_library(<name> <wire|upb|dual> [SOURCES <extra...>]
#                           [SWITCHES <MICROTEL_LEAF_x=v...>])
#
# One leaf archive: the core plus one backend, named to leaf_trace.c through
# MICROTEL_LEAF_BACKEND_ENCODE (§2.1); leaf_metrics.c appends `_metrics` to it
# for the backend's metrics entry point, and leaf_logs.c `_logs`
# (docs/leaf-metrics-logs-design.md §1.4). `dual` is the test-only form that links
# every backend behind a runtime switch (tests/leaf/dual/), for the byte-
# identity comparison of §7.2; the extra sources supply its entry point.
# SWITCHES replaces the configured MICROTEL_LEAF_SWITCHES, for a test-only
# archive of another profile.
function(microtel_leaf_add_library name backend)
    cmake_parse_arguments(LL "" "" "SOURCES;SWITCHES" ${ARGN})
    set(switches ${MICROTEL_LEAF_SWITCHES})
    if(DEFINED LL_SWITCHES)
        set(switches ${LL_SWITCHES})
    endif()
    set(sources ${MICROTEL_LEAF_CORE_SOURCES} ${LL_SOURCES})
    if(backend STREQUAL "upb" OR backend STREQUAL "dual")
        list(APPEND sources ${MICROTEL_LEAF_UPB_SOURCES})
    endif()
    if(backend STREQUAL "wire" OR backend STREQUAL "dual")
        list(APPEND sources ${MICROTEL_LEAF_WIRE_SOURCES})
    endif()
    add_library(${name} STATIC ${sources})

    target_include_directories(${name}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src)

    # The backend entry point leaf_trace.c calls (§2.1), and the switches,
    # PUBLIC so a consumer's leaf.h matches the archive.
    target_compile_definitions(${name}
        PRIVATE MICROTEL_LEAF_BACKEND_ENCODE=microtel_leaf_internal_encode_${backend}
        PUBLIC ${switches})

    # C11 with no extensions (§1.2).
    set_target_properties(${name} PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF)

    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${name} PRIVATE
            -pedantic-errors -Wall -Wextra -Wvla ${MICROTEL_WERROR})
    endif()

    # PRIVATE: the backend's include paths never reach a consumer. A static
    # archive still carries the link dependency, so the closure resolves.
    if(backend STREQUAL "upb" OR backend STREQUAL "dual")
        target_link_libraries(${name} PRIVATE microtel_upb_gen)
    endif()
endfunction()

microtel_leaf_add_library(microtel_leaf ${MICROTEL_LEAF_ENCODER})

# Test-only, never installed or exported: the backends that microtel_leaf was
# not built with, so each backend gets its own test binary from one test source
# (tests/unit/leaf/), and microtel_leaf_dual for the differential comparison.
set(MICROTEL_LEAF_ALL_ON MICROTEL_LEAF_TRACES=1 MICROTEL_LEAF_METRICS=1
    MICROTEL_LEAF_METRIC_HISTOGRAM=1 MICROTEL_LEAF_LOGS=1)
if(MICROTEL_LEAF_TEST_LIBS)
    foreach(backend wire upb)
        if(NOT backend STREQUAL MICROTEL_LEAF_ENCODER)
            microtel_leaf_add_library(microtel_leaf_${backend} ${backend})
        endif()
    endforeach()
    # The dual archive has every signal and metric kind, whatever the
    # configured switches: it compares the backends' bytes for each signal.
    microtel_leaf_add_library(microtel_leaf_dual dual
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/../tests/leaf/dual/leaf_dual.c
        SWITCHES ${MICROTEL_LEAF_ALL_ON})
    target_include_directories(microtel_leaf_dual PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../tests/leaf/dual)
    # The core with traces compiled out, for the tests of what a leaf without
    # traces keeps (tests/unit/leaf/leaf_no_traces_test.cpp).
    microtel_leaf_add_library(microtel_leaf_no_traces wire
        SWITCHES MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1)
    # The metrics-only profile with each backend, with the default kinds and
    # with the histogram too, for the metrics tests
    # (tests/unit/leaf/leaf_metrics_test.cpp).
    foreach(backend wire upb)
        microtel_leaf_add_library(microtel_leaf_metrics_${backend} ${backend}
            SWITCHES MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1)
        microtel_leaf_add_library(microtel_leaf_metrics_histogram_${backend} ${backend}
            SWITCHES MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_HISTOGRAM=1)
        # The logs-only profile, for the logs tests
        # (tests/unit/leaf/leaf_logs_test.cpp).
        microtel_leaf_add_library(microtel_leaf_logs_${backend} ${backend}
            SWITCHES MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_LOGS=1)
        # Every signal the leaf has, and every kind: the all-on profile, for
        # the target runner and the collector tests (tests/conformance/leaf/).
        microtel_leaf_add_library(microtel_leaf_all_on_${backend} ${backend}
            SWITCHES ${MICROTEL_LEAF_ALL_ON})
    endforeach()
endif()

# The same, instrumented for libFuzzer, so leaf_backend_diff_fuzz gets coverage
# feedback from the core and every backend (tests/fuzz/).
if(NOT MICROTEL_LEAF_STANDALONE AND MICROTEL_BUILD_FUZZ AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    microtel_leaf_add_library(microtel_leaf_dual_fuzz dual
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/../tests/leaf/dual/leaf_dual.c
        SWITCHES ${MICROTEL_LEAF_ALL_ON})
    target_include_directories(microtel_leaf_dual_fuzz PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../tests/leaf/dual)
    target_compile_options(microtel_leaf_dual_fuzz PRIVATE
        -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
endif()

set_target_properties(microtel_leaf PROPERTIES EXPORT_NAME leaf)
add_library(microtel::leaf ALIAS microtel_leaf)

if(MICROTEL_LEAF_STANDALONE)
    if(MICROTEL_LEAF_ENCODER STREQUAL "upb")
        install(TARGETS microtel_leaf microtel_upb_gen microtel_upb_runtime microtel_utf8_range
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    else()
        install(TARGETS microtel_leaf ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    endif()
    install(FILES include/microtel/leaf.h include/microtel/leaf_config.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/microtel)
endif()
