/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The wire encoder backend's metrics request (docs/leaf-metrics-logs-design.md
 * §1.4, §2.3; ICP 0051): ExportMetricsServiceRequest, ResourceMetrics,
 * ScopeMetrics, Metric, Sum or Gauge, and NumberDataPoint, written with the
 * shared writers of backend_wire.c. Compiled when metrics are on.
 *
 * As the trace request (backend_wire_trace.c): one function per message, the
 * request's own lengths sized once before the first byte is written, each
 * metric and point sized again when it is emitted, nothing recursive.
 *
 * Byte identity with the upb backend: fields in ascending field-number order;
 * Resource and InstrumentationScope always present; `Metric.unit` only when
 * set and `description` never; `Sum.is_monotonic` only for a counter; the
 * timestamps omitted when 0; the point's value, a oneof, always written,
 * `as_int` as an sfixed64.
 *
 * Buffer mode sizes the whole request first. When it does not fit, nothing
 * is written to the buffer and MICROTEL_LEAF_ERR_BUFFER_SMALL reports the
 * size (ICP 0051 Decision 4).
 */

#include "backend_wire.h"

#if MICROTEL_LEAF_METRICS

#include <stddef.h>
#include <stdint.h>

/* ExportMetricsServiceRequest, ResourceMetrics, ScopeMetrics */
#define TAG_REQUEST_RESOURCE_METRICS TAG(1u, WT_LEN)
#define TAG_RM_RESOURCE TAG(1u, WT_LEN)
#define TAG_RM_SCOPE_METRICS TAG(2u, WT_LEN)
#define TAG_SM_SCOPE TAG(1u, WT_LEN)
#define TAG_SM_METRICS TAG(2u, WT_LEN)
/* Metric */
#define TAG_METRIC_NAME TAG(1u, WT_LEN)
#define TAG_METRIC_UNIT TAG(3u, WT_LEN)
#define TAG_METRIC_GAUGE TAG(5u, WT_LEN)
#define TAG_METRIC_SUM TAG(7u, WT_LEN)
/* Gauge and Sum */
#define TAG_DATA_POINTS TAG(1u, WT_LEN)
#define TAG_SUM_TEMPORALITY TAG(2u, WT_VARINT)
#define TAG_SUM_MONOTONIC TAG(3u, WT_VARINT)
/* NumberDataPoint (its attributes, field 7, are written by backend_wire.c) */
#define TAG_POINT_START TAG(2u, WT_I64)
#define TAG_POINT_TIME TAG(3u, WT_I64)
#define TAG_POINT_AS_DOUBLE TAG(4u, WT_I64)
#define TAG_POINT_AS_INT TAG(6u, WT_I64)

#define TEMPORALITY_CUMULATIVE 2u
#define VARINT_ONE_BYTE 1u

typedef microtel_leaf_internal_metrics_batch batch_t;
typedef microtel_leaf_internal_metric metric_t;
typedef microtel_leaf_internal_point point_t;
typedef microtel_leaf_internal_cursor cursor_t;

static int is_sum(const metric_t* m)
{
    return m->kind != MICROTEL_LEAF_METRIC_KIND_GAUGE;
}

/* ------------------------------------------------------------------------ */
/* Sizing                                                                   */
/* ------------------------------------------------------------------------ */

static size_t point_size(const point_t* p)
{
    return opt_fixed64_field(p->start_time_unix_nano) + opt_fixed64_field(p->time_unix_nano) +
           TAG_BYTES + FIXED64_BYTES + microtel_leaf_internal_wire_attrs_size(ATTRS_POINT, NULL, p);
}

/* The Sum or Gauge body: the points, then a Sum's temporality and, for a
 * counter, is_monotonic. */
static size_t data_size(const batch_t* b, const metric_t* m)
{
    cursor_t c = {0u, 0u};
    point_t p;
    size_t n = 0u;
    while (microtel_leaf_internal_next_point(b, m, &c, &p))
    {
        n += microtel_leaf_internal_wire_len_field(point_size(&p));
    }
    if (is_sum(m))
    {
        n += TAG_BYTES + VARINT_ONE_BYTE;
        n += m->kind == MICROTEL_LEAF_METRIC_KIND_COUNTER ? TAG_BYTES + VARINT_ONE_BYTE : 0u;
    }
    return n;
}

static size_t metric_size(const batch_t* b, const metric_t* m)
{
    return opt_len_field(m->name_len) + opt_len_field(m->unit_len) +
           microtel_leaf_internal_wire_len_field(data_size(b, m));
}

/* Every metric as repeated Metric fields. */
static size_t metrics_size(const batch_t* b)
{
    cursor_t c = {0u, 0u};
    metric_t m;
    size_t n = 0u;
    while (microtel_leaf_internal_next_metric(b, &c, &m))
    {
        n += microtel_leaf_internal_wire_len_field(metric_size(b, &m));
    }
    return n;
}

/* ------------------------------------------------------------------------ */
/* Emitting                                                                 */
/* ------------------------------------------------------------------------ */

static void emit_point(wire_out* out, const point_t* p)
{
    microtel_leaf_internal_wire_put_varint_field(out, TAG_DATA_POINTS, point_size(p));
    put_opt_fixed64_field(out, TAG_POINT_START, p->start_time_unix_nano);
    put_opt_fixed64_field(out, TAG_POINT_TIME, p->time_unix_nano);
    microtel_leaf_internal_wire_put_fixed64_field(
        out, p->is_double ? TAG_POINT_AS_DOUBLE : TAG_POINT_AS_INT, p->value);
    microtel_leaf_internal_wire_emit_attrs(out, ATTRS_POINT, NULL, p);
}

static void emit_metric(wire_out* out, const batch_t* b, const metric_t* m)
{
    cursor_t c = {0u, 0u};
    point_t p;
    microtel_leaf_internal_wire_put_varint_field(out, TAG_SM_METRICS, metric_size(b, m));
    put_opt_len_field(out, TAG_METRIC_NAME, m->name, m->name_len);
    put_opt_len_field(out, TAG_METRIC_UNIT, m->unit, m->unit_len);
    microtel_leaf_internal_wire_put_varint_field(
        out, is_sum(m) ? TAG_METRIC_SUM : TAG_METRIC_GAUGE, data_size(b, m));
    while (!out->failed && microtel_leaf_internal_next_point(b, m, &c, &p))
    {
        emit_point(out, &p);
    }
    if (is_sum(m))
    {
        microtel_leaf_internal_wire_put_varint_field(
            out, TAG_SUM_TEMPORALITY, TEMPORALITY_CUMULATIVE);
        put_opt_varint_field(
            out, TAG_SUM_MONOTONIC, m->kind == MICROTEL_LEAF_METRIC_KIND_COUNTER ? 1u : 0u);
    }
}

static void emit_metrics(wire_out* out, const batch_t* b)
{
    cursor_t c = {0u, 0u};
    metric_t m;
    while (!out->failed && microtel_leaf_internal_next_metric(b, &c, &m))
    {
        emit_metric(out, b, &m);
    }
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                              */
/* ------------------------------------------------------------------------ */

microtel_leaf_status_t microtel_leaf_internal_encode_wire_metrics(
    const microtel_leaf_internal_metrics_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written)
{
    const size_t resource_len =
        microtel_leaf_internal_wire_attrs_size(ATTRS_METRICS_RESOURCE, NULL, batch);
    const size_t scope_len = metrics_scope_size(batch);
    const size_t scope_metrics_len =
        microtel_leaf_internal_wire_len_field(scope_len) + metrics_size(batch);
    const size_t resource_metrics_len = microtel_leaf_internal_wire_len_field(resource_len) +
                                        microtel_leaf_internal_wire_len_field(scope_metrics_len);
    const size_t total = microtel_leaf_internal_wire_len_field(resource_metrics_len);
    wire_out out;
    (void)scratch;
    (void)scratch_size;
    *written = 0u;
    if (sink->write == NULL && total > sink->cap)
    {
        *written = total;
        return MICROTEL_LEAF_ERR_BUFFER_SMALL;
    }
    out.next = sink->buf;
    out.sink = sink;
    out.failed = 0;
    microtel_leaf_internal_wire_put_varint_field(
        &out, TAG_REQUEST_RESOURCE_METRICS, resource_metrics_len);
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_RM_RESOURCE, resource_len);
    microtel_leaf_internal_wire_emit_attrs(&out, ATTRS_METRICS_RESOURCE, NULL, batch);
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_RM_SCOPE_METRICS, scope_metrics_len);
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_SM_SCOPE, scope_len);
    emit_metrics_scope(&out, batch);
    emit_metrics(&out, batch);
    if (out.failed)
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    *written = total;
    return MICROTEL_LEAF_OK;
}

#endif /* MICROTEL_LEAF_METRICS */
