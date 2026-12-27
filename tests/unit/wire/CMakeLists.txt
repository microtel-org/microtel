# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Unit tests for src/wire/encoder/ (Track F).

add_subdirectory(http)
add_subdirectory(grpc)
add_subdirectory(custom)

microtel_add_test(
    NAME    gzip_test
    SOURCES gzip_test.cpp
    LIBS    microtel_gzip ZLIB::ZLIB)

target_include_directories(gzip_test
    PRIVATE ${PROJECT_SOURCE_DIR}/src)

microtel_add_test(
    NAME    otlp_response_test
    SOURCES otlp_response_test.cpp
    LIBS    microtel_otlp_response)

target_include_directories(otlp_response_test
    PRIVATE ${PROJECT_SOURCE_DIR}/src)

# UpbArena RAII wrapper. Links microtel_encoder for the upb runtime; the
# wrapper itself is header-only.
microtel_add_test(
    NAME    upb_arena_test
    SOURCES upb_arena_test.cpp
    LIBS    microtel_encoder)

target_include_directories(upb_arena_test
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party/upb)

# Every TU that reaches a upb header needs the symbol-prefix header too, or it
# emits references to the upstream names and fails to link against the renamed
# runtime. See third_party/upb/microtel_upb_rename.h and ICP 0020 Decision 4.
target_compile_options(upb_arena_test PRIVATE
    -include ${MICROTEL_UPB_RENAME_HEADER})

microtel_add_test(
    NAME    otlp_encoder_test
    SOURCES otlp_encoder_test.cpp
    LIBS    microtel_encoder microtel_upb_gen)

# Test reaches into src/wire/ for the internal implementation header and into
# gen/ for the upb round-trip parser headers.
target_include_directories(otlp_encoder_test
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/gen
        ${PROJECT_SOURCE_DIR}/third_party/upb)

# C++20 designated initializers legitimately omit fields that have default
# member initializers. GCC -Wextra fires -Wmissing-field-initializers for
# those — suppress it for this test TU only.
target_compile_options(otlp_encoder_test PRIVATE
    -include ${MICROTEL_UPB_RENAME_HEADER}
    -Wno-missing-field-initializers)

microtel_add_test(
    NAME    otlp_metric_encoder_test
    SOURCES otlp_metric_encoder_test.cpp
    LIBS    microtel_encoder microtel_upb_gen)

target_include_directories(otlp_metric_encoder_test
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/gen
        ${PROJECT_SOURCE_DIR}/third_party/upb)

target_compile_options(otlp_metric_encoder_test PRIVATE
    -include ${MICROTEL_UPB_RENAME_HEADER}
    -Wno-missing-field-initializers)

microtel_add_test(
    NAME    otlp_log_encoder_test
    SOURCES otlp_log_encoder_test.cpp
    LIBS    microtel_encoder microtel_upb_gen)

target_include_directories(otlp_log_encoder_test
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/gen
        ${PROJECT_SOURCE_DIR}/third_party/upb)

target_compile_options(otlp_log_encoder_test PRIVATE
    -include ${MICROTEL_UPB_RENAME_HEADER}
    -Wno-missing-field-initializers)

# Every signal's encode, failed at each of its upb allocations in turn
# (docs/error-model.md §7.3).
microtel_add_test(
    NAME    otlp_encoder_alloc_failure_test
    SOURCES otlp_encoder_alloc_failure_test.cpp
    LIBS    microtel_encoder)

target_include_directories(otlp_encoder_alloc_failure_test
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party/upb)

target_compile_options(otlp_encoder_alloc_failure_test PRIVATE
    -include ${MICROTEL_UPB_RENAME_HEADER}
    -Wno-missing-field-initializers)

# v1.2 — ConcatenateTraceRequests (docs/leaf-concentrator-design.md §3.6.1),
# checked by decoding its output with upb.
microtel_add_test(
    NAME    trace_request_concat_test
    SOURCES trace_request_concat_test.cpp
    LIBS    microtel_encoder microtel_upb_gen)

target_include_directories(trace_request_concat_test
    PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/gen
        ${PROJECT_SOURCE_DIR}/third_party/upb)

target_compile_options(trace_request_concat_test PRIVATE
    -include ${MICROTEL_UPB_RENAME_HEADER}
    -Wno-missing-field-initializers)

# v1.2 — the upb decoder behind the leaf receiver (design §3.4, §3.7). Only in
# a concentrator build, where the decoder is compiled.
if(MICROTEL_WITH_CONCENTRATOR)
    microtel_add_test(
        NAME    otlp_trace_decoder_test
        SOURCES otlp_trace_decoder_test.cpp
        LIBS    microtel_encoder microtel_upb_gen)

    target_include_directories(otlp_trace_decoder_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/gen
            ${PROJECT_SOURCE_DIR}/third_party/upb)

    target_compile_options(otlp_trace_decoder_test PRIVATE
        -include ${MICROTEL_UPB_RENAME_HEADER}
        -Wno-missing-field-initializers)

    # ICP 0050: the metrics decoder, round-tripped against the encoder and the
    # leaf's committed golden vectors, which pin its arena factor.
    microtel_add_test(
        NAME    otlp_metrics_decoder_test
        SOURCES otlp_metrics_decoder_test.cpp
        LIBS    microtel_encoder microtel_upb_gen)

    target_include_directories(otlp_metrics_decoder_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/gen
            ${PROJECT_SOURCE_DIR}/third_party/upb)

    target_compile_definitions(otlp_metrics_decoder_test PRIVATE
        MICROTEL_LEAF_VECTORS_DIR="${PROJECT_SOURCE_DIR}/tests/leaf/vectors")

    target_compile_options(otlp_metrics_decoder_test PRIVATE
        -include ${MICROTEL_UPB_RENAME_HEADER}
        -Wno-missing-field-initializers)

    # ICP 0050: the logs decoder, round-tripped against the encoder and the
    # leaf's committed golden vectors, which pin its arena factor.
    microtel_add_test(
        NAME    otlp_logs_decoder_test
        SOURCES otlp_logs_decoder_test.cpp
        LIBS    microtel_encoder microtel_upb_gen)

    target_include_directories(otlp_logs_decoder_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/gen
            ${PROJECT_SOURCE_DIR}/third_party/upb)

    target_compile_definitions(otlp_logs_decoder_test PRIVATE
        MICROTEL_LEAF_VECTORS_DIR="${PROJECT_SOURCE_DIR}/tests/leaf/vectors")

    target_compile_options(otlp_logs_decoder_test PRIVATE
        -include ${MICROTEL_UPB_RENAME_HEADER}
        -Wno-missing-field-initializers)
endif()
