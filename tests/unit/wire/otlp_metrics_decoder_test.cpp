// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// OtlpMetricsDecoder (docs/leaf-metrics-logs-design.md §4.1; ICP 0050): the
// upb decoder behind the leaf receiver's metrics ingest. Well-formed payloads
// come from the real OtlpEncoder, so a round trip checks the two agree, and
// from the leaf's own golden vectors; shapes the encoder cannot produce
// (Summary, a metric with no data, an unset temporality or value) are built
// with upb directly, which tests may include.

#include "wire/encoder/otlp_metrics_decoder.hpp"

#include "wire/encoder/otlp_encoder.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb.h"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "opentelemetry/proto/metrics/v1/metrics.upb.h"
#include "opentelemetry/proto/resource/v1/resource.upb.h"
#include "upb/mem/arena.h"
#pragma GCC diagnostic pop

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/resource.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtw = microtel::wire;

namespace
{

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kAddressSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kAddressSanitizer = true;
#else
constexpr bool kAddressSanitizer = false;
#endif
#else
constexpr bool kAddressSanitizer = false;
#endif

constexpr mti::MetricsDecodeLimits kGenerous{
    .max_points = 100000, .max_depth = 16, .max_arena_bytes = std::size_t{1} << 24U};

// The receiver's metrics decode arena cap, `kFactor * max_payload_bytes +
// kFloor` (design §4.1: re-measured for this schema, and pinned here). Measured
// against upb v29.4 when the decoder landed: the leaf's golden vectors fit the
// arena's 4 KiB stack block; the densest legitimate shapes below need up to
// ~11x their wire size beyond the 16 KiB floor (points carrying eight one-byte
// boolean attributes), ~9-10x for small gauges with array attributes and for
// exponential histograms. The trace decoder's 16x plus 16 KiB covers the worst
// with margin, so the two schemas share one cap.
constexpr std::size_t kFactor = 16;
constexpr std::size_t kFloor = std::size_t{16} * 1024U;

std::chrono::system_clock::time_point Ns(std::int64_t ns)
{
    return std::chrono::system_clock::time_point{std::chrono::nanoseconds{ns}};
}

std::vector<std::byte> Encode(std::vector<mti::MetricRecord> metrics,
                              std::vector<mt::KeyValue> resource = {})
{
    const mti::MetricBatchHandle batch{
        std::move(metrics),
        std::make_shared<const mt::Resource>(std::move(resource)),
        mti::InstrumentationScope{.name = "leaf-lib", .version = "0.1", .schema_url = "s://x"}};
    mtw::OtlpEncoder encoder;
    const auto payload = encoder.Encode(batch);
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

mti::NumberPoint IntPoint(std::int64_t v, std::vector<mt::KeyValue> attrs = {})
{
    return mti::NumberPoint{.attributes = std::move(attrs),
                            .start_time = Ns(100),
                            .time = Ns(200),
                            .value = v,
                            .exemplars = {}};
}

mti::MetricRecord Counter(std::string name, std::vector<mti::NumberPoint> points)
{
    return mti::MetricRecord{
        .name = std::move(name),
        .description = "",
        .unit = "1",
        .data = mti::SumData{.temporality = mti::AggregationTemporality::Cumulative,
                             .is_monotonic = true,
                             .points = std::move(points)}};
}

mti::HistogramPoint HistPoint(std::size_t bounds)
{
    mti::HistogramPoint p;
    p.start_time = Ns(100);
    p.time = Ns(200);
    p.count = bounds + 1;
    p.sum = 12.5;
    p.min = 1.0;
    p.max = 9.0;
    for (std::size_t i = 0; i < bounds; ++i)
    {
        p.explicit_bounds.push_back(static_cast<double>(i) * 10.0);
        p.bucket_counts.push_back(1);
    }
    p.bucket_counts.push_back(1);
    return p;
}

mt::Expected<std::vector<mti::DecodedResourceMetrics>, mti::DecodeFailure> Decode(
    const std::vector<std::byte>& bytes, const mti::MetricsDecodeLimits& limits = kGenerous)
{
    const mtw::OtlpMetricsDecoder decoder;
    return decoder.Decode(bytes, limits);
}

mti::DecodeFailure FailureOf(const std::vector<std::byte>& bytes,
                             const mti::MetricsDecodeLimits& limits = kGenerous)
{
    const auto r = Decode(bytes, limits);
    EXPECT_FALSE(r.has_value());
    return r.has_value() ? mti::DecodeFailure::Malformed : r.error();
}

// ---------------------------------------------------------------------------
// upb builders for shapes the encoder never emits
// ---------------------------------------------------------------------------

using UpbMetric = opentelemetry_proto_metrics_v1_Metric;
using UpbResource = opentelemetry_proto_resource_v1_Resource;

upb_StringView View(const char* s)
{
    return upb_StringView_FromString(s);
}

/// Builds a one-metric request with upb and hands the metric and Resource to
/// @p mutate before serialising.
std::vector<std::byte> Build(
    const std::function<void(UpbMetric*, UpbResource*, upb_Arena*)>& mutate)
{
    upb_Arena* const arena = upb_Arena_New();
    auto* const req =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_new(arena);
    auto* const rm =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_add_resource_metrics(
            req, arena);
    auto* const res = opentelemetry_proto_metrics_v1_ResourceMetrics_mutable_resource(rm, arena);
    auto* const sm = opentelemetry_proto_metrics_v1_ResourceMetrics_add_scope_metrics(rm, arena);
    auto* const metric = opentelemetry_proto_metrics_v1_ScopeMetrics_add_metrics(sm, arena);
    opentelemetry_proto_metrics_v1_Metric_set_name(metric, View("m"));
    mutate(metric, res, arena);
    std::size_t len = 0;
    const char* const buf =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_serialize(
            req, arena, &len);
    std::vector<std::byte> out(len);
    for (std::size_t i = 0; i < len; ++i)
    {
        out[i] = static_cast<std::byte>(buf[i]);
    }
    upb_Arena_Free(arena);
    return out;
}

opentelemetry_proto_metrics_v1_NumberDataPoint* AddSumPoint(UpbMetric* metric,
                                                            std::int32_t temporality,
                                                            upb_Arena* arena)
{
    auto* const sum = opentelemetry_proto_metrics_v1_Metric_mutable_sum(metric, arena);
    opentelemetry_proto_metrics_v1_Sum_set_aggregation_temporality(sum, temporality);
    auto* const p = opentelemetry_proto_metrics_v1_Sum_add_data_points(sum, arena);
    opentelemetry_proto_metrics_v1_NumberDataPoint_set_time_unix_nano(p, 200);
    return p;
}

void AddKvlist(opentelemetry_proto_common_v1_KeyValue* kv, upb_Arena* arena)
{
    opentelemetry_proto_common_v1_KeyValue_set_key(kv, View("nested"));
    auto* const v = opentelemetry_proto_common_v1_KeyValue_mutable_value(kv, arena);
    (void)opentelemetry_proto_common_v1_AnyValue_mutable_kvlist_value(v, arena);
}

std::vector<std::byte> ReadFile(const std::filesystem::path& path)
{
    const std::ifstream in{path, std::ios::binary};
    const std::vector<char> chars{std::istreambuf_iterator<char>{in.rdbuf()},
                                  std::istreambuf_iterator<char>{}};
    std::vector<std::byte> out(chars.size());
    for (std::size_t i = 0; i < chars.size(); ++i)
    {
        out[i] = static_cast<std::byte>(chars[i]);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Round trips
// ---------------------------------------------------------------------------

TEST(OtlpMetricsDecoderTest, ASumRoundTripsThroughTheEncoder)
{
    const auto bytes = Encode({Counter("requests", {IntPoint(7, {{.key = "k", .value = "v"}})})},
                              {{.key = "service.name", .value = "leaf"},
                               {.key = "microtel.leaf.proto", .value = std::int64_t{2}}});
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(r->size(), 1U);
    const auto& rm = r->front();
    ASSERT_EQ(rm.resource.size(), 2U);
    EXPECT_EQ(rm.resource[1].key, "microtel.leaf.proto");
    ASSERT_EQ(rm.scopes.size(), 1U);
    EXPECT_EQ(rm.scopes[0].scope.name, "leaf-lib");
    EXPECT_EQ(rm.scopes[0].scope.version, "0.1");
    EXPECT_EQ(rm.scopes[0].scope.schema_url, "s://x");
    ASSERT_EQ(rm.scopes[0].metrics.size(), 1U);
    const auto& m = rm.scopes[0].metrics[0];
    EXPECT_EQ(m.name, "requests");
    EXPECT_EQ(m.unit, "1");
    const auto* const sum = std::get_if<mti::SumData>(&m.data);
    ASSERT_NE(sum, nullptr);
    EXPECT_EQ(sum->temporality, mti::AggregationTemporality::Cumulative);
    EXPECT_TRUE(sum->is_monotonic);
    ASSERT_EQ(sum->points.size(), 1U);
    EXPECT_EQ(sum->points[0].start_time, Ns(100));
    EXPECT_EQ(sum->points[0].time, Ns(200));
    EXPECT_EQ(sum->points[0].value, mti::MetricValue{std::int64_t{7}});
    ASSERT_EQ(sum->points[0].attributes.size(), 1U);
    EXPECT_EQ(sum->points[0].attributes[0].key, "k");
    EXPECT_EQ(rm.summary_metrics, 0U);
    EXPECT_EQ(rm.dropped_resource_attributes, 0U);
}

TEST(OtlpMetricsDecoderTest, AGaugeAndADeltaSumRoundTrip)
{
    mti::NumberPoint g = IntPoint(0);
    g.value = 2.5;
    auto delta = Counter("d", {IntPoint(-3)});
    std::get<mti::SumData>(delta.data).temporality = mti::AggregationTemporality::Delta;
    std::get<mti::SumData>(delta.data).is_monotonic = false;
    const auto bytes = Encode({mti::MetricRecord{.name = "temp",
                                                 .description = "d",
                                                 .unit = "C",
                                                 .data = mti::GaugeData{.points = {g}}},
                               delta});
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    const auto& metrics = r->front().scopes.front().metrics;
    ASSERT_EQ(metrics.size(), 2U);
    EXPECT_EQ(metrics[0].description, "d");
    const auto* const gauge = std::get_if<mti::GaugeData>(&metrics[0].data);
    ASSERT_NE(gauge, nullptr);
    EXPECT_EQ(gauge->points.at(0).value, mti::MetricValue{2.5});
    const auto* const sum = std::get_if<mti::SumData>(&metrics[1].data);
    ASSERT_NE(sum, nullptr);
    EXPECT_EQ(sum->temporality, mti::AggregationTemporality::Delta);
    EXPECT_FALSE(sum->is_monotonic);
    EXPECT_EQ(sum->points.at(0).value, mti::MetricValue{std::int64_t{-3}});
}

TEST(OtlpMetricsDecoderTest, AHistogramRoundTrips)
{
    const auto bytes = Encode({mti::MetricRecord{
        .name = "lat",
        .description = "",
        .unit = "ms",
        .data = mti::HistogramData{.temporality = mti::AggregationTemporality::Cumulative,
                                   .points = {HistPoint(3)}}}});
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    const auto* const h =
        std::get_if<mti::HistogramData>(&r->front().scopes.front().metrics.front().data);
    ASSERT_NE(h, nullptr);
    EXPECT_EQ(h->temporality, mti::AggregationTemporality::Cumulative);
    const auto& p = h->points.at(0);
    EXPECT_EQ(p.count, 4U);
    EXPECT_EQ(p.sum, 12.5);
    EXPECT_EQ(p.min, 1.0);
    EXPECT_EQ(p.max, 9.0);
    EXPECT_EQ(p.explicit_bounds, (std::vector<double>{0.0, 10.0, 20.0}));
    EXPECT_EQ(p.bucket_counts, (std::vector<std::uint64_t>{1, 1, 1, 1}));
}

TEST(OtlpMetricsDecoderTest, AnExponentialHistogramRoundTrips)
{
    mti::ExponentialHistogramPoint p;
    p.start_time = Ns(100);
    p.time = Ns(200);
    p.count = 5;
    p.sum = 3.0;
    p.min = 0.5;
    p.max = 2.0;
    p.scale = -2;
    p.zero_count = 1;
    p.positive = {.offset = -1, .bucket_counts = {1, 2}};
    p.negative = {.offset = 3, .bucket_counts = {1}};
    const auto bytes = Encode(
        {mti::MetricRecord{.name = "e",
                           .description = "",
                           .unit = "",
                           .data = mti::ExponentialHistogramData{
                               .temporality = mti::AggregationTemporality::Delta, .points = {p}}}});
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    const auto* const e =
        std::get_if<mti::ExponentialHistogramData>(&r->front().scopes.front().metrics.front().data);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->temporality, mti::AggregationTemporality::Delta);
    const auto& q = e->points.at(0);
    EXPECT_EQ(q.count, 5U);
    EXPECT_EQ(q.sum, 3.0);
    EXPECT_EQ(q.min, 0.5);
    EXPECT_EQ(q.max, 2.0);
    EXPECT_EQ(q.scale, -2);
    EXPECT_EQ(q.zero_count, 1U);
    EXPECT_EQ(q.positive.offset, -1);
    EXPECT_EQ(q.positive.bucket_counts, (std::vector<std::uint64_t>{1, 2}));
    EXPECT_EQ(q.negative.offset, 3);
    EXPECT_EQ(q.negative.bucket_counts, (std::vector<std::uint64_t>{1}));
}

// ---------------------------------------------------------------------------
// What a MetricRecord cannot represent
// ---------------------------------------------------------------------------

TEST(OtlpMetricsDecoderTest, ASummaryIsCountedAndSkipped)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const summary =
                opentelemetry_proto_metrics_v1_Metric_mutable_summary(metric, arena);
            (void)opentelemetry_proto_metrics_v1_Summary_add_data_points(summary, arena);
            (void)opentelemetry_proto_metrics_v1_Summary_add_data_points(summary, arena);
        });
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->front().summary_metrics, 1U);
    EXPECT_EQ(r->front().summary_points, 2U);
    EXPECT_TRUE(r->front().scopes.empty()) << "its scope has nothing left to hold";
}

TEST(OtlpMetricsDecoderTest, AMetricWithNoDataIsMalformed)
{
    const auto bytes = Build([](UpbMetric*, UpbResource*, upb_Arena*) {});
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, AnUnspecifiedTemporalityIsMalformed)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const p = AddSumPoint(
                metric, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_UNSPECIFIED, arena);
            opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_int(p, 1);
        });
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);

    const auto histogram = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const h = opentelemetry_proto_metrics_v1_Metric_mutable_histogram(metric, arena);
            opentelemetry_proto_metrics_v1_Histogram_set_aggregation_temporality(h, 7);
        });
    EXPECT_EQ(FailureOf(histogram), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, ANumberPointWithNoValueIsMalformed)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            (void)AddSumPoint(
                metric, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE, arena);
        });
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);
}

// A histogram point with no sum has no HistogramPoint form; the caller
// refuses it from a leaf and drops it from a full node (design §4.1), so the
// decoder skips and counts it.
TEST(OtlpMetricsDecoderTest, HistogramPointsWithNoSumAreSkippedAndCounted)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const h = opentelemetry_proto_metrics_v1_Metric_mutable_histogram(metric, arena);
            opentelemetry_proto_metrics_v1_Histogram_set_aggregation_temporality(
                h, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE);
            auto* const unsummed =
                opentelemetry_proto_metrics_v1_Histogram_add_data_points(h, arena);
            opentelemetry_proto_metrics_v1_HistogramDataPoint_set_count(unsummed, 1);
            auto* const summed = opentelemetry_proto_metrics_v1_Histogram_add_data_points(h, arena);
            opentelemetry_proto_metrics_v1_HistogramDataPoint_set_count(summed, 2);
            opentelemetry_proto_metrics_v1_HistogramDataPoint_set_sum(summed, 3.0);
        });
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->front().points_without_sum, 1U);
    const auto& h = std::get<mti::HistogramData>(r->front().scopes.at(0).metrics.at(0).data);
    ASSERT_EQ(h.points.size(), 1U);
    EXPECT_EQ(h.points[0].count, 2U);

    const auto exponential = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const e =
                opentelemetry_proto_metrics_v1_Metric_mutable_exponential_histogram(metric, arena);
            opentelemetry_proto_metrics_v1_ExponentialHistogram_set_aggregation_temporality(
                e, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_DELTA);
            (void)opentelemetry_proto_metrics_v1_ExponentialHistogram_add_data_points(e, arena);
            (void)opentelemetry_proto_metrics_v1_ExponentialHistogram_add_data_points(e, arena);
        });
    const auto e = Decode(exponential);
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->front().points_without_sum, 2U);
    EXPECT_TRUE(std::get<mti::ExponentialHistogramData>(e->front().scopes.at(0).metrics.at(0).data)
                    .points.empty());
}

TEST(OtlpMetricsDecoderTest, HistogramMinAndMaxStayAbsentWhenAbsent)
{
    auto h = HistPoint(2);
    h.min.reset();
    h.max.reset();
    const auto r = Decode(Encode({mti::MetricRecord{
        .name = "h",
        .description = "",
        .unit = "",
        .data = mti::HistogramData{.temporality = mti::AggregationTemporality::Cumulative,
                                   .points = {h}}}}));
    ASSERT_TRUE(r.has_value());
    const auto& p =
        std::get<mti::HistogramData>(r->front().scopes.at(0).metrics.at(0).data).points.at(0);
    EXPECT_FALSE(p.min.has_value());
    EXPECT_FALSE(p.max.has_value());

    mti::ExponentialHistogramPoint e;
    e.time = Ns(200);
    e.sum = 1.0;
    const auto er = Decode(Encode({mti::MetricRecord{
        .name = "e",
        .description = "",
        .unit = "",
        .data = mti::ExponentialHistogramData{.temporality = mti::AggregationTemporality::Delta,
                                              .points = {e}}}}));
    ASSERT_TRUE(er.has_value());
    const auto& q =
        std::get<mti::ExponentialHistogramData>(er->front().scopes.at(0).metrics.at(0).data)
            .points.at(0);
    EXPECT_FALSE(q.min.has_value());
    EXPECT_FALSE(q.max.has_value());
}

TEST(OtlpMetricsDecoderTest, AnUnrepresentableHistogramPointAttributeIsMalformed)
{
    const auto histogram = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const h = opentelemetry_proto_metrics_v1_Metric_mutable_histogram(metric, arena);
            opentelemetry_proto_metrics_v1_Histogram_set_aggregation_temporality(
                h, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE);
            auto* const p = opentelemetry_proto_metrics_v1_Histogram_add_data_points(h, arena);
            opentelemetry_proto_metrics_v1_HistogramDataPoint_set_sum(p, 1.0);
            AddKvlist(opentelemetry_proto_metrics_v1_HistogramDataPoint_add_attributes(p, arena),
                      arena);
        });
    EXPECT_EQ(FailureOf(histogram), mti::DecodeFailure::Malformed);

    const auto exponential = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const e =
                opentelemetry_proto_metrics_v1_Metric_mutable_exponential_histogram(metric, arena);
            opentelemetry_proto_metrics_v1_ExponentialHistogram_set_aggregation_temporality(
                e, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_DELTA);
            auto* const p =
                opentelemetry_proto_metrics_v1_ExponentialHistogram_add_data_points(e, arena);
            opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_sum(p, 1.0);
            AddKvlist(opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_add_attributes(
                          p, arena),
                      arena);
        });
    EXPECT_EQ(FailureOf(exponential), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, EveryPointTypeRefusesWhatItCannotRepresent)
{
    const auto gauge_without_value = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const g = opentelemetry_proto_metrics_v1_Metric_mutable_gauge(metric, arena);
            (void)opentelemetry_proto_metrics_v1_Gauge_add_data_points(g, arena);
        });
    EXPECT_EQ(FailureOf(gauge_without_value), mti::DecodeFailure::Malformed);

    const auto exponential_unspecified = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena) {
            (void)opentelemetry_proto_metrics_v1_Metric_mutable_exponential_histogram(metric,
                                                                                      arena);
        });
    EXPECT_EQ(FailureOf(exponential_unspecified), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, ATimestampPastTheClocksRangeIsMalformed)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const p = AddSumPoint(
                metric, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE, arena);
            opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_int(p, 1);
            opentelemetry_proto_metrics_v1_NumberDataPoint_set_start_time_unix_nano(
                p, std::numeric_limits<std::uint64_t>::max());
        });
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, AnUnrepresentablePointAttributeIsMalformed)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const p = AddSumPoint(
                metric, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE, arena);
            opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_int(p, 1);
            AddKvlist(opentelemetry_proto_metrics_v1_NumberDataPoint_add_attributes(p, arena),
                      arena);
        });
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, APointAttributeMixingStringsAndBytesIsMalformed)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const p = AddSumPoint(
                metric, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE, arena);
            opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_int(p, 1);
            auto* const kv =
                opentelemetry_proto_metrics_v1_NumberDataPoint_add_attributes(p, arena);
            opentelemetry_proto_common_v1_KeyValue_set_key(kv, View("k"));
            auto* const arr = opentelemetry_proto_common_v1_AnyValue_mutable_array_value(
                opentelemetry_proto_common_v1_KeyValue_mutable_value(kv, arena), arena);
            opentelemetry_proto_common_v1_AnyValue_set_string_value(
                opentelemetry_proto_common_v1_ArrayValue_add_values(arr, arena), View("a"));
            opentelemetry_proto_common_v1_AnyValue_set_bytes_value(
                opentelemetry_proto_common_v1_ArrayValue_add_values(arr, arena), View("b"));
        });
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, AnUnrepresentableResourceAttributeIsDroppedAndCounted)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource* res, upb_Arena* arena)
        {
            auto* const p = AddSumPoint(
                metric, opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE, arena);
            opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_int(p, 1);
            AddKvlist(opentelemetry_proto_resource_v1_Resource_add_attributes(res, arena), arena);
        });
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->front().resource.empty());
    EXPECT_EQ(r->front().dropped_resource_attributes, 1U);
}

TEST(OtlpMetricsDecoderTest, GarbageIsMalformed)
{
    const std::vector<std::byte> bytes{std::byte{0xFF}, std::byte{0xFF}, std::byte{0x01}};
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);
}

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

TEST(OtlpMetricsDecoderTest, PointsBeyondTheLimitAreTooLarge)
{
    const auto bytes =
        Encode({Counter("a", {IntPoint(1), IntPoint(2)}), Counter("b", {IntPoint(3)})});
    EXPECT_TRUE(Decode(bytes, {.max_points = 3, .max_depth = 16, .max_arena_bytes = 1U << 20U})
                    .has_value());
    EXPECT_EQ(FailureOf(bytes, {.max_points = 2, .max_depth = 16, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
}

TEST(OtlpMetricsDecoderTest, ThePointLimitSpansEveryResourceMetrics)
{
    // Two requests' bytes joined are one request with both ResourceMetrics.
    auto bytes = Encode({Counter("a", {IntPoint(1), IntPoint(2)})});
    const auto second = Encode({Counter("b", {IntPoint(3)})});
    bytes.insert(bytes.end(), second.begin(), second.end());
    const auto decoded =
        Decode(bytes, {.max_points = 3, .max_depth = 16, .max_arena_bytes = 1U << 20U});
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->size(), 2U);
    EXPECT_EQ(FailureOf(bytes, {.max_points = 2, .max_depth = 16, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
}

/// A length-delimited field: @p tag and @p body, which is under 128 bytes.
std::vector<std::byte> Field(std::uint8_t tag, const std::vector<std::byte>& body)
{
    std::vector<std::byte> out{std::byte{tag}, static_cast<std::byte>(body.size())};
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::vector<std::byte> Joined(const std::vector<std::vector<std::byte>>& parts)
{
    std::vector<std::byte> out;
    for (const auto& part : parts)
    {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

// Field tags: every one length-delimited.
constexpr std::uint8_t kResourceMetrics = 0x0a;
constexpr std::uint8_t kScopeMetrics = 0x12;
constexpr std::uint8_t kMetric = 0x12;
constexpr std::uint8_t kGauge = 0x2a;
constexpr std::uint8_t kSum = 0x3a;

// #640: an empty one is two bytes on the wire and far more decoded.
TEST(OtlpMetricsDecoderTest, MoreResourceMetricsThanThePointLimitAreTooLarge)
{
    const auto empty = Field(kResourceMetrics, {});
    const auto bytes = Joined({empty, empty, empty});
    const mti::MetricsDecodeLimits fits{
        .max_points = 3, .max_depth = 16, .max_arena_bytes = 1U << 20U};
    const auto decoded = Decode(bytes, fits);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->size(), 3U);
    EXPECT_EQ(FailureOf(bytes, {.max_points = 2, .max_depth = 16, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
}

// The SDK sends a metric with no point for an idle instrument, so these are
// skipped, not refused, however many there are.
TEST(OtlpMetricsDecoderTest, MetricsAndScopesWithNoPointAreNotStored)
{
    const auto idle = Field(kMetric, Field(kGauge, {}));
    const auto scopes = Joined({Field(kScopeMetrics, {}),
                                Field(kScopeMetrics, Joined({idle, idle, idle})),
                                Field(kScopeMetrics, {})});
    const auto decoded = Decode(Field(kResourceMetrics, scopes),
                                {.max_points = 1, .max_depth = 16, .max_arena_bytes = 1U << 20U});
    ASSERT_TRUE(decoded.has_value());
    ASSERT_EQ(decoded->size(), 1U);
    EXPECT_TRUE(decoded->front().scopes.empty());

    // Still checked: a Sum with no temporality.
    const auto bad = Field(kScopeMetrics, Field(kMetric, Field(kSum, {})));
    EXPECT_EQ(FailureOf(Field(kResourceMetrics, bad)), mti::DecodeFailure::Malformed);
}

TEST(OtlpMetricsDecoderTest, SummaryPointsCountAgainstTheLimit)
{
    const auto bytes = Build(
        [](UpbMetric* metric, UpbResource*, upb_Arena* arena)
        {
            auto* const summary =
                opentelemetry_proto_metrics_v1_Metric_mutable_summary(metric, arena);
            (void)opentelemetry_proto_metrics_v1_Summary_add_data_points(summary, arena);
            (void)opentelemetry_proto_metrics_v1_Summary_add_data_points(summary, arena);
        });
    EXPECT_EQ(FailureOf(bytes, {.max_points = 1, .max_depth = 16, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
}

TEST(OtlpMetricsDecoderTest, ArenaCapIsTooLarge)
{
    const auto bytes = Encode({Counter("a", {IntPoint(1), IntPoint(2)})});
    EXPECT_EQ(FailureOf(bytes, {.max_points = 10, .max_depth = 16, .max_arena_bytes = 64}),
              mti::DecodeFailure::TooLarge);
}

TEST(OtlpMetricsDecoderTest, DepthBeyondTheLimitIsTooLarge)
{
    const auto bytes = Encode({Counter("a", {IntPoint(1)})});
    EXPECT_EQ(FailureOf(bytes, {.max_points = 10, .max_depth = 2, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
}

TEST(OtlpMetricsDecoderTest, AnObserverSeesEachCallsArenaUseWithinItsCap)
{
    mtw::OtlpMetricsDecoder::ArenaStats stats;
    const mtw::OtlpMetricsDecoder decoder{&stats};
    const auto bytes = Encode({Counter("a", {IntPoint(1), IntPoint(2)})});

    ASSERT_TRUE(decoder.Decode(bytes, kGenerous).has_value());
    EXPECT_EQ(stats.cap, kGenerous.max_arena_bytes);
    EXPECT_GT(stats.used, 0U);
    EXPECT_LE(stats.used, stats.cap);

    EXPECT_FALSE(decoder.Decode(bytes, {.max_points = 10, .max_depth = 16, .max_arena_bytes = 64})
                     .has_value());
    EXPECT_EQ(stats.cap, 64U);
    EXPECT_LE(stats.used, stats.cap);
}

// ---------------------------------------------------------------------------
// The receiver's arena cap (design §4.1: re-measured per schema, pinned here)
// ---------------------------------------------------------------------------

/// The arena a decode of @p bytes takes, measured with a generous cap.
std::size_t ArenaUse(const std::vector<std::byte>& bytes)
{
    mtw::OtlpMetricsDecoder::ArenaStats stats;
    const mtw::OtlpMetricsDecoder decoder{&stats};
    EXPECT_TRUE(decoder.Decode(bytes, kGenerous).has_value());
    return stats.used;
}

void ExpectWithinTheReceiversCap(const std::vector<std::byte>& bytes, const std::string& what)
{
    const std::size_t cap = (kFactor * bytes.size()) + kFloor;
    const std::size_t used = ArenaUse(bytes);
    EXPECT_LE(used, cap) << what << ": " << bytes.size() << " bytes used " << used
                         << " of arena, a factor of "
                         << static_cast<double>(used - std::min(used, kFloor)) /
                                static_cast<double>(bytes.size());
    const mtw::OtlpMetricsDecoder decoder;
    EXPECT_TRUE(
        decoder.Decode(bytes, {.max_points = 100000, .max_depth = 16, .max_arena_bytes = cap})
            .has_value())
        << what;
}

TEST(OtlpMetricsDecoderTest, TheLeafsGoldenVectorsFitTheReceiversArenaCap)
{
    if (kAddressSanitizer)
    {
        GTEST_SKIP() << "upb pads every arena allocation with an ASan guard, so the "
                        "measured ratio does not hold in an ASan build";
    }
    const std::filesystem::path dir{MICROTEL_LEAF_VECTORS_DIR};
    int seen = 0;
    for (const auto& entry : std::filesystem::directory_iterator{dir})
    {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("metrics_") || entry.path().extension() != ".bin")
        {
            continue;
        }
        ++seen;
        ExpectWithinTheReceiversCap(ReadFile(entry.path()), name);
    }
    EXPECT_GE(seen, 6);
}

// The arena-hungriest legitimate shapes measured: many small points, each
// with a few small attributes (a message per point and per attribute for a
// handful of wire bytes), many one-point metrics, and histograms with wide
// bucket arrays.
constexpr std::array<int, 3> kCounts{1, 50, 500};

std::vector<std::byte> AttributedPoints(int n, std::size_t attrs_per_point)
{
    std::vector<mti::NumberPoint> points;
    points.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
    {
        std::vector<mt::KeyValue> attrs;
        attrs.reserve(attrs_per_point);
        for (std::size_t a = 0; a < attrs_per_point; ++a)
        {
            attrs.push_back({.key = std::string(1, static_cast<char>('a' + a)), .value = true});
        }
        points.push_back(IntPoint(i, std::move(attrs)));
    }
    return Encode({Counter("c", std::move(points))});
}

std::vector<std::byte> OnePointGauges(int n)
{
    std::vector<mti::MetricRecord> gauges;
    gauges.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
    {
        gauges.push_back(mti::MetricRecord{
            .name = "g",
            .description = "",
            .unit = "",
            .data =
                mti::GaugeData{.points = {IntPoint(
                                   i, {{.key = "k", .value = std::vector<std::int64_t>{1, 2}}})}}});
    }
    return Encode(std::move(gauges));
}

std::vector<std::byte> ExponentialHistograms(int n)
{
    std::vector<mti::MetricRecord> metrics;
    metrics.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
    {
        mti::ExponentialHistogramPoint p;
        p.time = Ns(200);
        p.count = 1;
        p.sum = 1.0;
        p.positive = {.offset = i, .bucket_counts = {1}};
        metrics.push_back(mti::MetricRecord{
            .name = "e",
            .description = "",
            .unit = "",
            .data = mti::ExponentialHistogramData{.temporality = mti::AggregationTemporality::Delta,
                                                  .points = {p}}});
    }
    return Encode(std::move(metrics));
}

TEST(OtlpMetricsDecoderTest, TheReceiversArenaCapFitsDenseNumberPoints)
{
    if (kAddressSanitizer)
    {
        GTEST_SKIP() << "upb pads every arena allocation with an ASan guard, so the "
                        "measured ratio does not hold in an ASan build";
    }
    for (const int n : kCounts)
    {
        const std::string count = std::to_string(n);
        ExpectWithinTheReceiversCap(AttributedPoints(n, 0), count + " bare points");
        ExpectWithinTheReceiversCap(AttributedPoints(n, 3), count + " points, 3 attributes");
        ExpectWithinTheReceiversCap(AttributedPoints(n, 8), count + " points, 8 attributes");
        ExpectWithinTheReceiversCap(OnePointGauges(n), count + " one-point gauges");
        ExpectWithinTheReceiversCap(ExponentialHistograms(n), count + " exponential histograms");
    }
}

TEST(OtlpMetricsDecoderTest, TheReceiversArenaCapFitsWideHistograms)
{
    if (kAddressSanitizer)
    {
        GTEST_SKIP() << "upb pads every arena allocation with an ASan guard, so the "
                        "measured ratio does not hold in an ASan build";
    }
    for (const std::size_t bounds : {std::size_t{4}, std::size_t{64}, std::size_t{512}})
    {
        ExpectWithinTheReceiversCap(
            Encode({mti::MetricRecord{
                .name = "h",
                .description = "",
                .unit = "",
                .data = mti::HistogramData{.temporality = mti::AggregationTemporality::Cumulative,
                                           .points = {HistPoint(bounds), HistPoint(bounds)}}}}),
            std::to_string(bounds) + "-bound histogram");
    }
}

}  // namespace
