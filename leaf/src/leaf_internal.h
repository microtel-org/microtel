/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file leaf_internal.h
 * @brief The contract between the leaf core and an encoder backend
 *        (docs/leaf-concentrator-design.md §2.2). Not installed.
 *
 * The core decides **what** is emitted: which spans, which fields are present,
 * attribute order and timestamp values. A backend decides only **how** the
 * bytes are produced, and owns no state between calls. Every presence decision
 * is therefore made once, here, which is what lets every backend produce the
 * same bytes (§2.3). A backend must follow these rules:
 *
 *  1. Fields in ascending field-number order.
 *  2. proto3 scalars and strings equal to their default (0, false, empty) are
 *     omitted, except the `AnyValue` member, which is always written (it is a
 *     `oneof`). `ResourceSpans.resource` and `ScopeSpans.scope` are always
 *     present, even when empty; `Span.status` only when `has_status` is set;
 *     `parent_span_id` only when `parent_span_id` is non-NULL.
 *  3. Spans, attributes and events in the order the cursors return them.
 *  4. Timestamps as `fixed64`; doubles from their bit pattern; `int64`
 *     negatives as ten-byte varints.
 *  5. Exactly one `ResourceSpans` and one `ScopeSpans`; no `schema_url`.
 *  6. Only the four scalar `AnyValue` alternatives.
 *
 * The views returned here point into the record buffer and are valid until the
 * core's next mutating call. A backend may call the cursor functions as many
 * times as it likes (the wire backend walks the batch once to size it and
 * again to write it); they are pure functions of the batch.
 */

#ifndef MICROTEL_LEAF_INTERNAL_H
#define MICROTEL_LEAF_INTERNAL_H

#include "microtel/leaf.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** Most reserved Resource attributes one payload carries (design §3.8). */
#define MICROTEL_LEAF_INTERNAL_MAX_RESERVED 7u

/** @brief Iteration position. Start every sequence with a zeroed cursor, `{0u, 0u}`. */
typedef struct microtel_leaf_internal_cursor
{
    uint32_t pos;
    uint32_t index;
} microtel_leaf_internal_cursor;

/** @brief One span, with every value final: timestamps already converted. */
typedef struct microtel_leaf_internal_span
{
    const uint8_t* trace_id;       /**< 16 bytes, non-zero */
    const uint8_t* span_id;        /**< 8 bytes, non-zero */
    const uint8_t* parent_span_id; /**< 8 bytes, or NULL for no parent */
    const char* name;
    size_t name_len;
    uint32_t kind;
    uint64_t start_time_unix_nano;
    uint64_t end_time_unix_nano;
    int has_status; /**< emit Span.status */
    uint32_t status_code;
    const char* status_message;
    size_t status_message_len;
    size_t attr_count;
    size_t event_count;
    uint32_t chain; /**< private to the core */
} microtel_leaf_internal_span;

/** @brief One span event. */
typedef struct microtel_leaf_internal_event
{
    uint64_t time_unix_nano;
    const char* name;
    size_t name_len;
    size_t attr_count;
    const uint8_t* attrs; /**< private to the core */
} microtel_leaf_internal_event;

/** @brief The InstrumentationScope, which every signal's payload has. */
typedef struct microtel_leaf_internal_scope
{
    const char* name;
    size_t name_len;
    const char* version;
    size_t version_len;
} microtel_leaf_internal_scope;

/** @brief The read-only, backend-neutral view of one payload. */
typedef struct microtel_leaf_internal_batch
{
    const void* core;      /**< private to the core */
    size_t resource_count; /**< configured plus reserved attributes */
    microtel_leaf_internal_scope scope;
    size_t span_count; /**< ended spans */
    microtel_leaf_kv_t reserved[MICROTEL_LEAF_INTERNAL_MAX_RESERVED];
    size_t reserved_count;
    uint64_t time_offset; /**< private to the core */
} microtel_leaf_internal_batch;

/** Most reserved Resource attributes a metrics payload carries
 *  (docs/leaf-metrics-logs-design.md §1.4, §2.3). */
#define MICROTEL_LEAF_INTERNAL_MAX_METRICS_RESERVED 8u

/** @brief One Metric: an instrument with at least one series. */
typedef struct microtel_leaf_internal_metric
{
    const char* name;
    size_t name_len;
    const char* unit; /**< emit only when unit_len > 0 */
    size_t unit_len;
    uint32_t kind;       /**< microtel_leaf_metric_kind_t: Sum, Gauge or Histogram */
    uint32_t instrument; /**< private to the core */
} microtel_leaf_internal_metric;

/** @brief One NumberDataPoint, or the common part of a HistogramDataPoint,
 *         with every value final: times already converted. */
typedef struct microtel_leaf_internal_point
{
    uint64_t start_time_unix_nano;
    uint64_t time_unix_nano;
    /** `as_int` (two's complement), or `as_double`'s bits when is_double; a
     *  histogram's sum, as a uint64 (microtel_leaf_internal_histogram). */
    uint64_t value;
    int is_double;
    size_t attr_count;
    const uint8_t* attrs; /**< private to the core */
} microtel_leaf_internal_point;

/**
 * @brief Where a histogram point's aggregate is (docs/leaf-metrics-logs-
 *        design.md §2.2 question 2), from
 *        microtel_leaf_internal_point_histogram. Its count, min, max and
 *        bucket counts are read through the accessors below, so an encode
 *        frame holds three words, not the values; the sum is the point's
 *        `value`, a uint64 that wraps at 2^64 (the values are not negative).
 *
 * Integers, as the leaf keeps them: a backend converts the sum, min, max and
 * each bound to a double's bits as it writes it, through
 * microtel_leaf_internal_u64_double_bits (the sum) and
 * microtel_leaf_internal_double_bits (the rest), so the conversion happens
 * only at encode.
 */
typedef struct microtel_leaf_internal_histogram
{
    const int64_t* bounds;    /**< the instrument's, `bucket_count - 1` of them */
    size_t bucket_count;      /**< bounds + 1: 2 to 16 */
    const uint8_t* aggregate; /**< private to the core */
} microtel_leaf_internal_histogram;

/**
 * @brief The read-only view of one metrics payload (§1.4). It shares the
 *        trace batch's header part, the Resource, its reserved attributes and
 *        the scope, with room for MICROTEL_LEAF_INTERNAL_MAX_METRICS_RESERVED
 *        reserved attributes.
 *
 * Metrics follow the trace rules above, with these for their own messages:
 * one Metric per instrument with a series, in table order, its points in
 * series order (the cursors' order); `Metric.description` never written and
 * `unit` only when non-empty; a counter or up-down counter as a `Sum` with
 * AGGREGATION_TEMPORALITY_CUMULATIVE and `is_monotonic` for a counter, a gauge
 * as a `Gauge`; the point value, a oneof, always written, as `as_int`
 * (sfixed64) or `as_double`. A histogram is a `Histogram` with
 * AGGREGATION_TEMPORALITY_CUMULATIVE whose HistogramDataPoint has `count`
 * (omitted when 0), `sum`, `min` and `max` (proto3 `optional`, always
 * written), and `bucket_counts` and `explicit_bounds` packed, never
 * `exemplars` or `flags`.
 */
typedef struct microtel_leaf_internal_metrics_batch
{
    const void* core;      /**< private to the core */
    size_t resource_count; /**< configured plus reserved attributes */
    microtel_leaf_internal_scope scope;
    microtel_leaf_kv_t reserved[MICROTEL_LEAF_INTERNAL_MAX_METRICS_RESERVED];
    size_t reserved_count;
    uint64_t start_time_unix_nano; /**< private: every point's, the attach time */
    uint64_t time_unix_nano;       /**< private: every point's, the encode time */
    const void* instruments;       /**< private to the core */
    const uint8_t* series;         /**< private to the core */
    uint32_t instrument_count;     /**< private to the core */
    uint32_t series_end;           /**< private to the core */
} microtel_leaf_internal_metrics_batch;

/** Most reserved Resource attributes a logs payload carries (§1.4, §2.3). */
#define MICROTEL_LEAF_INTERNAL_MAX_LOGS_RESERVED 9u

/** Bytes of a record's ids; a span's two are stored one after the other. */
#define MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES 16u
#define MICROTEL_LEAF_INTERNAL_SPAN_ID_BYTES 8u
#define MICROTEL_LEAF_INTERNAL_SPAN_IDS_BYTES                                                      \
    (MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES + MICROTEL_LEAF_INTERNAL_SPAN_ID_BYTES)

/** @brief One LogRecord, with every value final: its time already converted. */
typedef struct microtel_leaf_internal_log
{
    uint64_t time_unix_nano;
    uint32_t severity_number;
    const char* body; /**< never NULL */
    size_t body_len;
    const uint8_t* span_ids; /**< the 16-byte trace id, then the 8-byte span id;
                                  NULL for a record with no span */
    size_t attr_count;
    const uint8_t* attrs; /**< private to the core */
} microtel_leaf_internal_log;

/**
 * @brief The read-only view of one logs payload (docs/leaf-metrics-logs-
 *        design.md §1.4). It shares the trace batch's header part, as the
 *        metrics batch does.
 *
 * Logs follow the trace rules above, with these for LogRecord: `body` always
 * written, as an AnyValue with a string value, which is written even when
 * empty; `trace_id` and `span_id` only when `span_ids` is non-NULL; and never
 * `observed_time_unix_nano` (the concentrator's), `severity_text`,
 * `dropped_attributes_count`, `flags` or `event_name`.
 */
typedef struct microtel_leaf_internal_logs_batch
{
    const void* core;      /**< private to the core */
    size_t resource_count; /**< configured plus reserved attributes */
    microtel_leaf_internal_scope scope;
    microtel_leaf_kv_t reserved[MICROTEL_LEAF_INTERNAL_MAX_LOGS_RESERVED];
    size_t reserved_count;
    uint64_t time_offset; /**< private to the core */
    const uint8_t* logs;  /**< private to the core */
    uint32_t logs_end;    /**< private to the core */
} microtel_leaf_internal_logs_batch;

/** @brief Where a backend writes the payload: exactly one of `buf` and `write` is set. */
typedef struct microtel_leaf_internal_sink
{
    uint8_t* buf; /**< buffer mode (may be NULL with cap 0 in buffer mode) */
    size_t cap;
    int (*write)(void* ctx, const uint8_t* bytes, size_t len); /**< streaming mode */
    void* write_ctx;
} microtel_leaf_internal_sink;

/** @brief Next Resource attribute: the configured ones, then the reserved ones
 *         (leaf_payload.c; every signal's payload has this header). The span
 *         cursors below are leaf_trace.c's, defined when traces are on. */
int microtel_leaf_internal_next_resource_attr(const microtel_leaf_internal_batch* batch,
                                              microtel_leaf_internal_cursor* cursor,
                                              microtel_leaf_kv_t* out);

/** @brief Next ended span, in end order. Returns 0 at the end. */
int microtel_leaf_internal_next_span(const microtel_leaf_internal_batch* batch,
                                     microtel_leaf_internal_cursor* cursor,
                                     microtel_leaf_internal_span* out);

/** @brief Next attribute of `span`, in first-set order. Returns 0 at the end. */
int microtel_leaf_internal_next_attr(const microtel_leaf_internal_batch* batch,
                                     const microtel_leaf_internal_span* span,
                                     microtel_leaf_internal_cursor* cursor,
                                     microtel_leaf_kv_t* out);

/** @brief Next event of `span`, in add order. Returns 0 at the end. */
int microtel_leaf_internal_next_event(const microtel_leaf_internal_batch* batch,
                                      const microtel_leaf_internal_span* span,
                                      microtel_leaf_internal_cursor* cursor,
                                      microtel_leaf_internal_event* out);

/** @brief Next attribute of `event`. Returns 0 at the end. */
int microtel_leaf_internal_next_event_attr(const microtel_leaf_internal_event* event,
                                           microtel_leaf_internal_cursor* cursor,
                                           microtel_leaf_kv_t* out);

/** @brief Next Resource attribute of a metrics payload: the configured ones,
 *         then the reserved ones (leaf_payload.c). The metric cursors below
 *         are leaf_metrics.c's, defined when metrics are on. */
int microtel_leaf_internal_next_metrics_resource_attr(
    const microtel_leaf_internal_metrics_batch* batch,
    microtel_leaf_internal_cursor* cursor,
    microtel_leaf_kv_t* out);

/** @brief Next instrument with at least one series, in table order. Returns 0 at the end. */
int microtel_leaf_internal_next_metric(const microtel_leaf_internal_metrics_batch* batch,
                                       microtel_leaf_internal_cursor* cursor,
                                       microtel_leaf_internal_metric* out);

/** @brief Next series of `metric`, in creation order. Returns 0 at the end. */
int microtel_leaf_internal_next_point(const microtel_leaf_internal_metrics_batch* batch,
                                      const microtel_leaf_internal_metric* metric,
                                      microtel_leaf_internal_cursor* cursor,
                                      microtel_leaf_internal_point* out);

/** @brief Next attribute of `point`, in the order the series stored them.
 *         Returns 0 at the end. */
int microtel_leaf_internal_next_point_attr(const microtel_leaf_internal_point* point,
                                           microtel_leaf_internal_cursor* cursor,
                                           microtel_leaf_kv_t* out);

/** @brief Next Resource attribute of a logs payload: the configured ones, then
 *         the reserved ones (leaf_payload.c). The log cursors below are
 *         leaf_logs.c's, defined when logs are on. */
int microtel_leaf_internal_next_logs_resource_attr(const microtel_leaf_internal_logs_batch* batch,
                                                   microtel_leaf_internal_cursor* cursor,
                                                   microtel_leaf_kv_t* out);

/** @brief Next log record, in emit order. Returns 0 at the end. */
int microtel_leaf_internal_next_log(const microtel_leaf_internal_logs_batch* batch,
                                    microtel_leaf_internal_cursor* cursor,
                                    microtel_leaf_internal_log* out);

/** @brief Next attribute of `log`, in the order the record stored them.
 *         Returns 0 at the end. */
int microtel_leaf_internal_next_log_attr(const microtel_leaf_internal_log* log,
                                         microtel_leaf_internal_cursor* cursor,
                                         microtel_leaf_kv_t* out);

/** @brief The aggregate of `point`, a series of the histogram `metric`
 *         (leaf_metrics.c). This and the accessors below are defined when
 *         the histogram kind is on. */
void microtel_leaf_internal_point_histogram(const microtel_leaf_internal_metrics_batch* batch,
                                            const microtel_leaf_internal_metric* metric,
                                            const microtel_leaf_internal_point* point,
                                            microtel_leaf_internal_histogram* out);

/** @brief Bucket `i`'s count, i < bucket_count (leaf_metrics_histogram.c). */
uint64_t microtel_leaf_internal_histogram_bucket(const microtel_leaf_internal_histogram* h,
                                                 size_t i);

/** @brief The point's count: the sum of its bucket counts. */
uint64_t microtel_leaf_internal_histogram_count(const microtel_leaf_internal_histogram* h);

/** @brief The smallest value recorded. */
int64_t microtel_leaf_internal_histogram_min(const microtel_leaf_internal_histogram* h);

/** @brief The largest value recorded. */
int64_t microtel_leaf_internal_histogram_max(const microtel_leaf_internal_histogram* h);

/**
 * @brief The IEEE 754 binary64 bit pattern of `(double)v`, rounded to
 *        nearest, ties to even (leaf_metrics_histogram.c), computed in
 *        integer arithmetic: the leaf links no soft-float routine, on any
 *        core (ci/scripts/leaf-footprint.sh checks). The backends call it as
 *        they write a histogram's min, max and bounds.
 */
uint64_t microtel_leaf_internal_double_bits(int64_t v);

/**
 * @brief The same for an unsigned `v`: the bits of `(double)v`. A
 *        histogram's sum, which adds non-negative values modulo 2^64, is
 *        written through it, so a sum past INT64_MAX stays positive.
 */
uint64_t microtel_leaf_internal_u64_double_bits(uint64_t v);

/**
 * @brief The upb backend's trace request (backend_upb_trace.c), defined when
 *        traces are on.
 *
 * Every backend shares this signature so the trace core (leaf_trace.c) names
 * its backend through one macro, MICROTEL_LEAF_BACKEND_ENCODE, and a
 * test-only build can link all of them. The wire backend ignores `scratch`.
 *
 * @param written on MICROTEL_LEAF_OK the payload size; on
 *                MICROTEL_LEAF_ERR_BUFFER_SMALL the size needed
 */
microtel_leaf_status_t microtel_leaf_internal_encode_upb(const microtel_leaf_internal_batch* batch,
                                                         const microtel_leaf_internal_sink* sink,
                                                         void* scratch,
                                                         size_t scratch_size,
                                                         size_t* written);

/**
 * @brief The wire backend's trace request (backend_wire_trace.c, ICP 0051);
 *        same contract, `scratch` unused. On MICROTEL_LEAF_ERR_BUFFER_SMALL
 *        it has written nothing to the buffer.
 */
microtel_leaf_status_t microtel_leaf_internal_encode_wire(const microtel_leaf_internal_batch* batch,
                                                          const microtel_leaf_internal_sink* sink,
                                                          void* scratch,
                                                          size_t scratch_size,
                                                          size_t* written);

/**
 * @brief Test-only: forwards to the backend selected at run time
 *        (tests/leaf/dual/). Defined only in `microtel_leaf_dual`, which links
 *        every backend for the byte-identity comparison (§7.2); no shipped
 *        build contains it.
 */
microtel_leaf_status_t microtel_leaf_internal_encode_dual(const microtel_leaf_internal_batch* batch,
                                                          const microtel_leaf_internal_sink* sink,
                                                          void* scratch,
                                                          size_t scratch_size,
                                                          size_t* written);

/**
 * @brief Each backend's metrics request (backend_<b>_metrics.c, and the
 *        test-only dual one), defined when metrics are on: the trace entry
 *        point's contract, for an ExportMetricsServiceRequest. The metrics
 *        core (leaf_metrics.c) names its backend's as
 *        MICROTEL_LEAF_BACKEND_ENCODE with `_metrics` appended.
 */
microtel_leaf_status_t microtel_leaf_internal_encode_upb_metrics(
    const microtel_leaf_internal_metrics_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written);

microtel_leaf_status_t microtel_leaf_internal_encode_wire_metrics(
    const microtel_leaf_internal_metrics_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written);

microtel_leaf_status_t microtel_leaf_internal_encode_dual_metrics(
    const microtel_leaf_internal_metrics_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written);

/**
 * @brief Each backend's logs request (backend_<b>_logs.c, and the test-only
 *        dual one), defined when logs are on: the trace entry point's
 *        contract, for an ExportLogsServiceRequest. The logs core (leaf_logs.c)
 *        names its backend's as MICROTEL_LEAF_BACKEND_ENCODE with `_logs`
 *        appended.
 */
microtel_leaf_status_t microtel_leaf_internal_encode_upb_logs(
    const microtel_leaf_internal_logs_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written);

microtel_leaf_status_t microtel_leaf_internal_encode_wire_logs(
    const microtel_leaf_internal_logs_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written);

microtel_leaf_status_t microtel_leaf_internal_encode_dual_logs(
    const microtel_leaf_internal_logs_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written);

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_INTERNAL_H */
