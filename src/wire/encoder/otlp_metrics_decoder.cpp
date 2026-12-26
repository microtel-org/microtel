// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LOCKED: upb headers are confined to src/wire/encoder/ (CLAUDE.md rule 13,
// docs/memory-model.md §3.1). The metrics half of the leaf receiver's
// decoding (ICP 0050): nothing upb-typed leaves this file.

#include "otlp_metrics_decoder.hpp"

#include "wire/encoder/upb_decode.hpp"

// upb C headers use flexible array members (C99/C11, not ISO C++).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb.h"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb_minitable.h"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "opentelemetry/proto/metrics/v1/metrics.upb.h"
#include "opentelemetry/proto/resource/v1/resource.upb.h"
#include "upb/base/upcast.h"
#include "upb/mem/arena.h"
#include "upb/wire/decode.h"
#pragma GCC diagnostic pop

#include "microtel/attribute.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace microtel::wire
{
namespace
{

using upb_decode::ConvertAttributes;
using upb_decode::CountingArena;
using upb_decode::FailureFor;
using upb_decode::ToString;
using upb_decode::ToTime;
using upb_decode::UpbKV;
using UpbResMet = opentelemetry_proto_metrics_v1_ResourceMetrics;
using UpbScopeMet = opentelemetry_proto_metrics_v1_ScopeMetrics;
using UpbMetric = opentelemetry_proto_metrics_v1_Metric;
using UpbNumberPoint = opentelemetry_proto_metrics_v1_NumberDataPoint;
using UpbHistPoint = opentelemetry_proto_metrics_v1_HistogramDataPoint;
using UpbExpPoint = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint;
using UpbExpBuckets = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_Buckets;
using UpbRequest = opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest;
using TimePoint = std::chrono::system_clock::time_point;

// ---------------------------------------------------------------------------
// Pieces every point type shares. Each returns false for what a MetricRecord
// cannot represent.
// ---------------------------------------------------------------------------

/// OTLP AggregationTemporality: DELTA = 1, CUMULATIVE = 2. UNSPECIFIED (0) and
/// anything else has no `AggregationTemporality`.
std::optional<internal::AggregationTemporality> ToTemporality(std::int32_t otlp) noexcept
{
    switch (otlp)
    {
        case opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_DELTA:
            return internal::AggregationTemporality::Delta;
        case opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE:
            return internal::AggregationTemporality::Cumulative;
        default:
            return std::nullopt;
    }
}

/// A point's attributes, whole: one `AttributeValue` cannot hold would merge
/// two series into one if it were dropped, so it refuses the point instead.
bool ConvertPointAttributes(const UpbKV* const* kvs, std::size_t n, std::vector<KeyValue>& out)
{
    return ConvertAttributes(kvs, n, out) == 0;
}

/// A point's start and time.
bool ConvertTimes(std::uint64_t start,
                  std::uint64_t time,
                  TimePoint& start_out,
                  TimePoint& time_out)
{
    const auto s = ToTime(start);
    const auto t = ToTime(time);
    if (!s.has_value() || !t.has_value())
    {
        return false;
    }
    start_out = *s;
    time_out = *t;
    return true;
}

template <typename T>
std::vector<T> CopyArray(const T* values, std::size_t n)
{
    return std::vector<T>(values, values + n);
}

// ---------------------------------------------------------------------------
// Points
// ---------------------------------------------------------------------------

bool ConvertNumberPoint(const UpbNumberPoint* p, internal::NumberPoint& out)
{
    switch (opentelemetry_proto_metrics_v1_NumberDataPoint_value_case(p))
    {
        case opentelemetry_proto_metrics_v1_NumberDataPoint_value_as_int:
            out.value = opentelemetry_proto_metrics_v1_NumberDataPoint_as_int(p);
            break;
        case opentelemetry_proto_metrics_v1_NumberDataPoint_value_as_double:
            out.value = opentelemetry_proto_metrics_v1_NumberDataPoint_as_double(p);
            break;
        default:
            return false;
    }
    std::size_t n_attrs = 0;
    const UpbKV* const* attrs =
        opentelemetry_proto_metrics_v1_NumberDataPoint_attributes(p, &n_attrs);
    return ConvertTimes(opentelemetry_proto_metrics_v1_NumberDataPoint_start_time_unix_nano(p),
                        opentelemetry_proto_metrics_v1_NumberDataPoint_time_unix_nano(p),
                        out.start_time,
                        out.time) &&
           ConvertPointAttributes(attrs, n_attrs, out.attributes);
}

bool ConvertHistogramPoint(const UpbHistPoint* p, internal::HistogramPoint& out)
{
    out.count = opentelemetry_proto_metrics_v1_HistogramDataPoint_count(p);
    out.sum = opentelemetry_proto_metrics_v1_HistogramDataPoint_sum(p);
    if (opentelemetry_proto_metrics_v1_HistogramDataPoint_has_min(p))
    {
        out.min = opentelemetry_proto_metrics_v1_HistogramDataPoint_min(p);
    }
    if (opentelemetry_proto_metrics_v1_HistogramDataPoint_has_max(p))
    {
        out.max = opentelemetry_proto_metrics_v1_HistogramDataPoint_max(p);
    }
    std::size_t n = 0;
    const std::uint64_t* counts =
        opentelemetry_proto_metrics_v1_HistogramDataPoint_bucket_counts(p, &n);
    out.bucket_counts = CopyArray(counts, n);
    const double* bounds = opentelemetry_proto_metrics_v1_HistogramDataPoint_explicit_bounds(p, &n);
    out.explicit_bounds = CopyArray(bounds, n);
    const UpbKV* const* attrs = opentelemetry_proto_metrics_v1_HistogramDataPoint_attributes(p, &n);
    return ConvertTimes(opentelemetry_proto_metrics_v1_HistogramDataPoint_start_time_unix_nano(p),
                        opentelemetry_proto_metrics_v1_HistogramDataPoint_time_unix_nano(p),
                        out.start_time,
                        out.time) &&
           ConvertPointAttributes(attrs, n, out.attributes);
}

internal::ExponentialHistogramBuckets ConvertBuckets(const UpbExpBuckets* b)
{
    if (b == nullptr)
    {
        return {};
    }
    std::size_t n = 0;
    const std::uint64_t* counts =
        opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_Buckets_bucket_counts(b, &n);
    return internal::ExponentialHistogramBuckets{
        .offset = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_Buckets_offset(b),
        .bucket_counts = CopyArray(counts, n)};
}

bool ConvertExponentialPoint(const UpbExpPoint* p, internal::ExponentialHistogramPoint& out)
{
    out.count = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_count(p);
    out.sum = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_sum(p);
    if (opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_has_min(p))
    {
        out.min = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_min(p);
    }
    if (opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_has_max(p))
    {
        out.max = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_max(p);
    }
    out.scale = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_scale(p);
    out.zero_count = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_zero_count(p);
    out.positive =
        ConvertBuckets(opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_positive(p));
    out.negative =
        ConvertBuckets(opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_negative(p));
    std::size_t n = 0;
    const UpbKV* const* attrs =
        opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_attributes(p, &n);
    return ConvertTimes(
               opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_start_time_unix_nano(p),
               opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_time_unix_nano(p),
               out.start_time,
               out.time) &&
           ConvertPointAttributes(attrs, n, out.attributes);
}

/// Every point of @p points through @p convert into @p out.
template <typename UpbPoint, typename Point, typename Convert>
bool ConvertPoints(const UpbPoint* const* points,
                   std::size_t n,
                   std::vector<Point>& out,
                   Convert convert)
{
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (!convert(points[i], out[i]))
        {
            return false;
        }
    }
    return true;
}

/// Every point of @p points that has a `sum` through @p convert into @p out;
/// one that has none is skipped and counted in @p unsummed.
template <typename UpbPoint, typename Point, typename HasSum, typename Convert>
bool ConvertSummedPoints(const UpbPoint* const* points,
                         std::size_t n,
                         std::vector<Point>& out,
                         std::uint64_t& unsummed,
                         HasSum has_sum,
                         Convert convert)
{
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (!has_sum(points[i]))
        {
            ++unsummed;
            continue;
        }
        if (!convert(points[i], out.emplace_back()))
        {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Metrics: one per data case
// ---------------------------------------------------------------------------

std::optional<internal::MetricData> ConvertSum(const UpbMetric* m)
{
    const auto* const sum = opentelemetry_proto_metrics_v1_Metric_sum(m);
    const auto temporality =
        ToTemporality(opentelemetry_proto_metrics_v1_Sum_aggregation_temporality(sum));
    if (!temporality.has_value())
    {
        return std::nullopt;
    }
    internal::SumData data{.temporality = *temporality,
                           .is_monotonic = opentelemetry_proto_metrics_v1_Sum_is_monotonic(sum),
                           .points = {}};
    std::size_t n = 0;
    const UpbNumberPoint* const* points = opentelemetry_proto_metrics_v1_Sum_data_points(sum, &n);
    if (!ConvertPoints(points, n, data.points, ConvertNumberPoint))
    {
        return std::nullopt;
    }
    return data;
}

std::optional<internal::MetricData> ConvertGauge(const UpbMetric* m)
{
    internal::GaugeData data;
    std::size_t n = 0;
    const UpbNumberPoint* const* points = opentelemetry_proto_metrics_v1_Gauge_data_points(
        opentelemetry_proto_metrics_v1_Metric_gauge(m), &n);
    if (!ConvertPoints(points, n, data.points, ConvertNumberPoint))
    {
        return std::nullopt;
    }
    return data;
}

std::optional<internal::MetricData> ConvertHistogram(const UpbMetric* m, std::uint64_t& unsummed)
{
    const auto* const h = opentelemetry_proto_metrics_v1_Metric_histogram(m);
    const auto temporality =
        ToTemporality(opentelemetry_proto_metrics_v1_Histogram_aggregation_temporality(h));
    if (!temporality.has_value())
    {
        return std::nullopt;
    }
    internal::HistogramData data{.temporality = *temporality, .points = {}};
    std::size_t n = 0;
    const UpbHistPoint* const* points = opentelemetry_proto_metrics_v1_Histogram_data_points(h, &n);
    if (!ConvertSummedPoints(points,
                             n,
                             data.points,
                             unsummed,
                             opentelemetry_proto_metrics_v1_HistogramDataPoint_has_sum,
                             ConvertHistogramPoint))
    {
        return std::nullopt;
    }
    return data;
}

std::optional<internal::MetricData> ConvertExponential(const UpbMetric* m, std::uint64_t& unsummed)
{
    const auto* const e = opentelemetry_proto_metrics_v1_Metric_exponential_histogram(m);
    const auto temporality = ToTemporality(
        opentelemetry_proto_metrics_v1_ExponentialHistogram_aggregation_temporality(e));
    if (!temporality.has_value())
    {
        return std::nullopt;
    }
    internal::ExponentialHistogramData data{.temporality = *temporality, .points = {}};
    std::size_t n = 0;
    const UpbExpPoint* const* points =
        opentelemetry_proto_metrics_v1_ExponentialHistogram_data_points(e, &n);
    if (!ConvertSummedPoints(points,
                             n,
                             data.points,
                             unsummed,
                             opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_has_sum,
                             ConvertExponentialPoint))
    {
        return std::nullopt;
    }
    return data;
}

/// The data of @p m; nullopt for a metric with none. Histogram points with no
/// sum are counted in @p unsummed.
std::optional<internal::MetricData> ConvertData(const UpbMetric* m, std::uint64_t& unsummed)
{
    switch (opentelemetry_proto_metrics_v1_Metric_data_case(m))
    {
        case opentelemetry_proto_metrics_v1_Metric_data_sum:
            return ConvertSum(m);
        case opentelemetry_proto_metrics_v1_Metric_data_gauge:
            return ConvertGauge(m);
        case opentelemetry_proto_metrics_v1_Metric_data_histogram:
            return ConvertHistogram(m, unsummed);
        case opentelemetry_proto_metrics_v1_Metric_data_exponential_histogram:
            return ConvertExponential(m, unsummed);
        default:
            return std::nullopt;
    }
}

/// The data points of @p m, whatever its type; 0 for one with no data.
std::size_t PointsOf(const UpbMetric* m) noexcept
{
    std::size_t n = 0;
    switch (opentelemetry_proto_metrics_v1_Metric_data_case(m))
    {
        case opentelemetry_proto_metrics_v1_Metric_data_sum:
            (void)opentelemetry_proto_metrics_v1_Sum_data_points(
                opentelemetry_proto_metrics_v1_Metric_sum(m), &n);
            break;
        case opentelemetry_proto_metrics_v1_Metric_data_gauge:
            (void)opentelemetry_proto_metrics_v1_Gauge_data_points(
                opentelemetry_proto_metrics_v1_Metric_gauge(m), &n);
            break;
        case opentelemetry_proto_metrics_v1_Metric_data_histogram:
            (void)opentelemetry_proto_metrics_v1_Histogram_data_points(
                opentelemetry_proto_metrics_v1_Metric_histogram(m), &n);
            break;
        case opentelemetry_proto_metrics_v1_Metric_data_exponential_histogram:
            (void)opentelemetry_proto_metrics_v1_ExponentialHistogram_data_points(
                opentelemetry_proto_metrics_v1_Metric_exponential_histogram(m), &n);
            break;
        case opentelemetry_proto_metrics_v1_Metric_data_summary:
            (void)opentelemetry_proto_metrics_v1_Summary_data_points(
                opentelemetry_proto_metrics_v1_Metric_summary(m), &n);
            break;
        default:
            break;
    }
    return n;
}

bool ConvertScopeMetrics(const UpbScopeMet* sm, internal::DecodedResourceMetrics& out)
{
    internal::DecodedScopeMetrics scope_metrics;
    if (const auto* const scope = opentelemetry_proto_metrics_v1_ScopeMetrics_scope(sm);
        scope != nullptr)
    {
        scope_metrics.scope.name =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_name(scope));
        scope_metrics.scope.version =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_version(scope));
    }
    scope_metrics.scope.schema_url =
        ToString(opentelemetry_proto_metrics_v1_ScopeMetrics_schema_url(sm));
    std::size_t n = 0;
    const UpbMetric* const* metrics = opentelemetry_proto_metrics_v1_ScopeMetrics_metrics(sm, &n);
    for (std::size_t i = 0; i < n; ++i)
    {
        const std::size_t points = PointsOf(metrics[i]);
        if (opentelemetry_proto_metrics_v1_Metric_data_case(metrics[i]) ==
            opentelemetry_proto_metrics_v1_Metric_data_summary)
        {
            ++out.summary_metrics;
            out.summary_points += points;
            continue;
        }
        auto data = ConvertData(metrics[i], out.points_without_sum);
        if (!data.has_value())
        {
            return false;
        }
        if (points == 0)
        {
            // An idle instrument's: checked, but not stored, so what is
            // stored is bounded by the point limit.
            continue;
        }
        scope_metrics.metrics.push_back(internal::MetricRecord{
            .name = ToString(opentelemetry_proto_metrics_v1_Metric_name(metrics[i])),
            .description = ToString(opentelemetry_proto_metrics_v1_Metric_description(metrics[i])),
            .unit = ToString(opentelemetry_proto_metrics_v1_Metric_unit(metrics[i])),
            .data = std::move(*data)});
    }
    if (!scope_metrics.metrics.empty())
    {
        out.scopes.push_back(std::move(scope_metrics));
    }
    return true;
}

bool ConvertResourceMetrics(const UpbResMet* rm, internal::DecodedResourceMetrics& out)
{
    if (const auto* const res = opentelemetry_proto_metrics_v1_ResourceMetrics_resource(rm);
        res != nullptr)
    {
        std::size_t n_attrs = 0;
        const UpbKV* const* attrs =
            opentelemetry_proto_resource_v1_Resource_attributes(res, &n_attrs);
        out.dropped_resource_attributes += ConvertAttributes(attrs, n_attrs, out.resource);
    }
    std::size_t n = 0;
    const UpbScopeMet* const* scopes =
        opentelemetry_proto_metrics_v1_ResourceMetrics_scope_metrics(rm, &n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (!ConvertScopeMetrics(scopes[i], out))
        {
            return false;
        }
    }
    return true;
}

/// Data points across one ScopeMetrics, `Summary` ones included.
std::size_t CountPoints(const UpbScopeMet* sm) noexcept
{
    std::size_t total = 0;
    std::size_t n = 0;
    const UpbMetric* const* metrics = opentelemetry_proto_metrics_v1_ScopeMetrics_metrics(sm, &n);
    for (std::size_t i = 0; i < n; ++i)
    {
        total += PointsOf(metrics[i]);
    }
    return total;
}

/// Data points across the whole request, `Summary` ones included, counted
/// before anything is copied out.
std::size_t CountPoints(const UpbResMet* const* rms, std::size_t n_rm) noexcept
{
    std::size_t total = 0;
    for (std::size_t i = 0; i < n_rm; ++i)
    {
        std::size_t n_sm = 0;
        const UpbScopeMet* const* scopes =
            opentelemetry_proto_metrics_v1_ResourceMetrics_scope_metrics(rms[i], &n_sm);
        for (std::size_t j = 0; j < n_sm; ++j)
        {
            total += CountPoints(scopes[j]);
        }
    }
    return total;
}

/// The body of `Decode`, in an arena the caller owns and can inspect after.
Expected<std::vector<internal::DecodedResourceMetrics>, internal::DecodeFailure> DecodeInArena(
    const CountingArena& arena,
    std::span<const std::byte> payload,
    const internal::MetricsDecodeLimits& limits)
{
    UpbRequest* const req =
        arena.Get() == nullptr
            ? nullptr
            : opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_new(arena.Get());
    if (req == nullptr)
    {
        return make_unexpected(internal::DecodeFailure::TooLarge);
    }
    const upb_DecodeStatus status = upb_Decode(
        reinterpret_cast<const char*>(payload.data()),
        payload.size(),
        UPB_UPCAST(req),
        &opentelemetry__proto__collector__metrics__v1__ExportMetricsServiceRequest_msg_init,
        nullptr,
        static_cast<int>(upb_DecodeOptions_MaxDepth(limits.max_depth)),
        arena.Get());
    if (status != kUpb_DecodeStatus_Ok)
    {
        return make_unexpected(FailureFor(status));
    }

    std::size_t n_rm = 0;
    const UpbResMet* const* rms =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_resource_metrics(
            req, &n_rm);
    // Each ResourceMetrics is stored, points or not, so their number is bounded
    // too: an empty one is two bytes on the wire (#640).
    if (n_rm > limits.max_points || CountPoints(rms, n_rm) > limits.max_points)
    {
        return make_unexpected(internal::DecodeFailure::TooLarge);
    }
    std::vector<internal::DecodedResourceMetrics> out(n_rm);
    for (std::size_t i = 0; i < n_rm; ++i)
    {
        if (!ConvertResourceMetrics(rms[i], out[i]))
        {
            return make_unexpected(internal::DecodeFailure::Malformed);
        }
    }
    return out;
}

}  // namespace

OtlpMetricsDecoder::OtlpMetricsDecoder(ArenaStats* observe) noexcept : m_observe(observe) {}

Expected<std::vector<internal::DecodedResourceMetrics>, internal::DecodeFailure>
OtlpMetricsDecoder::Decode(std::span<const std::byte> payload,
                           const internal::MetricsDecodeLimits& limits) const
{
    const CountingArena arena{limits.max_arena_bytes};
    auto result = DecodeInArena(arena, payload, limits);
    if (m_observe != nullptr)
    {
        *m_observe = ArenaStats{.used = arena.Used(), .cap = limits.max_arena_bytes};
    }
    return result;
}

}  // namespace microtel::wire
