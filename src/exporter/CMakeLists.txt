# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# src/exporter/ — protocol-agnostic OTLP export pipeline (Track A, M3 close).

add_library(microtel_exporter STATIC
    joined_requests.cpp
    leaf_log_router.cpp
    otlp_exporter.cpp
    otlp_metric_exporter.cpp
    otlp_leaf_log_exporter.cpp
    otlp_log_exporter.cpp
    retry_engine.cpp
    retry_policy.cpp)

# microtel_encoder for the Concatenate*Requests functions, which join the batches
# of one multi-Resource request (docs/leaf-concentrator-design.md §3.6.1). It is a
# byte-level helper: no upb type reaches this directory.
target_link_libraries(microtel_exporter
    PUBLIC  microtel_headers
    PRIVATE microtel_encoder)

target_include_directories(microtel_exporter
    PRIVATE ${PROJECT_SOURCE_DIR}/src)

target_compile_features(microtel_exporter PUBLIC cxx_std_20)

target_compile_options(microtel_exporter PRIVATE
    -Wall -Wextra -Wpedantic ${MICROTEL_WERROR})
