/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The upb encoder backend's metrics request (docs/leaf-metrics-logs-design.md
 * §1.4, §2.3): builds the ExportMetricsServiceRequest with the generated
 * accessors under gen/ and the shared builders of backend_upb.c, and
 * serialises it. Compiled when metrics are on, so a build without metrics
 * includes no metrics accessor and references no metrics mini-table.
 *
 * Every double is set from its bit pattern (backend_upb.h): an x87 FPU would
 * quiet a signalling NaN passed as a double. A histogram's min, max and
 * bounds are int64s and its sum a uint64, converted only here, by
 * microtel_leaf_internal_double_bits and _u64_double_bits; its bounds are
 * copied into upb's packed array as bits, too.
 */

#include "leaf_internal.h"

#if MICROTEL_LEAF_METRICS

#include "backend_upb.h"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb.h"
#include "opentelemetry/proto/metrics/v1/metrics.upb.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef opentelemetry_proto_metrics_v1_NumberDataPoint point_msg;

/* NumberDataPoint.as_double; a point's double arrives as its 64-bit pattern. */
#define POINT_AS_DOUBLE_FIELD 4u
_Static_assert(sizeof(double) == sizeof(uint64_t), "as_double needs a 64-bit double");
typedef microtel_leaf_internal_metrics_batch batch_t;

static int build_point(const microtel_leaf_internal_point* p, point_msg* msg, upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    int ok = msg != NULL;
    if (!ok)
    {
        return 0;
    }
    opentelemetry_proto_metrics_v1_NumberDataPoint_set_start_time_unix_nano(
        msg, p->start_time_unix_nano);
    opentelemetry_proto_metrics_v1_NumberDataPoint_set_time_unix_nano(msg, p->time_unix_nano);
    if (p->is_double)
    {
        /* By its bits (backend_upb.h): an x87 FPU would quiet a signalling
         * NaN passed as a double. */
        ok = microtel_leaf_internal_upb_set_double_bits(
            (upb_Message*)msg,
            &opentelemetry__proto__metrics__v1__NumberDataPoint_msg_init,
            POINT_AS_DOUBLE_FIELD,
            p->value);
    }
    else
    {
        opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_int(msg, (int64_t)p->value);
    }
    while (ok && microtel_leaf_internal_next_point_attr(p, &c, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_metrics_v1_NumberDataPoint_add_attributes(msg, arena), &kv, arena);
    }
    return ok;
}

/* A counter or up-down counter: a cumulative Sum. */
static int build_sum(const batch_t* b,
                     const microtel_leaf_internal_metric* m,
                     opentelemetry_proto_metrics_v1_Metric* metric,
                     upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_point p;
    opentelemetry_proto_metrics_v1_Sum* sum =
        opentelemetry_proto_metrics_v1_Metric_mutable_sum(metric, arena);
    int ok = sum != NULL;
    if (ok)
    {
        opentelemetry_proto_metrics_v1_Sum_set_aggregation_temporality(
            sum, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE);
        opentelemetry_proto_metrics_v1_Sum_set_is_monotonic(
            sum, m->kind == MICROTEL_LEAF_METRIC_KIND_COUNTER);
    }
    while (ok && microtel_leaf_internal_next_point(b, m, &c, &p))
    {
        ok = build_point(&p, opentelemetry_proto_metrics_v1_Sum_add_data_points(sum, arena), arena);
    }
    return ok;
}

#if MICROTEL_LEAF_METRIC_HISTOGRAM
typedef opentelemetry_proto_metrics_v1_HistogramDataPoint histogram_point_msg;

/* HistogramDataPoint's optional doubles. */
#define HPOINT_SUM_FIELD 5u
#define HPOINT_MIN_FIELD 11u
#define HPOINT_MAX_FIELD 12u

/* A double field, from its bits. */
static int set_histogram_double(histogram_point_msg* msg, uint32_t field, uint64_t bits)
{
    return microtel_leaf_internal_upb_set_double_bits(
        (upb_Message*)msg,
        &opentelemetry__proto__metrics__v1__HistogramDataPoint_msg_init,
        field,
        bits);
}

/* The packed bucket counts and bounds. */
static int set_buckets(const microtel_leaf_internal_histogram* h,
                       histogram_point_msg* msg,
                       upb_Arena* arena)
{
    uint64_t* counts = opentelemetry_proto_metrics_v1_HistogramDataPoint_resize_bucket_counts(
        msg, h->bucket_count, arena);
    double* bounds = opentelemetry_proto_metrics_v1_HistogramDataPoint_resize_explicit_bounds(
        msg, h->bucket_count - 1u, arena);
    size_t i;
    uint64_t bits;
    if (counts == NULL || bounds == NULL)
    {
        return 0;
    }
    for (i = 0u; i < h->bucket_count; ++i)
    {
        counts[i] = microtel_leaf_internal_histogram_bucket(h, i);
    }
    for (i = 0u; i + 1u < h->bucket_count; ++i)
    {
        bits = microtel_leaf_internal_double_bits(h->bounds[i]);
        memcpy(&bounds[i], &bits, sizeof(bits));
    }
    return 1;
}

static int build_histogram_point(const batch_t* b,
                                 const microtel_leaf_internal_metric* m,
                                 const microtel_leaf_internal_point* p,
                                 histogram_point_msg* msg,
                                 upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_histogram h;
    microtel_leaf_kv_t kv;
    int ok = msg != NULL;
    if (!ok)
    {
        return 0;
    }
    microtel_leaf_internal_point_histogram(b, m, p, &h);
    opentelemetry_proto_metrics_v1_HistogramDataPoint_set_start_time_unix_nano(
        msg, p->start_time_unix_nano);
    opentelemetry_proto_metrics_v1_HistogramDataPoint_set_time_unix_nano(msg, p->time_unix_nano);
    opentelemetry_proto_metrics_v1_HistogramDataPoint_set_count(
        msg, microtel_leaf_internal_histogram_count(&h));
    ok = set_histogram_double(
             msg, HPOINT_SUM_FIELD, microtel_leaf_internal_u64_double_bits(p->value)) &&
         set_histogram_double(
             msg,
             HPOINT_MIN_FIELD,
             microtel_leaf_internal_double_bits(microtel_leaf_internal_histogram_min(&h))) &&
         set_histogram_double(
             msg,
             HPOINT_MAX_FIELD,
             microtel_leaf_internal_double_bits(microtel_leaf_internal_histogram_max(&h))) &&
         set_buckets(&h, msg, arena);
    while (ok && microtel_leaf_internal_next_point_attr(p, &c, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_metrics_v1_HistogramDataPoint_add_attributes(msg, arena),
            &kv,
            arena);
    }
    return ok;
}

/* A histogram: a cumulative Histogram. */
static int build_histogram(const batch_t* b,
                           const microtel_leaf_internal_metric* m,
                           opentelemetry_proto_metrics_v1_Metric* metric,
                           upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_point p;
    opentelemetry_proto_metrics_v1_Histogram* histogram =
        opentelemetry_proto_metrics_v1_Metric_mutable_histogram(metric, arena);
    int ok = histogram != NULL;
    if (ok)
    {
        opentelemetry_proto_metrics_v1_Histogram_set_aggregation_temporality(
            histogram, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE);
    }
    while (ok && microtel_leaf_internal_next_point(b, m, &c, &p))
    {
        ok = build_histogram_point(
            b,
            m,
            &p,
            opentelemetry_proto_metrics_v1_Histogram_add_data_points(histogram, arena),
            arena);
    }
    return ok;
}
#endif

static int build_gauge(const batch_t* b,
                       const microtel_leaf_internal_metric* m,
                       opentelemetry_proto_metrics_v1_Metric* metric,
                       upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_point p;
    opentelemetry_proto_metrics_v1_Gauge* gauge =
        opentelemetry_proto_metrics_v1_Metric_mutable_gauge(metric, arena);
    int ok = gauge != NULL;
    while (ok && microtel_leaf_internal_next_point(b, m, &c, &p))
    {
        ok = build_point(
            &p, opentelemetry_proto_metrics_v1_Gauge_add_data_points(gauge, arena), arena);
    }
    return ok;
}

static int build_metric(const batch_t* b,
                        const microtel_leaf_internal_metric* m,
                        opentelemetry_proto_metrics_v1_ScopeMetrics* sm,
                        upb_Arena* arena)
{
    opentelemetry_proto_metrics_v1_Metric* metric =
        opentelemetry_proto_metrics_v1_ScopeMetrics_add_metrics(sm, arena);
    if (metric == NULL)
    {
        return 0;
    }
    opentelemetry_proto_metrics_v1_Metric_set_name(metric, view(m->name, m->name_len));
    if (m->unit_len > 0u)
    {
        opentelemetry_proto_metrics_v1_Metric_set_unit(metric, view(m->unit, m->unit_len));
    }
    if (m->kind == MICROTEL_LEAF_METRIC_KIND_GAUGE)
    {
        return build_gauge(b, m, metric, arena);
    }
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    if (m->kind == MICROTEL_LEAF_METRIC_KIND_HISTOGRAM)
    {
        return build_histogram(b, m, metric, arena);
    }
#endif
    return build_sum(b, m, metric, arena);
}

static int build_resource(const batch_t* b,
                          opentelemetry_proto_resource_v1_Resource* res,
                          upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    int ok = res != NULL;
    while (ok && microtel_leaf_internal_next_metrics_resource_attr(b, &c, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_resource_v1_Resource_add_attributes(res, arena), &kv, arena);
    }
    return ok;
}

static int build_scope_metrics(const batch_t* b,
                               opentelemetry_proto_metrics_v1_ResourceMetrics* rm,
                               upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_metric m;
    opentelemetry_proto_common_v1_InstrumentationScope* scope = NULL;
    opentelemetry_proto_metrics_v1_ScopeMetrics* sm =
        opentelemetry_proto_metrics_v1_ResourceMetrics_add_scope_metrics(rm, arena);
    int ok;
    if (sm != NULL)
    {
        scope = opentelemetry_proto_metrics_v1_ScopeMetrics_mutable_scope(sm, arena);
    }
    ok = scope != NULL;
    if (ok)
    {
        opentelemetry_proto_common_v1_InstrumentationScope_set_name(
            scope, view(b->scope_name, b->scope_name_len));
        opentelemetry_proto_common_v1_InstrumentationScope_set_version(
            scope, view(b->scope_version, b->scope_version_len));
    }
    while (ok && microtel_leaf_internal_next_metric(b, &c, &m))
    {
        ok = build_metric(b, &m, sm, arena);
    }
    return ok;
}

/* Builds the request and encodes it into the arena. */
static microtel_leaf_status_t encode_request(const batch_t* b,
                                             upb_Arena* arena,
                                             char** bytes,
                                             size_t* size)
{
    opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest* req =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_new(arena);
    opentelemetry_proto_metrics_v1_ResourceMetrics* rm = NULL;
    if (req != NULL)
    {
        rm =
            opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_add_resource_metrics(
                req, arena);
    }
    if (rm == NULL ||
        !build_resource(
            b, opentelemetry_proto_metrics_v1_ResourceMetrics_mutable_resource(rm, arena), arena) ||
        !build_scope_metrics(b, rm, arena))
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    *bytes = opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_serialize(
        req, arena, size);
    return *bytes != NULL ? MICROTEL_LEAF_OK : MICROTEL_LEAF_ERR_ENCODE;
}

microtel_leaf_status_t microtel_leaf_internal_encode_upb_metrics(
    const microtel_leaf_internal_metrics_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written)
{
    char* bytes = NULL;
    size_t size = 0;
    microtel_leaf_status_t status;
    upb_Arena* arena = microtel_leaf_internal_upb_arena(scratch, scratch_size);
    *written = 0;
    if (arena == NULL)
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    status = encode_request(batch, arena, &bytes, &size);
    if (status == MICROTEL_LEAF_OK)
    {
        status = microtel_leaf_internal_upb_deliver(sink, bytes, size);
    }
    if (status == MICROTEL_LEAF_OK || status == MICROTEL_LEAF_ERR_BUFFER_SMALL)
    {
        *written = size;
    }
    upb_Arena_Free(arena);
    return status;
}

#endif /* MICROTEL_LEAF_METRICS */
