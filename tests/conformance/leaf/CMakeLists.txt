# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# The leaf / concentrator ship gate against a real collector (ICP 0031 gates 3
# and 5, docs/leaf-concentrator-design.md §7.5). One source, one binary per
# encoder backend; each binary runs every test over OTLP/HTTP and OTLP/gRPC.
#
# The configured backend (MICROTEL_LEAF_ENCODER) is linked through the shipped
# `microtel_leaf`, the other through the test-only `microtel_leaf_<backend>`
# that leaf/CMakeLists.txt builds when tests are on, as tests/unit/leaf/ does.
# Public headers only: leaf.h and the C++ API. Shared support:
# tests/conformance/support/leaf_link.hpp.

foreach(backend upb wire)
    if(backend STREQUAL MICROTEL_LEAF_ENCODER)
        set(backend_lib microtel_leaf)
    else()
        set(backend_lib microtel_leaf_${backend})
    endif()
    string(TOUPPER ${backend} backend_upper)
    microtel_add_conformance_test(
        NAME    conformance_leaf_${backend}_test
        SOURCES leaf_e2e_test.cpp
        LIBS    microtel_sdk ${backend_lib})
    target_compile_definitions(conformance_leaf_${backend}_test PRIVATE
        MICROTEL_LEAF_E2E_BACKEND_${backend_upper}=1)

    # Metrics (docs/leaf-metrics-logs-design.md §6): the same source against
    # the metrics-only and the all-on profile, every metric kind in both.
    foreach(profile metrics all_on)
        set(profile_lib microtel_leaf_metrics_histogram_${backend})
        if(profile STREQUAL "all_on")
            set(profile_lib microtel_leaf_all_on_${backend})
        endif()
        set(name conformance_leaf_${profile}_${backend}_test)
        microtel_add_conformance_test(
            NAME    ${name}
            SOURCES leaf_metrics_e2e_test.cpp
            LIBS    microtel_sdk ${profile_lib})
        target_compile_definitions(${name} PRIVATE
            MICROTEL_LEAF_E2E_BACKEND_${backend_upper}=1)
    endforeach()

    # Logs, the same way: the logs-only and the all-on profile.
    foreach(profile logs all_on)
        set(name conformance_leaf_logs_${backend}_test)
        if(profile STREQUAL "all_on")
            set(name conformance_leaf_logs_all_on_${backend}_test)
        endif()
        microtel_add_conformance_test(
            NAME    ${name}
            SOURCES leaf_logs_e2e_test.cpp
            LIBS    microtel_sdk microtel_leaf_${profile}_${backend})
        target_compile_definitions(${name} PRIVATE
            MICROTEL_LEAF_E2E_BACKEND_${backend_upper}=1)
    endforeach()
endforeach()
