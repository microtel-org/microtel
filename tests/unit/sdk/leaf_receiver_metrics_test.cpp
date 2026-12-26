// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// SdkLeafReceiver's metrics ingest (docs/leaf-metrics-logs-design.md §4.1,
// §4.3, §4.4; ICP 0050): the envelope check, payload validation, the boot and
// sequence state with the per-boot start cache, and the counts. The decoders
// are the dumb mocks, so every payload is a hand-built decode result, and the
// accepted ones go to a dumb sink; the upb decoder has its own tests in
// tests/unit/wire/.

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_clock.hpp"
#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_span_processor.hpp"
#include "fakes/fake_steady_clock.hpp"
#include "mocks/mock_leaf_metrics_sink.hpp"
#include "mocks/mock_otlp_metrics_decoder.hpp"
#include "mocks/mock_otlp_trace_decoder.hpp"
#include "mocks/mock_sampler.hpp"
#include "sdk/leaf_boot.hpp"
#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_receiver.hpp"
#include "wire/encoder/otlp_encoder.hpp"
#include "wire/encoder/otlp_metrics_decoder.hpp"
#include "wire/encoder/otlp_trace_decoder.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mts = microtel::sdk;
namespace mtm = microtel::testing;

namespace
{

constexpr std::string_view kLeaf = "can0:0x1a4";
constexpr std::int64_t kSecond = 1'000'000'000;
/// The attach time `A` and encode time `E` of the leaf's points, on its clock.
constexpr std::int64_t kAttach = 10 * kSecond;
constexpr std::int64_t kEncode = 70 * kSecond;
/// When the concentrator receives the first payload: `R`, Unix nanoseconds.
constexpr std::int64_t kArrival = 1'700'000'000 * kSecond;

std::chrono::system_clock::time_point Ns(std::int64_t ns)
{
    return std::chrono::system_clock::time_point{std::chrono::nanoseconds{ns}};
}

std::int64_t NsOf(std::chrono::system_clock::time_point tp)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// Payload builders
// ---------------------------------------------------------------------------

/// The reserved keys of a leaf's metrics payload (design §2.3), without the
/// time keys.
struct Header
{
    std::int64_t proto = 2;
    std::optional<std::int64_t> signal = 1;
    std::optional<std::int64_t> seq = 1;
    mt::LeafTimeMode mode = mt::LeafTimeMode::ConcentratorStamped;
    std::optional<std::int64_t> encode_time = kEncode;
    std::optional<std::int64_t> sync_age;
    std::optional<std::int64_t> boot_id;
    std::optional<std::int64_t> dropped_measurements;
};

void PutOptional(std::vector<mt::KeyValue>& attrs,
                 std::string key,
                 std::optional<std::int64_t> value)
{
    if (value.has_value())
    {
        attrs.push_back({.key = std::move(key), .value = *value});
    }
}

std::vector<mt::KeyValue> Reserved(const Header& h)
{
    std::vector<mt::KeyValue> attrs{
        {.key = "service.name", .value = std::string{"boiler"}},
        {.key = "microtel.leaf.proto", .value = h.proto},
        {.key = "microtel.leaf.time_mode", .value = static_cast<std::int64_t>(h.mode)},
    };
    PutOptional(attrs, "microtel.leaf.signal", h.signal);
    PutOptional(attrs, "microtel.leaf.seq", h.seq);
    PutOptional(attrs, "microtel.leaf.encode_time", h.encode_time);
    PutOptional(attrs, "microtel.leaf.sync_age", h.sync_age);
    PutOptional(attrs, "microtel.leaf.boot_id", h.boot_id);
    PutOptional(attrs, "microtel.leaf.dropped_measurements", h.dropped_measurements);
    return attrs;
}

mti::NumberPoint Point(std::int64_t value,
                       std::int64_t start = kAttach,
                       std::int64_t time = kEncode)
{
    return mti::NumberPoint{.attributes = {{.key = "zone", .value = std::string{"a"}}},
                            .start_time = Ns(start),
                            .time = Ns(time),
                            .value = value,
                            .exemplars = {}};
}

mti::MetricRecord CumulativeSum(std::vector<mti::NumberPoint> points)
{
    return mti::MetricRecord{
        .name = "burner.starts",
        .description = "",
        .unit = "1",
        .data = mti::SumData{.temporality = mti::AggregationTemporality::Cumulative,
                             .is_monotonic = true,
                             .points = std::move(points)}};
}

mti::HistogramPoint Histogram(std::size_t bounds, std::size_t buckets)
{
    mti::HistogramPoint p;
    p.start_time = Ns(kAttach);
    p.time = Ns(kEncode);
    p.count = 1;
    p.sum = 1.0;
    p.explicit_bounds.assign(bounds, 1.0);
    p.bucket_counts.assign(buckets, 0);
    return p;
}

mti::MetricRecord HistogramMetric(
    mti::HistogramPoint p, mti::AggregationTemporality t = mti::AggregationTemporality::Cumulative)
{
    return mti::MetricRecord{.name = "flame.ms",
                             .description = "",
                             .unit = "ms",
                             .data =
                                 mti::HistogramData{.temporality = t, .points = {std::move(p)}}};
}

mti::DecodedResourceMetrics Metrics(std::vector<mt::KeyValue> resource,
                                    std::vector<mti::MetricRecord> metrics)
{
    mti::DecodedResourceMetrics rm;
    rm.resource = std::move(resource);
    rm.scopes.push_back(mti::DecodedScopeMetrics{
        .scope = mti::InstrumentationScope{.name = "leaf-lib", .version = "1"},
        .metrics = std::move(metrics),
    });
    return rm;
}

/// A leaf's one-point payload: its point is encoded at the header's encode
/// time, one minute after attach, as a leaf encodes it (design §2.3).
mti::DecodedResourceMetrics LeafPayload(const Header& h, std::int64_t value = 1)
{
    const std::int64_t encoded = h.encode_time.value_or(kEncode);
    return Metrics(Reserved(h),
                   {CumulativeSum({Point(value, encoded - (kEncode - kAttach), encoded)})});
}

/// One ResourceMetrics of a full node's payload: one delta point of @p value
/// under @p scope.
mti::DecodedResourceMetrics NodeMetrics(std::string scope,
                                        std::int64_t value,
                                        std::vector<mt::KeyValue> resource = {
                                            {.key = "service.name", .value = std::string{"node"}}})
{
    auto metric = CumulativeSum({Point(value, kArrival - kSecond, kArrival)});
    std::get<mti::SumData>(metric.data).temporality = mti::AggregationTemporality::Delta;
    auto rm = Metrics(std::move(resource), {std::move(metric)});
    rm.scopes.front().scope.name = std::move(scope);
    return rm;
}

// One byte is enough: the mock decoders never read the payload.
constexpr std::byte kOneByte[1] = {std::byte{0}};

mt::IngestRequest MetricsRequest(std::optional<std::int64_t> received = kArrival,
                                 std::string_view leaf_id = kLeaf)
{
    mt::IngestRequest r{.leaf_id = leaf_id,
                        .payload = std::span<const std::byte>{kOneByte},
                        .received_at = std::nullopt,
                        .signal = mt::LeafSignal::Metrics};
    if (received.has_value())
    {
        r.received_at = Ns(*received);
    }
    return r;
}

std::uint64_t Drops(const mtm::FakeDiagnosticsSink& sink, mt::DropReason reason)
{
    return sink.drop_counters.at(static_cast<std::size_t>(reason));
}

const mti::NumberPoint& FirstNumberPoint(const mts::LeafMetricsBatch& batch)
{
    const auto& data = batch.scopes.at(0).metrics.at(0).data;
    if (const auto* const sum = std::get_if<mti::SumData>(&data); sum != nullptr)
    {
        return sum->points.at(0);
    }
    return std::get<mti::GaugeData>(data).points.at(0);
}

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

class LeafReceiverMetricsTest : public ::testing::Test
{
public:
    mtm::FakeSpanProcessor processor;
    mtm::FakeDiagnosticsSink sink;
    mtm::MockSampler sampler;
    mtm::MockLeafMetricsSink metrics_sink;
    mtm::MockOtlpTraceDecoder* trace_decoder = nullptr;      // owned by the receiver
    mtm::MockOtlpMetricsDecoder* metrics_decoder = nullptr;  // owned by the receiver
    mt::LeafReceiverOptions options;
    mtm::FakeClock wall;
    mtm::FakeSteadyClock steady;
    bool with_metrics_pipeline = true;
    /// The metrics decoder a receiver without a metrics pipeline was not
    /// given, kept so a test can see it was never called.
    std::unique_ptr<mtm::MockOtlpMetricsDecoder> unused_metrics_decoder;

    std::unique_ptr<mts::SdkLeafReceiver> Make()
    {
        auto traces = std::make_unique<mtm::MockOtlpTraceDecoder>();
        trace_decoder = traces.get();
        auto metrics = std::make_unique<mtm::MockOtlpMetricsDecoder>();
        metrics_decoder = metrics.get();
        if (!with_metrics_pipeline)
        {
            unused_metrics_decoder = std::move(metrics);
        }
        return std::make_unique<mts::SdkLeafReceiver>(
            options,
            mts::LeafReceiverDeps{
                .owner = nullptr,
                .sampler = &sampler,
                .processor = &processor,
                .batch_processor = nullptr,
                .diagnostics = &sink,
                .decoder = std::move(traces),
                .span_limits = {},
                .clock = &wall,
                .steady_clock = &steady,
                .metrics_decoder = std::move(metrics),
                .metrics_sink = with_metrics_pipeline ? &metrics_sink : nullptr,
            });
    }

    void Decodes(mti::DecodedResourceMetrics payload) const
    {
        std::vector<mti::DecodedResourceMetrics> v;
        v.push_back(std::move(payload));
        metrics_decoder->result_to_return = std::move(v);
    }

    /// Ingest a payload holding every ResourceMetrics of @p payload.
    mt::IngestResult SendSeveral(mts::SdkLeafReceiver& rx,
                                 std::vector<mti::DecodedResourceMetrics> payload) const
    {
        metrics_decoder->result_to_return = std::move(payload);
        return rx.Ingest(MetricsRequest());
    }

    /// Ingest @p payload as a metrics payload received at @p received.
    mt::IngestResult Send(mts::SdkLeafReceiver& rx,
                          mti::DecodedResourceMetrics payload,
                          std::int64_t received = kArrival,
                          std::string_view leaf_id = kLeaf) const
    {
        Decodes(std::move(payload));
        return rx.Ingest(MetricsRequest(received, leaf_id));
    }

    /// Ingest a payload expected to be refused as Malformed, counted once.
    void ExpectMalformed(mts::SdkLeafReceiver& rx, mti::DecodedResourceMetrics payload) const
    {
        const auto before = Drops(sink, mt::DropReason::LeafPayloadMalformed);
        const auto r = Send(rx, std::move(payload));
        EXPECT_EQ(r.status, mt::IngestStatus::Malformed);
        EXPECT_EQ(r.metric_points_accepted + r.metric_points_dropped, 0U);
        EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadMalformed), before + 1);
    }

    /// The start time of the last batch the sink was offered.
    [[nodiscard]] std::int64_t LastStart() const
    {
        return NsOf(FirstNumberPoint(metrics_sink.offered.back()).start_time);
    }

    [[nodiscard]] std::int64_t LastTime() const
    {
        return NsOf(FirstNumberPoint(metrics_sink.offered.back()).time);
    }
};

// ---------------------------------------------------------------------------
// The pipeline: Disabled without one
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverMetricsTest, WithoutAMetricsPipelineAMetricsPayloadIsDisabledUndecoded)
{
    with_metrics_pipeline = false;
    auto rx = Make();
    const auto r = rx->Ingest(MetricsRequest());
    EXPECT_EQ(r.status, mt::IngestStatus::Disabled);
    EXPECT_EQ(metrics_decoder->decode_call_count, 0);
    EXPECT_EQ(rx->Stats().payloads_rejected, 0U);
}

TEST_F(LeafReceiverMetricsTest, ALogsPayloadIsDisabledUndecoded)
{
    auto rx = Make();
    auto request = MetricsRequest();
    request.signal = mt::LeafSignal::Logs;
    EXPECT_EQ(rx->Ingest(request).status, mt::IngestStatus::Disabled);
    EXPECT_EQ(metrics_decoder->decode_call_count, 0);
    EXPECT_EQ(trace_decoder->decode_call_count, 0);
}

// ---------------------------------------------------------------------------
// An accepted payload
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverMetricsTest, AnAcceptedPayloadReachesTheSinkWithTheLeafsResource)
{
    auto rx = Make();
    const auto r = Send(*rx, LeafPayload({.seq = 1, .dropped_measurements = 3}, 42));
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.metric_points_accepted, 1U);
    EXPECT_EQ(r.metric_points_dropped, 0U);
    EXPECT_EQ(r.spans_accepted, 0U);

    ASSERT_EQ(metrics_sink.offered.size(), 1U);
    const auto& batch = metrics_sink.offered.front();
    EXPECT_EQ(batch.leaf_id, kLeaf);
    EXPECT_FALSE(batch.full_node);
    EXPECT_EQ(batch.seq, 1U);
    EXPECT_EQ(batch.points, 1U);
    const auto& resource = batch.scopes.at(0).resource;
    ASSERT_NE(resource, nullptr);
    for (const auto& kv : resource->Attributes())
    {
        EXPECT_FALSE(kv.key.starts_with("microtel.leaf.")) << kv.key;
    }
    const auto& attrs = resource->Attributes();
    EXPECT_NE(std::ranges::find(attrs, "device.id", &mt::KeyValue::key), attrs.end());
    EXPECT_EQ(std::get<std::int64_t>(FirstNumberPoint(batch).value), 42);

    const auto stats = rx->Stats();
    EXPECT_EQ(stats.metric_payloads_accepted, 1U);
    EXPECT_EQ(stats.trace_payloads_accepted, 0U);
    EXPECT_EQ(stats.payloads_accepted, 1U);
    EXPECT_EQ(stats.leaf_reported_drops, 3U) << "microtel.leaf.dropped_measurements";
}

TEST_F(LeafReceiverMetricsTest, TheDecoderGetsThePointLimitAndTheArenaCap)
{
    options.max_metric_points_per_payload = 33;
    options.max_payload_bytes = 1000;
    auto rx = Make();
    (void)Send(*rx, LeafPayload({}));
    EXPECT_EQ(metrics_decoder->last_limits.max_points, 33U);
    EXPECT_EQ(metrics_decoder->last_limits.max_depth, 16U);
    EXPECT_EQ(metrics_decoder->last_limits.max_arena_bytes, (16U * 1000U) + (16U * 1024U));
}

TEST_F(LeafReceiverMetricsTest, ADecoderFailureIsRejectedAsItSays)
{
    auto rx = Make();
    metrics_decoder->result_to_return = mt::make_unexpected(mti::DecodeFailure::TooLarge);
    EXPECT_EQ(rx->Ingest(MetricsRequest()).status, mt::IngestStatus::TooLarge);
    EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadTooLarge), 1U);
    // A trace request handed in as metrics does not decode as one.
    metrics_decoder->result_to_return = mt::make_unexpected(mti::DecodeFailure::Malformed);
    EXPECT_EQ(rx->Ingest(MetricsRequest()).status, mt::IngestStatus::Malformed);
    EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadMalformed), 1U);
    EXPECT_EQ(rx->Stats().payloads_rejected, 2U);
}

TEST_F(LeafReceiverMetricsTest, AFullSinkDropsThePointsWhole)
{
    metrics_sink.accept = false;
    auto rx = Make();
    const auto r = Send(*rx, Metrics(Reserved({}), {CumulativeSum({Point(1), Point(2)})}));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_accepted, 0U);
    EXPECT_EQ(r.metric_points_dropped, 2U);
    EXPECT_EQ(rx->Stats().metric_payloads_accepted, 1U) << "offered to the pipeline";
}

// ---------------------------------------------------------------------------
// The envelope: IngestRequest::signal, microtel.leaf.signal and the request
// type must agree (ICP 0050 Decision 5)
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverMetricsTest, AMetricsPayloadDeclaringAnotherSignalIsMalformed)
{
    auto rx = Make();
    for (const std::optional<std::int64_t> signal : {std::optional<std::int64_t>{0},
                                                     std::optional<std::int64_t>{2},
                                                     std::optional<std::int64_t>{3},
                                                     std::optional<std::int64_t>{}})
    {
        ExpectMalformed(*rx, LeafPayload({.signal = signal}));
    }
    EXPECT_TRUE(metrics_sink.offered.empty());
}

TEST_F(LeafReceiverMetricsTest, AMetricsPayloadOfTheTraceContractVersionIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx, LeafPayload({.proto = 1}));
    ExpectMalformed(*rx, LeafPayload({.proto = 3}));
}

TEST_F(LeafReceiverMetricsTest, ATracePayloadDeclaringASignalIsMalformed)
{
    auto rx = Make();
    for (const std::int64_t signal : {0, 1, 2})
    {
        mti::DecodedResourceSpans rs;
        rs.resource = {{.key = "microtel.leaf.proto", .value = std::int64_t{1}},
                       {.key = "microtel.leaf.time_mode", .value = std::int64_t{0}},
                       {.key = "microtel.leaf.signal", .value = signal}};
        mti::SpanRecord span;
        mt::TraceId::Bytes t{};
        t.fill(1);
        mt::SpanId::Bytes s{};
        s.fill(1);
        span.context = mt::SpanContext{.trace_id = mt::TraceId{t}, .span_id = mt::SpanId{s}};
        rs.scopes.push_back(mti::DecodedScopeSpans{.scope = {}, .spans = {span}});
        std::vector<mti::DecodedResourceSpans> v;
        v.push_back(std::move(rs));
        trace_decoder->result_to_return = std::move(v);
        const auto r = rx->Ingest(
            mt::IngestRequest{.leaf_id = kLeaf, .payload = std::span<const std::byte>{kOneByte}});
        EXPECT_EQ(r.status, mt::IngestStatus::Malformed) << signal;
    }
    EXPECT_TRUE(processor.received_spans.empty());
}

TEST_F(LeafReceiverMetricsTest, NoResourceMetricsOrALeafsAmongSeveralIsMalformed)
{
    // Unix, so that the undeclared ones alone would be accepted.
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    const auto leaf = LeafPayload({});
    const auto node = NodeMetrics("net", 1);
    EXPECT_EQ(SendSeveral(*rx, {}).status, mt::IngestStatus::Malformed);
    EXPECT_EQ(SendSeveral(*rx, {leaf, leaf}).status, mt::IngestStatus::Malformed);
    EXPECT_EQ(SendSeveral(*rx, {leaf, node}).status, mt::IngestStatus::Malformed);
    EXPECT_EQ(SendSeveral(*rx, {node, leaf}).status, mt::IngestStatus::Malformed);
    EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadMalformed), 4U);
    EXPECT_EQ(rx->Stats().payloads_rejected, 4U);
    EXPECT_TRUE(metrics_sink.offered.empty());
}

// ---------------------------------------------------------------------------
// Validation from a leaf (design §4.1): every rule rejects
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverMetricsTest, ASeqThatIsMissingZeroOrNotAnIntegerIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx, LeafPayload({.seq = std::nullopt}));
    ExpectMalformed(*rx, LeafPayload({.seq = 0}));
    ExpectMalformed(*rx, LeafPayload({.seq = -1}));
    auto wrong = LeafPayload({.seq = std::nullopt});
    wrong.resource.push_back({.key = "microtel.leaf.seq", .value = std::string{"1"}});
    ExpectMalformed(*rx, std::move(wrong));
}

TEST_F(LeafReceiverMetricsTest, ATimeModeWithoutItsAttributesIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx, LeafPayload({.mode = mt::LeafTimeMode::SyncRelative}));
    ExpectMalformed(
        *rx,
        LeafPayload(
            {.mode = mt::LeafTimeMode::SyncRelative, .encode_time = std::nullopt, .sync_age = 5}));
    ExpectMalformed(
        *rx, LeafPayload({.mode = mt::LeafTimeMode::BootRelative, .encode_time = std::nullopt}));
    ExpectMalformed(*rx, LeafPayload({.mode = mt::LeafTimeMode::Unix}));
}

TEST_F(LeafReceiverMetricsTest, ABootRelativePayloadNeedsNoBootIdWhenItIsZero)
{
    auto rx = Make();
    EXPECT_EQ(Send(*rx, LeafPayload({.mode = mt::LeafTimeMode::BootRelative})).status,
              mt::IngestStatus::Accepted);
}

TEST_F(LeafReceiverMetricsTest, ALeafMaySendOnlySumGaugeAndHistogram)
{
    auto rx = Make();
    mti::ExponentialHistogramPoint e;
    e.start_time = Ns(kAttach);
    e.time = Ns(kEncode);
    e.sum = 1.0;
    ExpectMalformed(
        *rx,
        Metrics(Reserved({}),
                {mti::MetricRecord{
                    .name = "e",
                    .description = "",
                    .unit = "",
                    .data = mti::ExponentialHistogramData{
                        .temporality = mti::AggregationTemporality::Cumulative, .points = {e}}}}));
    auto summary = LeafPayload({});
    summary.summary_metrics = 1;
    summary.summary_points = 1;
    ExpectMalformed(*rx, std::move(summary));
}

TEST_F(LeafReceiverMetricsTest, ALeafsSumsAndHistogramsMustBeCumulative)
{
    auto rx = Make();
    auto delta = CumulativeSum({Point(1)});
    std::get<mti::SumData>(delta.data).temporality = mti::AggregationTemporality::Delta;
    ExpectMalformed(*rx, Metrics(Reserved({}), {delta}));
    ExpectMalformed(
        *rx,
        Metrics(Reserved({}),
                {HistogramMetric(Histogram(1, 2), mti::AggregationTemporality::Delta)}));
}

TEST_F(LeafReceiverMetricsTest, AStartAfterTheTimeIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx, Metrics(Reserved({}), {CumulativeSum({Point(1, kEncode + 1, kEncode)})}));
    auto gauge =
        mti::MetricRecord{.name = "g",
                          .description = "",
                          .unit = "",
                          .data = mti::GaugeData{.points = {Point(1, kEncode + 1, kEncode)}}};
    ExpectMalformed(*rx, Metrics(Reserved({}), {gauge}));
    auto late = Histogram(1, 2);
    late.start_time = Ns(kEncode + 1);
    ExpectMalformed(*rx, Metrics(Reserved({}), {HistogramMetric(late)}));
}

TEST_F(LeafReceiverMetricsTest, AHistogramNeedsOneBucketMoreThanItsBounds)
{
    auto rx = Make();
    ExpectMalformed(*rx, Metrics(Reserved({}), {HistogramMetric(Histogram(3, 3))}));
    ExpectMalformed(*rx, Metrics(Reserved({}), {HistogramMetric(Histogram(3, 0))}));
    EXPECT_EQ(Send(*rx, Metrics(Reserved({}), {HistogramMetric(Histogram(3, 4))})).status,
              mt::IngestStatus::Accepted);
}

// ---------------------------------------------------------------------------
// A full node (ICP 0036): any valid type forwarded, Summary dropped
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverMetricsTest, AFullNodesPayloadIsForwardedAsSentAndItsSummaryCounted)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    auto delta = CumulativeSum({Point(5, kArrival - kSecond, kArrival)});
    std::get<mti::SumData>(delta.data).temporality = mti::AggregationTemporality::Delta;
    mti::ExponentialHistogramPoint e;
    e.start_time = Ns(kArrival - kSecond);
    e.time = Ns(kArrival);
    e.sum = 1.0;
    auto payload = Metrics(
        {{.key = "service.name", .value = std::string{"node"}}},
        {delta,
         mti::MetricRecord{.name = "e",
                           .description = "",
                           .unit = "",
                           .data = mti::ExponentialHistogramData{
                               .temporality = mti::AggregationTemporality::Delta, .points = {e}}}});
    payload.summary_metrics = 1;
    payload.summary_points = 3;
    const auto r = Send(*rx, std::move(payload));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_accepted, 2U);
    EXPECT_EQ(r.metric_points_dropped, 3U);
    ASSERT_EQ(metrics_sink.offered.size(), 1U);
    const auto& batch = metrics_sink.offered.front();
    EXPECT_TRUE(batch.full_node);
    EXPECT_EQ(batch.points, 2U);
    EXPECT_EQ(LastStart(), kArrival - kSecond) << "a full node's timestamps are used unchanged";
    EXPECT_EQ(LastTime(), kArrival);
    EXPECT_EQ(rx->Stats().leaves_tracked, 1U);
}

// #640: a full node's exporter joins its meter scopes into one request, one
// ResourceMetrics each. They are one payload: one offer, counted once.
TEST_F(LeafReceiverMetricsTest, AFullNodesResourceMetricsAreOneOffer)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    auto net = NodeMetrics("net", 1);
    net.summary_metrics = 1;
    net.summary_points = 2;
    net.dropped_resource_attributes = 1;
    auto disk = NodeMetrics("disk", 2);
    disk.points_without_sum = 3;
    disk.dropped_resource_attributes = 1;
    // Only what is dropped: it leaves no scope behind.
    mti::DecodedResourceMetrics emptied;
    emptied.summary_metrics = 1;
    emptied.summary_points = 4;

    const auto r = SendSeveral(*rx, {net, emptied, disk});

    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_accepted, 2U);
    EXPECT_EQ(r.metric_points_dropped, 9U);
    ASSERT_EQ(metrics_sink.offered.size(), 1U);
    const auto& batch = metrics_sink.offered.front();
    EXPECT_TRUE(batch.full_node);
    EXPECT_EQ(batch.points, 2U);
    ASSERT_EQ(batch.scopes.size(), 2U);
    EXPECT_EQ(batch.scopes[0].scope.name, "net");
    EXPECT_EQ(batch.scopes[1].scope.name, "disk");
    EXPECT_EQ(batch.scopes[0].resource, batch.scopes[1].resource)
        << "the same declared Resource is resolved once";
    for (const auto& scope : batch.scopes)
    {
        const auto& point = std::get<mti::SumData>(scope.metrics.at(0).data).points.at(0);
        EXPECT_EQ(NsOf(point.start_time), kArrival - kSecond) << scope.scope.name;
        EXPECT_EQ(NsOf(point.time), kArrival) << scope.scope.name;
    }
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.metric_payloads_accepted, 1U);
    EXPECT_EQ(stats.leaves_tracked, 1U);
    EXPECT_EQ(stats.resource_attributes_dropped, 2U);
    EXPECT_EQ(stats.payloads_lost + stats.payloads_duplicate + stats.payloads_stale, 0U)
        << "a full node has no sequence state";
}

TEST_F(LeafReceiverMetricsTest, OneInvalidResourceMetricsRefusesTheWholePayload)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    const auto good = NodeMetrics("net", 1);
    const auto bad = Metrics({}, {HistogramMetric(Histogram(3, 2))});
    EXPECT_EQ(SendSeveral(*rx, {good, bad}).status, mt::IngestStatus::Malformed);
    EXPECT_EQ(SendSeveral(*rx, {bad, good}).status, mt::IngestStatus::Malformed);
    EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadMalformed), 2U);
    EXPECT_TRUE(metrics_sink.offered.empty());
}

// A chained concentrator's leaves arrive as one sender's: the transport id is
// written over each declared one, as for spans, and one conflict is counted.
TEST_F(LeafReceiverMetricsTest, OneTransportIdIsWrittenOverEveryResourceMetrics)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    const auto from = [](std::string id, std::string host, std::int64_t value)
    {
        return NodeMetrics("leaf-lib",
                           value,
                           {{.key = "device.id", .value = std::move(id)},
                            {.key = "host.name", .value = std::move(host)}});
    };
    const auto r = SendSeveral(*rx, {from("a", "h1", 1), from("b", "h2", 2)});

    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    ASSERT_EQ(metrics_sink.offered.size(), 1U);
    const auto& scopes = metrics_sink.offered.front().scopes;
    ASSERT_EQ(scopes.size(), 2U);
    std::vector<std::string> hosts;
    for (const auto& scope : scopes)
    {
        const auto& attrs = scope.resource->Attributes();
        const auto id = std::ranges::find(attrs, "device.id", &mt::KeyValue::key);
        ASSERT_NE(id, attrs.end());
        EXPECT_EQ(std::get<std::string>(id->value), kLeaf);
        const auto host = std::ranges::find(attrs, "host.name", &mt::KeyValue::key);
        ASSERT_NE(host, attrs.end());
        hosts.push_back(std::get<std::string>(host->value));
    }
    EXPECT_EQ(hosts, (std::vector<std::string>{"h1", "h2"})) << "each keeps its own Resource";
    EXPECT_EQ(rx->Stats().leaf_id_conflicts, 1U);
}

// Decision of 2026-12-01 (design §4.1): a full node's histogram point with no
// sum is dropped and counted as its Summary points are; a leaf always sends
// one, so a leaf payload without it stays malformed.
TEST_F(LeafReceiverMetricsTest, AFullNodesHistogramPointsWithNoSumAreDroppedAndCounted)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    auto payload = Metrics({}, {HistogramMetric(Histogram(1, 2))});
    payload.points_without_sum = 2;
    payload.summary_points = 1;
    payload.summary_metrics = 1;
    const auto r = Send(*rx, std::move(payload));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_accepted, 1U);
    EXPECT_EQ(r.metric_points_dropped, 3U);
}

// A metric that lost every point to that (the decoder keeps its name and none
// of its points), or carried none to begin with, is not forwarded empty, and
// neither is a scope left with no metric.
TEST_F(LeafReceiverMetricsTest, AMetricLeftWithNoPointIsNotForwarded)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    auto emptied = HistogramMetric(Histogram(1, 2));
    std::get<mti::HistogramData>(emptied.data).points.clear();
    auto payload = Metrics({}, {emptied, CumulativeSum({Point(1)})});
    payload.scopes.push_back(
        mti::DecodedScopeMetrics{.scope = {.name = "all-emptied"}, .metrics = {emptied}});
    payload.points_without_sum = 2;

    const auto r = Send(*rx, std::move(payload));

    EXPECT_EQ(r.metric_points_accepted, 1U);
    EXPECT_EQ(r.metric_points_dropped, 2U);
    ASSERT_EQ(metrics_sink.offered.size(), 1U);
    const auto& scopes = metrics_sink.offered.front().scopes;
    ASSERT_EQ(scopes.size(), 1U) << "the scope with nothing left is gone";
    ASSERT_EQ(scopes.front().metrics.size(), 1U);
    EXPECT_EQ(scopes.front().metrics.front().name, "burner.starts");
}

TEST_F(LeafReceiverMetricsTest, ALeafsHistogramPointWithNoSumIsMalformed)
{
    auto rx = Make();
    auto payload = Metrics(Reserved({}), {HistogramMetric(Histogram(1, 2))});
    payload.points_without_sum = 1;
    ExpectMalformed(*rx, std::move(payload));
}

TEST_F(LeafReceiverMetricsTest, AnUndeclaredPayloadFromANonUnixSenderIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx,
                    Metrics({{.key = "service.name", .value = std::string{"node"}}},
                            {CumulativeSum({Point(1)})}));
}

TEST_F(LeafReceiverMetricsTest, AFullNodesHistogramMayHaveNoBucketsButNotTheWrongNumber)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    EXPECT_EQ(Send(*rx, Metrics({}, {HistogramMetric(Histogram(3, 0))})).status,
              mt::IngestStatus::Accepted);
    ExpectMalformed(*rx, Metrics({}, {HistogramMetric(Histogram(3, 2))}));
}

// ---------------------------------------------------------------------------
// Sequence numbers (design §4.3)
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverMetricsTest, OneLostPayloadCountsOne)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1}));
    (void)Send(*rx, LeafPayload({.seq = 3}));
    EXPECT_EQ(rx->Stats().payloads_lost, 1U);
    EXPECT_EQ(rx->Stats().metric_payloads_accepted, 2U);
}

TEST_F(LeafReceiverMetricsTest, ADuplicateIsDroppedAndCounted)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1}));
    const auto r = Send(*rx, LeafPayload({.seq = 1}));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_accepted, 0U);
    EXPECT_EQ(r.metric_points_dropped, 1U);
    EXPECT_EQ(metrics_sink.offered.size(), 1U);
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.payloads_duplicate, 1U);
    EXPECT_EQ(stats.metric_payloads_accepted, 1U);
    EXPECT_EQ(stats.payloads_rejected, 0U);
}

TEST_F(LeafReceiverMetricsTest, ALatePayloadIsDroppedAsStaleAndNeverReanchors)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1, .dropped_measurements = 1}));
    (void)Send(*rx, LeafPayload({.seq = 3, .dropped_measurements = 1}));
    const auto late = Send(*rx, LeafPayload({.seq = 2, .dropped_measurements = 1}));
    EXPECT_EQ(late.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(late.metric_points_dropped, 1U);
    (void)Send(*rx, LeafPayload({.seq = 4}));
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.payloads_stale, 1U);
    EXPECT_EQ(stats.payloads_lost, 1U)
        << "2 was counted lost and stays so: late metrics are dropped";
    EXPECT_EQ(stats.leaf_restarts, 0U);
    EXPECT_EQ(stats.leaf_reported_drops, 2U) << "a dropped payload's report was already counted";
    EXPECT_EQ(metrics_sink.offered.size(), 3U);
}

// ---------------------------------------------------------------------------
// The per-boot start (ICP 0050 Decision 2): stable across 100 payloads in each
// time mode
// ---------------------------------------------------------------------------

/// Sends 100 payloads one minute apart, each received with up to 900 ms of
/// link latency, and returns every start the sink saw.
std::vector<std::int64_t> HundredStarts(const LeafReceiverMetricsTest& t,
                                        mts::SdkLeafReceiver& rx,
                                        const Header& first)
{
    constexpr int kPayloads = 100;
    constexpr std::int64_t kMinute = 60 * kSecond;
    constexpr std::int64_t kLatencyStep = 9'000'000;
    std::vector<std::int64_t> starts;
    for (int i = 0; i < kPayloads; ++i)
    {
        Header h = first;
        h.seq = i + 1;
        const std::int64_t elapsed = std::int64_t{i} * kMinute;
        if (h.encode_time.has_value())
        {
            h.encode_time = *h.encode_time + elapsed;
        }
        const std::int64_t received = kArrival + elapsed + ((i % 100) * kLatencyStep);
        auto payload =
            Metrics(Reserved(h), {CumulativeSum({Point(i, kAttach, kEncode + elapsed)})});
        EXPECT_EQ(t.Send(rx, std::move(payload), received).status, mt::IngestStatus::Accepted);
        starts.push_back(t.LastStart());
    }
    return starts;
}

void ExpectAllEqual(const std::vector<std::int64_t>& starts, std::int64_t expected)
{
    ASSERT_FALSE(starts.empty());
    for (const auto s : starts)
    {
        EXPECT_EQ(s, expected);
    }
}

TEST_F(LeafReceiverMetricsTest, ConcentratorStampedWithAClockStartsAtArrivalMinusTimeSinceAttach)
{
    auto rx = Make();
    ExpectAllEqual(HundredStarts(*this, *rx, {.mode = mt::LeafTimeMode::ConcentratorStamped}),
                   kArrival - (kEncode - kAttach));
}

TEST_F(LeafReceiverMetricsTest, ConcentratorStampedWithNoClockStartsAtTheFirstArrival)
{
    auto rx = Make();
    ExpectAllEqual(
        HundredStarts(*this,
                      *rx,
                      {.mode = mt::LeafTimeMode::ConcentratorStamped, .encode_time = std::nullopt}),
        kArrival);
}

TEST_F(LeafReceiverMetricsTest, BootRelativeStartsAtArrivalMinusTimeSinceAttach)
{
    auto rx = Make();
    ExpectAllEqual(
        HundredStarts(*this, *rx, {.mode = mt::LeafTimeMode::BootRelative, .boot_id = 7}),
        kArrival - (kEncode - kAttach));
}

TEST_F(LeafReceiverMetricsTest, SyncRelativeStartsAtTheEncodeTimeMinusTimeSinceAttach)
{
    options.max_clock_skew = std::chrono::hours{24 * 365};
    auto rx = Make();
    // Synced: the leaf's clock is Unix, so its encode time is one too.
    constexpr std::int64_t kUnixEncode = kArrival - (2 * kSecond);
    const Header synced{
        .mode = mt::LeafTimeMode::SyncRelative, .encode_time = kUnixEncode, .sync_age = kSecond};
    std::vector<std::int64_t> starts;
    for (int i = 0; i < 100; ++i)
    {
        Header h = synced;
        h.seq = i + 1;
        h.encode_time = kUnixEncode + (std::int64_t{i} * kSecond);
        auto payload =
            Metrics(Reserved(h),
                    {CumulativeSum({Point(i, kUnixEncode - (kEncode - kAttach), *h.encode_time)})});
        (void)Send(*rx,
                   std::move(payload),
                   kArrival + (std::int64_t{i} * kSecond) + (std::int64_t{i} * 1000));
        starts.push_back(LastStart());
    }
    ExpectAllEqual(starts, kUnixEncode - (kEncode - kAttach));
}

TEST_F(LeafReceiverMetricsTest, TheTimeIsCorrectedByTheModeAndNeverPrecedesTheStart)
{
    auto rx = Make();
    // Concentrator-stamped with a clock: t' = t + (R - E).
    (void)Send(*rx, LeafPayload({.seq = 1}), kArrival);
    EXPECT_EQ(LastTime(), kArrival);
    // A second payload that arrives faster than the first: its corrected time
    // is before the cached start, which is pulled back to it.
    auto h = Header{.seq = 2, .encode_time = kEncode + kSecond};
    (void)Send(*rx,
               Metrics(Reserved(h), {CumulativeSum({Point(1, kAttach, kEncode + kSecond)})}),
               kArrival - (kEncode - kAttach) - kSecond + 1);
    EXPECT_LE(LastStart(), LastTime());
}

TEST_F(LeafReceiverMetricsTest, AStaleSyncFallsBackToTheArrivalAndCountsIt)
{
    auto rx = Make();
    // A sync an hour and a second old is not trusted (max_sync_age, 1 h).
    const auto r = Send(
        *rx, LeafPayload({.mode = mt::LeafTimeMode::SyncRelative, .sync_age = 3601 * kSecond}));
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(rx->Stats().time_fallbacks, 1U);
    EXPECT_EQ(LastStart(), kArrival - (kEncode - kAttach));
}

TEST_F(LeafReceiverMetricsTest, APayloadWithNoPointsSetsNoStart)
{
    auto rx = Make();
    const auto empty = Send(*rx, Metrics(Reserved({.seq = 1}), {}));
    EXPECT_EQ(empty.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(empty.metric_points_accepted, 0U);
    // The first payload with a point sets it, from its own arrival.
    (void)Send(*rx, LeafPayload({.seq = 2}), kArrival + kSecond);
    EXPECT_EQ(LastStart(), kArrival + kSecond - (kEncode - kAttach));
}

// A batch with no point is never offered: it would be an empty snapshot of a
// leaf, or a full node's FIFO entry that the queue's point cap cannot see.
TEST_F(LeafReceiverMetricsTest, APayloadWithNoPointIsNeverOffered)
{
    auto rx = Make();
    EXPECT_EQ(Send(*rx, Metrics(Reserved({.seq = 1}), {})).status, mt::IngestStatus::Accepted);
    EXPECT_TRUE(metrics_sink.offered.empty());
    EXPECT_EQ(rx->Stats().metric_payloads_accepted, 1U);
}

// A dropped payload is reported the same whether or not it had points.
TEST_F(LeafReceiverMetricsTest, ADroppedPayloadWithNoPointIsNotReportedAccepted)
{
    auto rx = Make();
    (void)Send(*rx, Metrics(Reserved({.seq = 2}), {}));
    const auto duplicate = Send(*rx, Metrics(Reserved({.seq = 2}), {}));
    EXPECT_EQ(duplicate.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(duplicate.metric_points_dropped, 0U);
    const auto late = Send(*rx, Metrics(Reserved({.seq = 1}), {}));
    EXPECT_EQ(late.status, mt::IngestStatus::PartiallyAccepted);
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.payloads_duplicate, 1U);
    EXPECT_EQ(stats.payloads_stale, 1U);
}

TEST_F(LeafReceiverMetricsTest, AFullNodesSummaryOnlyPayloadIsCountedAndNotOffered)
{
    options.default_time_mode = mt::LeafTimeMode::Unix;
    auto rx = Make();
    auto payload = Metrics({{.key = "service.name", .value = std::string{"node"}}}, {});
    payload.summary_metrics = 2;
    payload.summary_points = 5;
    const auto r = Send(*rx, std::move(payload));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_accepted, 0U);
    EXPECT_EQ(r.metric_points_dropped, 5U);
    EXPECT_TRUE(metrics_sink.offered.empty());
}

TEST_F(LeafReceiverMetricsTest, AHistogramOnlyPayloadSetsTheStartFromItsPoint)
{
    auto rx = Make();
    EXPECT_EQ(Send(*rx, Metrics(Reserved({}), {HistogramMetric(Histogram(1, 2))})).status,
              mt::IngestStatus::Accepted);
    const auto& h =
        std::get<mti::HistogramData>(metrics_sink.offered.back().scopes.at(0).metrics.at(0).data);
    EXPECT_EQ(NsOf(h.points.at(0).start_time), kArrival - (kEncode - kAttach));
}

TEST_F(LeafReceiverMetricsTest, AnOversizedMetricsPayloadIsTooLargeUndecoded)
{
    options.max_payload_bytes = 1;
    auto rx = Make();
    const std::byte two[2] = {};
    auto request = MetricsRequest();
    request.payload = two;
    EXPECT_EQ(rx->Ingest(request).status, mt::IngestStatus::TooLarge);
    EXPECT_EQ(metrics_decoder->decode_call_count, 0);
    EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadTooLarge), 1U);
}

// A sync-relative leaf sends as concentrator-stamped until it syncs (design
// §4.3 "Pre-sync payloads"): the start cached then is not moved by the sync.
TEST_F(LeafReceiverMetricsTest, AStartCachedBeforeTheSyncIsNotMovedByIt)
{
    options.max_clock_skew = std::chrono::hours{24 * 365};
    auto rx = Make();
    (void)Send(
        *rx, LeafPayload({.seq = 1, .mode = mt::LeafTimeMode::ConcentratorStamped}), kArrival);
    const std::int64_t start = LastStart();
    EXPECT_EQ(start, kArrival - (kEncode - kAttach));

    // Synced: Unix encode times, one second after the concentrator's clock.
    for (std::int64_t seq = 2; seq <= 4; ++seq)
    {
        const std::int64_t unix_encode = kArrival + (seq * kSecond);
        const Header h{.seq = seq,
                       .mode = mt::LeafTimeMode::SyncRelative,
                       .encode_time = unix_encode,
                       .sync_age = kSecond};
        auto payload = Metrics(
            Reserved(h),
            {CumulativeSum(
                {Point(seq, unix_encode - (kEncode - kAttach) - (seq * kSecond), unix_encode)})});
        EXPECT_EQ(Send(*rx, std::move(payload), unix_encode).status, mt::IngestStatus::Accepted);
        EXPECT_EQ(LastStart(), start) << seq;
        EXPECT_EQ(LastTime(), unix_encode) << "trusted: t' = t";
    }
    EXPECT_EQ(rx->Stats().leaf_restarts, 0U);
}

// A concentrator that meets a leaf part-way through its boot (it restarted,
// or evicted the leaf) still reconstructs the start from the time since
// attach, not from the first payload it happens to see.
TEST_F(LeafReceiverMetricsTest, AFreshReceiverMeetingALeafLateReconstructsItsStart)
{
    constexpr std::int64_t kUp = 3600 * kSecond;
    auto rx = Make();
    const auto stamped = Send(*rx,
                              Metrics(Reserved({.seq = 50, .encode_time = kAttach + kUp}),
                                      {CumulativeSum({Point(1, kAttach, kAttach + kUp)})}),
                              kArrival);
    EXPECT_EQ(stamped.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(LastStart(), kArrival - kUp);
    EXPECT_EQ(LastTime(), kArrival);
    EXPECT_EQ(rx->Stats().payloads_lost, 0U);

    options.max_clock_skew = std::chrono::hours{24 * 365};
    auto synced_rx = Make();
    constexpr std::int64_t kUnixEncode = kArrival - kSecond;
    (void)Send(*synced_rx,
               Metrics(Reserved({.seq = 50,
                                 .mode = mt::LeafTimeMode::SyncRelative,
                                 .encode_time = kUnixEncode,
                                 .sync_age = kSecond}),
                       {CumulativeSum({Point(1, kUnixEncode - kUp, kUnixEncode)})}),
               kArrival);
    EXPECT_EQ(LastStart(), kUnixEncode - kUp);
    EXPECT_NE(LastStart(), LastTime());
}

// ---------------------------------------------------------------------------
// Reboots: each trigger re-maps the start and counts leaf_restarts
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverMetricsTest, EachRebootTriggerRemapsTheStart)
{
    auto rx = Make();
    std::int64_t received = kArrival;
    std::uint64_t restarts = 0;
    const auto expect_remap = [&](const Header& h, const char* trigger)
    {
        received += 100 * kSecond;
        (void)Send(*rx, LeafPayload(h), received);
        ++restarts;
        EXPECT_EQ(rx->Stats().leaf_restarts, restarts) << trigger;
        EXPECT_EQ(LastStart(), received - (kEncode - kAttach)) << trigger;
    };
    (void)Send(*rx, LeafPayload({.seq = 1, .encode_time = 500 * kSecond}), received);
    (void)Send(*rx, LeafPayload({.seq = 100, .encode_time = 600 * kSecond}), received);
    // A second seq 1 that is not an exact duplicate.
    expect_remap({.seq = 1, .encode_time = kEncode}, "second seq 1");
    (void)Send(*rx, LeafPayload({.seq = 100, .encode_time = 600 * kSecond}), received);
    // A seq beyond the reorder window.
    expect_remap({.seq = 2, .encode_time = 601 * kSecond}, "seq beyond the window");
    // An uptime more than 60 s below the highest seen.
    expect_remap({.seq = 3, .encode_time = kEncode}, "uptime fell");
    // A boot_id: adopted first, then a new one.
    (void)Send(*rx, LeafPayload({.seq = 4, .encode_time = kEncode, .boot_id = 7}), received);
    EXPECT_EQ(rx->Stats().leaf_restarts, restarts) << "the first boot_id is adopted";
    expect_remap({.seq = 1, .encode_time = kEncode, .boot_id = 8}, "new boot_id");
}

/// @p h's payload from a leaf on firmware @p version, with one attribute too
/// long for the Resource budget of `ADroppedPayloadLeavesTheLeafTableAlone`.
mti::DecodedResourceMetrics FirmwarePayload(const Header& h, std::string version)
{
    auto rm = LeafPayload(h);
    rm.resource.push_back({.key = "service.version", .value = std::move(version)});
    rm.resource.push_back({.key = "long", .value = std::string(200, 'x')});
    return rm;
}

// A payload that is not accepted changes no state (design §4.3): not the
// cached Resource, whatever it declares, nor what is counted for one.
TEST_F(LeafReceiverMetricsTest, ADroppedPayloadLeavesTheLeafTableAlone)
{
    options.max_leaves = 2;
    options.max_leaf_resource_bytes = 128;
    auto rx = Make();
    (void)Send(*rx, FirmwarePayload({.seq = 5, .boot_id = 7}, "old"));
    (void)Send(*rx, FirmwarePayload({.seq = 1, .boot_id = 7}, "other"), kArrival, "other-leaf");
    const auto other = metrics_sink.offered.back().scopes.at(0).resource;
    (void)Send(*rx, FirmwarePayload({.seq = 1, .boot_id = 8}, "new"));
    (void)Send(*rx, FirmwarePayload({.seq = 2, .boot_id = 8}, "new"));
    const auto current = metrics_sink.offered.back().scopes.at(0).resource;
    ASSERT_EQ(metrics_sink.offered.size(), 4U);
    const auto before = rx->Stats();
    ASSERT_EQ(before.resource_attributes_dropped, 3U) << "one per Resource resolved";

    for (const Header& h : {Header{.seq = 6, .boot_id = 7},   // stale: the previous boot's
                            Header{.seq = 2, .boot_id = 8},   // a duplicate
                            Header{.seq = 1, .boot_id = 8}})  // late
    {
        EXPECT_EQ(Send(*rx, FirmwarePayload(h, "old")).status, mt::IngestStatus::PartiallyAccepted);
    }
    const auto after = rx->Stats();
    EXPECT_EQ(after.payloads_stale, 2U);
    EXPECT_EQ(after.payloads_duplicate, 1U);
    EXPECT_EQ(after.resource_attributes_dropped, before.resource_attributes_dropped);
    EXPECT_EQ(after.leaves_evicted, 0U);

    (void)Send(*rx, FirmwarePayload({.seq = 3, .boot_id = 8}, "new"));
    EXPECT_EQ(metrics_sink.offered.back().scopes.at(0).resource, current)
        << "still the cached Resource, not one resolved again";
    (void)Send(*rx, FirmwarePayload({.seq = 2, .boot_id = 7}, "other"), kArrival, "other-leaf");
    EXPECT_EQ(metrics_sink.offered.back().scopes.at(0).resource, other);
    EXPECT_EQ(rx->Stats().resource_attributes_dropped, before.resource_attributes_dropped);
}

TEST_F(LeafReceiverMetricsTest, APreviousBootPayloadIsStaleAndMovesNothing)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 5, .boot_id = 7}));
    (void)Send(*rx, LeafPayload({.seq = 1, .boot_id = 8}), kArrival + kSecond);
    ASSERT_EQ(rx->Stats().leaf_restarts, 1U);
    const std::int64_t start = LastStart();

    const auto stale = Send(*rx, LeafPayload({.seq = 6, .boot_id = 7}), kArrival + (2 * kSecond));
    EXPECT_EQ(stale.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(stale.metric_points_dropped, 1U);
    EXPECT_EQ(metrics_sink.offered.size(), 2U);

    (void)Send(*rx, LeafPayload({.seq = 2, .boot_id = 8}), kArrival + (3 * kSecond));
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.payloads_stale, 1U);
    EXPECT_EQ(stats.leaf_restarts, 1U);
    EXPECT_EQ(stats.payloads_lost, 0U);
    EXPECT_EQ(LastStart(), start);
}

/// A boot-relative trace payload of one span from boot @p boot_id.
std::vector<mti::DecodedResourceSpans> TracePayload(std::int64_t boot_id,
                                                    std::int64_t encoded = kEncode)
{
    mti::DecodedResourceSpans rs;
    rs.resource = {{.key = "microtel.leaf.proto", .value = std::int64_t{1}},
                   {.key = "microtel.leaf.time_mode",
                    .value = static_cast<std::int64_t>(mt::LeafTimeMode::BootRelative)},
                   {.key = "microtel.leaf.encode_time", .value = encoded},
                   {.key = "microtel.leaf.boot_id", .value = boot_id}};
    mti::SpanRecord span;
    mt::TraceId::Bytes t{};
    t.fill(1);
    mt::SpanId::Bytes s{};
    s.fill(2);
    span.context = mt::SpanContext{.trace_id = mt::TraceId{t}, .span_id = mt::SpanId{s}};
    span.start_time = Ns(kAttach);
    span.end_time = Ns(encoded);
    rs.scopes.push_back(mti::DecodedScopeSpans{.scope = {}, .spans = {span}});
    std::vector<mti::DecodedResourceSpans> v;
    v.push_back(std::move(rs));
    return v;
}

mt::IngestRequest TraceRequest(std::int64_t received = kArrival)
{
    return mt::IngestRequest{.leaf_id = kLeaf,
                             .payload = std::span<const std::byte>{kOneByte},
                             .received_at = Ns(received)};
}

TEST_F(LeafReceiverMetricsTest, ATracePayloadWithANewBootIdIsARebootForMetricsToo)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 9, .boot_id = 7}));
    trace_decoder->result_to_return = TracePayload(8);
    EXPECT_EQ(rx->Ingest(TraceRequest()).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(rx->Stats().leaf_restarts, 1U);

    // The new boot's metrics count from its own seq 1, from a new start.
    (void)Send(*rx, LeafPayload({.seq = 2, .boot_id = 8}), kArrival + kSecond);
    EXPECT_EQ(rx->Stats().payloads_lost, 1U);
    EXPECT_EQ(LastStart(), kArrival + kSecond - (kEncode - kAttach));
}

TEST_F(LeafReceiverMetricsTest, ADelayedTraceOfThePreviousBootIsForwardedAndMovesNothing)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1, .boot_id = 7}));
    (void)Send(*rx, LeafPayload({.seq = 1, .boot_id = 8}), kArrival + kSecond);
    const std::int64_t start = LastStart();
    trace_decoder->result_to_return = TracePayload(7);
    const auto r = rx->Ingest(TraceRequest());
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.spans_accepted, 1U);
    EXPECT_EQ(processor.received_spans.size(), 1U);

    (void)Send(*rx, LeafPayload({.seq = 2, .boot_id = 8}), kArrival + (2 * kSecond));
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.leaf_restarts, 1U);
    EXPECT_EQ(stats.payloads_stale, 0U) << "a forwarded trace is not stale";
    EXPECT_EQ(stats.trace_payloads_accepted, 1U);
    EXPECT_EQ(stats.payloads_accepted, 4U);
    EXPECT_EQ(LastStart(), start);
}

TEST_F(LeafReceiverMetricsTest, EvictingALeafWithACachedStartCountsARemap)
{
    options.max_leaves = 1;
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1}), kArrival, "a");
    (void)Send(*rx, LeafPayload({.seq = 1}), kArrival, "b");
    EXPECT_EQ(rx->Stats().metric_starts_remapped, 1U);
    EXPECT_EQ(rx->Stats().leaves_evicted, 1U);
}

// Design §4.2: evicting a leaf drops its undrained snapshots, so the metrics
// sink is told of every eviction, whichever signal's payload caused it.
TEST_F(LeafReceiverMetricsTest, TheSinkIsToldOfAnEvictedLeafBeforeTheEvictorsOwnBatch)
{
    options.max_leaves = 1;
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1}), kArrival, "a");
    ASSERT_EQ(metrics_sink.offered.size(), 1U);
    EXPECT_NE(metrics_sink.offered.front().incarnation, 0U);
    EXPECT_TRUE(metrics_sink.dropped_leaves.empty());

    (void)Send(*rx, LeafPayload({.seq = 1}), kArrival, "b");
    ASSERT_EQ(metrics_sink.dropped_leaves.size(), 1U);
    EXPECT_EQ(metrics_sink.dropped_leaves.front().id, "a");
    EXPECT_EQ(metrics_sink.dropped_leaves.front().incarnation,
              metrics_sink.offered.front().incarnation);

    (void)Send(*rx, LeafPayload({.seq = 2}), kArrival, "a");
    ASSERT_EQ(metrics_sink.offered.size(), 3U);
    EXPECT_GT(metrics_sink.offered.back().incarnation, metrics_sink.offered.front().incarnation);
}

TEST_F(LeafReceiverMetricsTest, ATracePayloadsEvictionReachesTheSinkToo)
{
    options.max_leaves = 1;
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1}), kArrival, "a");
    trace_decoder->result_to_return = TracePayload(7);
    auto request = MetricsRequest(kArrival, "b");
    request.signal = mt::LeafSignal::Traces;
    EXPECT_EQ(rx->Ingest(request).status, mt::IngestStatus::Accepted);
    ASSERT_EQ(metrics_sink.dropped_leaves.size(), 1U);
    EXPECT_EQ(metrics_sink.dropped_leaves.front().id, "a");
}

// ---------------------------------------------------------------------------
// The leaf's own payloads, through the real decoder
// ---------------------------------------------------------------------------

std::vector<std::byte> ReadVector(const std::filesystem::path& path)
{
    const std::ifstream in{path, std::ios::binary};
    const std::vector<char> chars{std::istreambuf_iterator<char>{in.rdbuf()},
                                  std::istreambuf_iterator<char>{}};
    std::vector<std::byte> out;
    out.reserve(chars.size());
    for (const char c : chars)
    {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

// Every committed golden metrics vector the leaf encodes (tests/leaf/vectors)
// passes the envelope and validation, and is refused under any other signal.
/// A receiver with both upb decoders in place of the mocks.
std::unique_ptr<mts::SdkLeafReceiver> RealDecoders(LeafReceiverMetricsTest& t)
{
    return std::make_unique<mts::SdkLeafReceiver>(
        t.options,
        mts::LeafReceiverDeps{
            .owner = nullptr,
            .sampler = &t.sampler,
            .processor = &t.processor,
            .batch_processor = nullptr,
            .diagnostics = &t.sink,
            .decoder = std::make_unique<mt::wire::OtlpTraceDecoder>(),
            .span_limits = {},
            .clock = &t.wall,
            .steady_clock = &t.steady,
            .metrics_decoder = std::make_unique<mt::wire::OtlpMetricsDecoder>(),
            .metrics_sink = &t.metrics_sink,
        });
}

TEST_F(LeafReceiverMetricsTest, TheLeafsGoldenMetricsVectorsAreAccepted)
{
    const auto real = RealDecoders(*this);
    int seen = 0;
    for (const auto& entry : std::filesystem::directory_iterator{MICROTEL_LEAF_VECTORS_DIR})
    {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("metrics_") || entry.path().extension() != ".bin")
        {
            continue;
        }
        ++seen;
        const auto bytes = ReadVector(entry.path());
        // A leaf id of its own per vector, so each starts its own sequence.
        const std::string metrics_id = name + "-metrics";
        const mt::IngestRequest request{.leaf_id = metrics_id,
                                        .payload = bytes,
                                        .received_at = Ns(kArrival),
                                        .signal = mt::LeafSignal::Metrics};
        const auto r = real->Ingest(request);
        EXPECT_EQ(r.status, mt::IngestStatus::Accepted) << name;
        EXPECT_GT(r.metric_points_accepted, 0U) << name;
        EXPECT_EQ(r.metric_points_dropped, 0U) << name;

        // The same bytes under the other signal, through the real trace
        // decoder: the request type disagrees.
        auto as_traces = request;
        as_traces.leaf_id = name;
        as_traces.signal = mt::LeafSignal::Traces;
        EXPECT_EQ(real->Ingest(as_traces).status, mt::IngestStatus::Malformed) << name;
    }
    EXPECT_GE(seen, 6);
    EXPECT_EQ(metrics_sink.offered.size(), static_cast<std::size_t>(seen));
    EXPECT_TRUE(processor.received_spans.empty());
}

// The leaf's golden trace vectors, which the receiver accepts as traces, are
// Malformed as metrics: the envelope's request type disagrees.
TEST_F(LeafReceiverMetricsTest, TheLeafsGoldenTraceVectorsAreMalformedAsMetrics)
{
    const auto real = RealDecoders(*this);
    std::size_t traces_accepted = 0;
    for (const char* const name : {"one_span.bin", "events.bin", "time_boot_relative.bin"})
    {
        const auto bytes = ReadVector(std::filesystem::path{MICROTEL_LEAF_VECTORS_DIR} / name);
        mt::IngestRequest request{.leaf_id = name,
                                  .payload = bytes,
                                  .received_at = Ns(kArrival),
                                  .signal = mt::LeafSignal::Traces};
        const auto as_traces = real->Ingest(request);
        EXPECT_EQ(as_traces.status, mt::IngestStatus::Accepted) << name;
        traces_accepted += as_traces.spans_accepted;

        request.signal = mt::LeafSignal::Metrics;
        request.leaf_id = std::string_view{"other"};
        EXPECT_EQ(real->Ingest(request).status, mt::IngestStatus::Malformed) << name;
    }
    EXPECT_GT(traces_accepted, 0U);
    EXPECT_TRUE(metrics_sink.offered.empty());
}

// ---------------------------------------------------------------------------
// Concurrency: one leaf's boot state, from many Ingest callers at once
// ---------------------------------------------------------------------------

/// A sink that only counts, safe from any thread. Test-local: the shared mock
/// is single-threaded.
class CountingSink : public mts::ILeafMetricsSink
{
public:
    std::atomic<std::uint64_t> offered{0};

    [[nodiscard]] bool Offer(mts::LeafMetricsBatch&& batch) noexcept override
    {
        const mts::LeafMetricsBatch taken = std::move(batch);
        offered.fetch_add(1, std::memory_order_relaxed);
        return taken.points > 0;
    }

    void DropLeaf(const mts::EvictedLeaf& /*leaf*/) noexcept override {}
};

std::vector<std::byte> EncodedLeafPayload(std::int64_t seq)
{
    const mti::MetricBatchHandle batch{
        std::vector<mti::MetricRecord>{CumulativeSum({Point(seq)})},
        std::make_shared<const mt::Resource>(Reserved({.seq = seq})),
        mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}};
    mt::wire::OtlpEncoder encoder;
    const auto payload = encoder.Encode(batch);
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

void SendAll(mts::SdkLeafReceiver* receiver, const std::vector<std::vector<std::byte>>& payloads)
{
    for (const auto& bytes : payloads)
    {
        (void)receiver->Ingest(mt::IngestRequest{.leaf_id = kLeaf,
                                                 .payload = bytes,
                                                 .received_at = Ns(kArrival),
                                                 .signal = mt::LeafSignal::Metrics});
    }
}

// Every payload of one leaf, sent by several threads at once, is decided
// exactly once: accepted, a duplicate or late. Run under TSAN in CI.
TEST_F(LeafReceiverMetricsTest, ConcurrentPayloadsOfOneLeafAreEachDecidedOnce)
{
    constexpr int kThreads = 4;
    // Within the reorder window, so no interleaving can look like a reboot.
    constexpr int kPerThread = static_cast<int>(mts::kLeafReorderWindow) - 4;
    CountingSink counting;
    const auto rx = std::make_unique<mts::SdkLeafReceiver>(
        options,
        mts::LeafReceiverDeps{
            .owner = nullptr,
            .sampler = &sampler,
            .processor = &processor,
            .batch_processor = nullptr,
            .diagnostics = &sink,
            .decoder = std::make_unique<mtm::MockOtlpTraceDecoder>(),
            .span_limits = {},
            .clock = &wall,
            .steady_clock = &steady,
            .metrics_decoder = std::make_unique<mt::wire::OtlpMetricsDecoder>(),
            .metrics_sink = &counting,
        });
    std::vector<std::vector<std::byte>> payloads;
    payloads.reserve(kPerThread);
    for (int i = 1; i <= kPerThread; ++i)
    {
        payloads.push_back(EncodedLeafPayload(i));
    }
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(SendAll, rx.get(), std::cref(payloads));
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.metric_payloads_accepted + stats.payloads_duplicate + stats.payloads_stale,
              static_cast<std::uint64_t>(kThreads * kPerThread));
    EXPECT_EQ(counting.offered.load(), stats.metric_payloads_accepted);
    EXPECT_LE(stats.metric_payloads_accepted, static_cast<std::uint64_t>(kPerThread))
        << "each seq is accepted at most once";
    EXPECT_EQ(stats.payloads_rejected, 0U);
    EXPECT_EQ(stats.leaf_restarts, 0U);
}

// ---------------------------------------------------------------------------
// Boot-relative leaves: the anchor follows the boot epoch (§4.3, §5.4)
// ---------------------------------------------------------------------------

/// A boot-relative metrics header encoded at @p encoded, from boot
/// @p boot_id (none when 0).
Header BootRelative(std::int64_t seq, std::int64_t encoded, std::int64_t boot_id = 0)
{
    return Header{.seq = seq,
                  .mode = mt::LeafTimeMode::BootRelative,
                  .encode_time = encoded,
                  .boot_id = boot_id == 0 ? std::nullopt : std::optional<std::int64_t>{boot_id}};
}

/// After a reboot the old boot's anchor samples are gone at once: the new
/// boot's first payload is corrected by its own sample, and its start is the
/// arrival less the time since attach, not pulled up to its time.
void ExpectRebootReanchors(LeafReceiverMetricsTest& t, std::int64_t old_boot, std::int64_t new_boot)
{
    auto rx = t.Make();
    constexpr std::int64_t kLongUp = 5000 * kSecond;
    // The old boot, long up: anchor R - E = kArrival - kLongUp.
    (void)t.Send(*rx, LeafPayload(BootRelative(1, kLongUp, old_boot)), kArrival);
    (void)t.Send(
        *rx, LeafPayload(BootRelative(2, kLongUp + kSecond, old_boot)), kArrival + kSecond);
    // The new boot, encoded one minute after its attach.
    constexpr std::int64_t kReceived = kArrival + (10 * kSecond);
    const auto r = t.Send(*rx, LeafPayload(BootRelative(1, kEncode, new_boot)), kReceived);
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(rx->Stats().leaf_restarts, 1U);
    EXPECT_EQ(t.LastTime(), kReceived) << "t' = E + (R - E) from the new boot's own sample";
    EXPECT_EQ(t.LastStart(), kReceived - (kEncode - kAttach));
}

TEST_F(LeafReceiverMetricsTest, ABootRelativeRebootWithoutABootIdReanchorsAtOnce)
{
    ExpectRebootReanchors(*this, 0, 0);
}

TEST_F(LeafReceiverMetricsTest, ABootRelativeRebootWithANewBootIdReanchorsAtOnce)
{
    ExpectRebootReanchors(*this, 7, 8);
}

// A delayed trace of the previous boot is forwarded, corrected as
// concentrator-stamped, and leaves the current boot's anchor, restarts and
// start as they were.
TEST_F(LeafReceiverMetricsTest, ADelayedBootRelativeTraceOfThePreviousBootTouchesNoAnchor)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload(BootRelative(1, kEncode, 7)), kArrival);
    // Boot 8: two samples with offset B = kArrival - kEncode.
    (void)Send(*rx, LeafPayload(BootRelative(1, kEncode, 8)), kArrival);
    (void)Send(*rx, LeafPayload(BootRelative(2, kEncode + kSecond, 8)), kArrival + kSecond);
    const std::int64_t start = LastStart();

    trace_decoder->result_to_return = TracePayload(7, 3 * kEncode);
    constexpr std::int64_t kTraceReceived = kArrival + (5 * kSecond);
    const auto trace = rx->Ingest(TraceRequest(kTraceReceived));
    EXPECT_EQ(trace.status, mt::IngestStatus::Accepted);
    ASSERT_EQ(processor.received_spans.size(), 1U);
    EXPECT_EQ(NsOf(processor.received_spans[0].end_time), kTraceReceived)
        << "concentrator-stamped: t' = t + (R - E)";

    // A boot-8 payload with 50 s more latency: the anchor is still the
    // second-smallest of boot 8's samples, B, not this payload's own offset.
    constexpr std::int64_t kLate = 50 * kSecond;
    (void)Send(*rx,
               LeafPayload(BootRelative(3, kEncode + (2 * kSecond), 8)),
               kArrival + (2 * kSecond) + kLate);
    EXPECT_EQ(LastTime(), kArrival + (2 * kSecond)) << "t' = E + B";
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.leaf_restarts, 1U);
    EXPECT_EQ(LastStart(), start);
}

// Boot-relative metrics and traces of one leaf from several threads at once,
// across a reboot a trace announces: each boot decision and its anchor sample
// are taken under one lock, so every accepted batch still has start <= time.
// Run under TSAN in CI.
class OrderCheckingSink : public mts::ILeafMetricsSink
{
public:
    std::atomic<std::uint64_t> offered{0};
    std::atomic<bool> out_of_order{false};

    [[nodiscard]] bool Offer(mts::LeafMetricsBatch&& batch) noexcept override
    {
        const mts::LeafMetricsBatch taken = std::move(batch);
        const auto& p = FirstNumberPoint(taken);
        if (p.start_time > p.time)
        {
            out_of_order.store(true, std::memory_order_relaxed);
        }
        offered.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void DropLeaf(const mts::EvictedLeaf& /*leaf*/) noexcept override {}
};

std::vector<std::byte> EncodedBootRelative(std::int64_t seq, std::int64_t boot_id)
{
    const std::int64_t encoded = kEncode + (seq * kSecond);
    const mti::MetricBatchHandle batch{
        std::vector<mti::MetricRecord>{
            CumulativeSum({Point(seq, encoded - (kEncode - kAttach), encoded)})},
        std::make_shared<const mt::Resource>(Reserved(BootRelative(seq, encoded, boot_id))),
        mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}};
    mt::wire::OtlpEncoder encoder;
    const auto payload = encoder.Encode(batch);
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

std::vector<std::byte> EncodedBootRelativeTrace(std::int64_t boot_id)
{
    auto spans = TracePayload(boot_id).front().scopes.front().spans;
    const mti::BatchHandle batch{
        std::move(spans),
        std::make_shared<const mt::Resource>(TracePayload(boot_id).front().resource),
        mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}};
    mt::wire::OtlpEncoder encoder;
    const auto payload = encoder.Encode(batch);
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

void SendSignal(mts::SdkLeafReceiver* receiver,
                const std::vector<std::vector<std::byte>>& payloads,
                mt::LeafSignal signal)
{
    std::int64_t received = kArrival;
    for (const auto& bytes : payloads)
    {
        received += kSecond;
        (void)receiver->Ingest(mt::IngestRequest{
            .leaf_id = kLeaf, .payload = bytes, .received_at = Ns(received), .signal = signal});
    }
}

TEST_F(LeafReceiverMetricsTest, ConcurrentBootRelativePayloadsAcrossARebootKeepStartBeforeTime)
{
    constexpr int kPerBoot = 30;
    OrderCheckingSink checking;
    const auto rx = std::make_unique<mts::SdkLeafReceiver>(
        options,
        mts::LeafReceiverDeps{
            .owner = nullptr,
            .sampler = &sampler,
            .processor = &processor,
            .batch_processor = nullptr,
            .diagnostics = &sink,
            .decoder = std::make_unique<mt::wire::OtlpTraceDecoder>(),
            .span_limits = {},
            .clock = &wall,
            .steady_clock = &steady,
            .metrics_decoder = std::make_unique<mt::wire::OtlpMetricsDecoder>(),
            .metrics_sink = &checking,
        });
    std::vector<std::vector<std::byte>> boot7;
    std::vector<std::vector<std::byte>> boot8;
    for (int i = 1; i <= kPerBoot; ++i)
    {
        boot7.push_back(EncodedBootRelative(i, 7));
        boot8.push_back(EncodedBootRelative(i, 8));
    }
    const std::vector<std::vector<std::byte>> traces{
        EncodedBootRelativeTrace(7), EncodedBootRelativeTrace(8), EncodedBootRelativeTrace(7)};
    std::vector<std::thread> threads;
    threads.emplace_back(SendSignal, rx.get(), std::cref(boot7), mt::LeafSignal::Metrics);
    threads.emplace_back(SendSignal, rx.get(), std::cref(boot8), mt::LeafSignal::Metrics);
    threads.emplace_back(SendSignal, rx.get(), std::cref(traces), mt::LeafSignal::Traces);
    for (auto& thread : threads)
    {
        thread.join();
    }
    const auto stats = rx->Stats();
    EXPECT_FALSE(checking.out_of_order.load());
    EXPECT_EQ(checking.offered.load(), stats.metric_payloads_accepted);
    EXPECT_EQ(stats.metric_payloads_accepted + stats.payloads_duplicate + stats.payloads_stale,
              static_cast<std::uint64_t>(2 * kPerBoot));
    EXPECT_EQ(stats.payloads_rejected, 0U);
}

}  // namespace
