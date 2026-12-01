// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Decodes a leaf metrics payload (ExportMetricsServiceRequest) with upb into
// plain C++ values, as leaf_decode.hpp does for trace payloads. Test-only.

#pragma once

#include "leaf_decode.hpp"

// upb C headers use flexible array members — suppress the pedantic warning.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb.h"
#include "opentelemetry/proto/metrics/v1/metrics.upb.h"
#pragma GCC diagnostic pop

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace microtel::leaf_test
{

/// One NumberDataPoint. `has_int` / `has_double` say which value member was set.
struct DecodedPoint
{
    std::uint64_t start = 0;
    std::uint64_t time = 0;
    bool has_int = false;
    bool has_double = false;
    std::int64_t i = 0;
    double d = 0.0;
    std::vector<DecodedKv> attrs;
};

/// One HistogramDataPoint. `has_*` say which optional member was set; the
/// doubles are also kept as their bits, for byte-exact checks.
struct DecodedHistogramPoint
{
    std::uint64_t start = 0;
    std::uint64_t time = 0;
    std::uint64_t count = 0;
    bool has_sum = false;
    bool has_min = false;
    bool has_max = false;
    double sum = 0.0;
    double min = 0.0;
    double max = 0.0;
    std::uint32_t flags = 0;
    std::size_t exemplars = 0;
    std::vector<std::uint64_t> bucket_counts;
    std::vector<double> explicit_bounds;
    std::vector<DecodedKv> attrs;
};

/// One Metric. `is_sum` / `is_gauge` / `is_histogram` say which data member
/// was set.
struct DecodedMetric
{
    std::string name;
    std::string description;
    std::string unit;
    bool is_sum = false;
    bool is_gauge = false;
    bool is_histogram = false;
    bool is_monotonic = false;
    int temporality = 0;
    std::vector<DecodedPoint> points;
    std::vector<DecodedHistogramPoint> histogram_points;
};

struct DecodedMetricsPayload
{
    std::size_t resource_metrics_count = 0;
    bool has_resource = false;
    std::vector<DecodedKv> resource;
    std::size_t scope_metrics_count = 0;
    bool has_scope = false;
    std::string scope_name;
    std::string scope_version;
    std::vector<DecodedMetric> metrics;

    /// The resource attribute named `key`, if present.
    [[nodiscard]] std::optional<DecodedKv> ResourceAttr(const std::string& key) const
    {
        for (const auto& kv : resource)
        {
            if (kv.key == key)
            {
                return kv;
            }
        }
        return std::nullopt;
    }

    /// The integer value of the resource attribute named `key`, if present.
    [[nodiscard]] std::optional<std::int64_t> ResourceInt(const std::string& key) const
    {
        const auto kv = ResourceAttr(key);
        if (!kv.has_value())
        {
            return std::nullopt;
        }
        return kv->i;
    }

    /// The metric named `name`, if present.
    [[nodiscard]] const DecodedMetric* Metric(const std::string& name) const
    {
        for (const auto& m : metrics)
        {
            if (m.name == name)
            {
                return &m;
            }
        }
        return nullptr;
    }
};

inline DecodedPoint DecodePoint(const opentelemetry_proto_metrics_v1_NumberDataPoint* p)
{
    DecodedPoint out;
    out.start = opentelemetry_proto_metrics_v1_NumberDataPoint_start_time_unix_nano(p);
    out.time = opentelemetry_proto_metrics_v1_NumberDataPoint_time_unix_nano(p);
    out.has_int = opentelemetry_proto_metrics_v1_NumberDataPoint_has_as_int(p);
    out.has_double = opentelemetry_proto_metrics_v1_NumberDataPoint_has_as_double(p);
    out.i = opentelemetry_proto_metrics_v1_NumberDataPoint_as_int(p);
    out.d = opentelemetry_proto_metrics_v1_NumberDataPoint_as_double(p);
    std::size_t n = 0;
    const auto* attrs = opentelemetry_proto_metrics_v1_NumberDataPoint_attributes(p, &n);
    out.attrs = DecodeKvs(attrs, n);
    return out;
}

inline std::vector<DecodedPoint> DecodePoints(
    const opentelemetry_proto_metrics_v1_NumberDataPoint* const* points, std::size_t n)
{
    std::vector<DecodedPoint> out;
    for (std::size_t i = 0; i < n; ++i)
    {
        out.push_back(DecodePoint(points[i]));
    }
    return out;
}

inline DecodedHistogramPoint DecodeHistogramPoint(
    const opentelemetry_proto_metrics_v1_HistogramDataPoint* p)
{
    DecodedHistogramPoint out;
    out.start = opentelemetry_proto_metrics_v1_HistogramDataPoint_start_time_unix_nano(p);
    out.time = opentelemetry_proto_metrics_v1_HistogramDataPoint_time_unix_nano(p);
    out.count = opentelemetry_proto_metrics_v1_HistogramDataPoint_count(p);
    out.has_sum = opentelemetry_proto_metrics_v1_HistogramDataPoint_has_sum(p);
    out.has_min = opentelemetry_proto_metrics_v1_HistogramDataPoint_has_min(p);
    out.has_max = opentelemetry_proto_metrics_v1_HistogramDataPoint_has_max(p);
    out.sum = opentelemetry_proto_metrics_v1_HistogramDataPoint_sum(p);
    out.min = opentelemetry_proto_metrics_v1_HistogramDataPoint_min(p);
    out.max = opentelemetry_proto_metrics_v1_HistogramDataPoint_max(p);
    out.flags = opentelemetry_proto_metrics_v1_HistogramDataPoint_flags(p);
    // Each call that sets `n` on a line of its own: argument evaluation
    // order is unspecified (GCC goes right to left).
    std::size_t n = 0;
    (void)opentelemetry_proto_metrics_v1_HistogramDataPoint_exemplars(p, &n);
    out.exemplars = n;
    const std::uint64_t* counts =
        opentelemetry_proto_metrics_v1_HistogramDataPoint_bucket_counts(p, &n);
    out.bucket_counts.assign(counts, counts + n);
    const double* bounds = opentelemetry_proto_metrics_v1_HistogramDataPoint_explicit_bounds(p, &n);
    out.explicit_bounds.assign(bounds, bounds + n);
    const auto* attrs = opentelemetry_proto_metrics_v1_HistogramDataPoint_attributes(p, &n);
    out.attrs = DecodeKvs(attrs, n);
    return out;
}

inline DecodedMetric DecodeMetric(const opentelemetry_proto_metrics_v1_Metric* m)
{
    DecodedMetric out;
    out.name = ToString(opentelemetry_proto_metrics_v1_Metric_name(m));
    out.description = ToString(opentelemetry_proto_metrics_v1_Metric_description(m));
    out.unit = ToString(opentelemetry_proto_metrics_v1_Metric_unit(m));
    std::size_t n = 0;
    if (opentelemetry_proto_metrics_v1_Metric_has_sum(m))
    {
        const auto* sum = opentelemetry_proto_metrics_v1_Metric_sum(m);
        out.is_sum = true;
        out.is_monotonic = opentelemetry_proto_metrics_v1_Sum_is_monotonic(sum);
        out.temporality = opentelemetry_proto_metrics_v1_Sum_aggregation_temporality(sum);
        // The call that sets `n` first: the order in which a call's
        // arguments are evaluated is unspecified (GCC goes right to left).
        const auto* points = opentelemetry_proto_metrics_v1_Sum_data_points(sum, &n);
        out.points = DecodePoints(points, n);
    }
    if (opentelemetry_proto_metrics_v1_Metric_has_gauge(m))
    {
        const auto* gauge = opentelemetry_proto_metrics_v1_Metric_gauge(m);
        out.is_gauge = true;
        const auto* points = opentelemetry_proto_metrics_v1_Gauge_data_points(gauge, &n);
        out.points = DecodePoints(points, n);
    }
    if (opentelemetry_proto_metrics_v1_Metric_has_histogram(m))
    {
        const auto* histogram = opentelemetry_proto_metrics_v1_Metric_histogram(m);
        out.is_histogram = true;
        out.temporality =
            opentelemetry_proto_metrics_v1_Histogram_aggregation_temporality(histogram);
        const auto* points = opentelemetry_proto_metrics_v1_Histogram_data_points(histogram, &n);
        for (std::size_t i = 0; i < n; ++i)
        {
            out.histogram_points.push_back(DecodeHistogramPoint(points[i]));
        }
    }
    return out;
}

inline void DecodeScopeMetrics(const opentelemetry_proto_metrics_v1_ScopeMetrics* sm,
                               DecodedMetricsPayload& out)
{
    out.has_scope = opentelemetry_proto_metrics_v1_ScopeMetrics_has_scope(sm);
    if (out.has_scope)
    {
        const auto* sc = opentelemetry_proto_metrics_v1_ScopeMetrics_scope(sm);
        out.scope_name = ToString(opentelemetry_proto_common_v1_InstrumentationScope_name(sc));
        out.scope_version =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_version(sc));
    }
    std::size_t n = 0;
    const auto* metrics = opentelemetry_proto_metrics_v1_ScopeMetrics_metrics(sm, &n);
    for (std::size_t i = 0; i < n; ++i)
    {
        out.metrics.push_back(DecodeMetric(metrics[i]));
    }
}

/// Decodes `bytes`. Returns nullopt if upb rejects them.
inline std::optional<DecodedMetricsPayload> DecodeMetrics(const std::uint8_t* bytes,
                                                          std::size_t len)
{
    upb_Arena* arena = upb_Arena_New();
    const auto* req = opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_parse(
        reinterpret_cast<const char*>(bytes), len, arena);
    if (req == nullptr)
    {
        upb_Arena_Free(arena);
        return std::nullopt;
    }
    DecodedMetricsPayload out;
    std::size_t n = 0;
    const auto* rms =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_resource_metrics(req,
                                                                                              &n);
    out.resource_metrics_count = n;
    if (n > 0)
    {
        const auto* rm = rms[0];
        out.has_resource = opentelemetry_proto_metrics_v1_ResourceMetrics_has_resource(rm);
        if (out.has_resource)
        {
            std::size_t rn = 0;
            const auto* res = opentelemetry_proto_metrics_v1_ResourceMetrics_resource(rm);
            const auto* kvs = opentelemetry_proto_resource_v1_Resource_attributes(res, &rn);
            out.resource = DecodeKvs(kvs, rn);
        }
        std::size_t sn = 0;
        const auto* sms = opentelemetry_proto_metrics_v1_ResourceMetrics_scope_metrics(rm, &sn);
        out.scope_metrics_count = sn;
        if (sn > 0)
        {
            DecodeScopeMetrics(sms[0], out);
        }
    }
    upb_Arena_Free(arena);
    return out;
}

/// Decodes `bytes`, recording a test failure (and returning an empty payload)
/// if upb rejects them.
inline DecodedMetricsPayload DecodeMetricsOrFail(const std::uint8_t* bytes, std::size_t len)
{
    auto decoded = DecodeMetrics(bytes, len);
    if (!decoded.has_value())
    {
        ADD_FAILURE() << "upb rejected the metrics payload";
        return {};
    }
    return *decoded;
}

}  // namespace microtel::leaf_test
