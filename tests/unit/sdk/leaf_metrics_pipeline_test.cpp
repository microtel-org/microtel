// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The leaf metrics pipeline in a Provider (docs/leaf-metrics-logs-design.md
// §4.1, §4.2; ICP 0050): metrics payloads are taken when a leaf receiver and a
// metric exporter are both configured and are Disabled otherwise, and every
// collection — the periodic tick, ForceFlush's and Shutdown's final one —
// exports what was accepted before it. Real upb decoder and encoder; the
// exporter is the dumb mock.

#include "microtel/attribute.hpp"
#include "microtel/export_transport.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/sampler.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/meter.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sampler.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "fakes/fake_export_transport.hpp"
#include "mocks/mock_exporter.hpp"
#include "mocks/mock_metric_exporter.hpp"
#include "mocks/mock_span_processor.hpp"
#include "mocks/mock_transport.hpp"
#include "sdk/diagnostics_counters.hpp"
#include "sdk/sdk_provider.hpp"
#include "wire/encoder/otlp_encoder.hpp"
#include "wire/encoder/otlp_metrics_decoder.hpp"
#include "wire/encoder/otlp_trace_decoder.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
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

using namespace std::chrono_literals;

namespace
{

constexpr auto kTimeout = std::chrono::seconds(10);
constexpr auto kNeverTicks = std::chrono::milliseconds(3'600'000);

std::chrono::system_clock::time_point Ns(std::int64_t ns)
{
    return std::chrono::system_clock::time_point{std::chrono::nanoseconds{ns}};
}

mti::MetricRecord Sum(std::int64_t value, mti::AggregationTemporality temporality)
{
    return mti::MetricRecord{.name = "burner.starts",
                             .description = "",
                             .unit = "",
                             .data = mti::SumData{.temporality = temporality,
                                                  .is_monotonic = true,
                                                  .points = {mti::NumberPoint{
                                                      .attributes = {},
                                                      .start_time = Ns(10),
                                                      .time = Ns(70),
                                                      .value = value,
                                                      .exemplars = {},
                                                  }}}};
}

std::vector<std::byte> Encoded(std::vector<mt::KeyValue> resource, mti::MetricRecord metric)
{
    std::vector<mti::MetricRecord> metrics;
    metrics.push_back(std::move(metric));
    const mti::MetricBatchHandle batch{
        std::move(metrics),
        std::make_shared<const mt::Resource>(std::move(resource)),
        mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}};
    mt::wire::OtlpEncoder encoder;
    const auto payload = encoder.Encode(batch);
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

/// A leaf's payload number @p seq, its counter at @p value.
std::vector<std::byte> LeafPayload(std::int64_t seq, std::int64_t value, std::int64_t boot_id = 7)
{
    return Encoded({{.key = "microtel.leaf.proto", .value = std::int64_t{2}},
                    {.key = "microtel.leaf.signal", .value = std::int64_t{1}},
                    {.key = "microtel.leaf.time_mode", .value = std::int64_t{0}},
                    {.key = "microtel.leaf.seq", .value = seq},
                    {.key = "microtel.leaf.encode_time", .value = std::int64_t{70}},
                    {.key = "microtel.leaf.boot_id", .value = boot_id}},
                   Sum(value, mti::AggregationTemporality::Cumulative));
}

/// A full node's delta payload.
std::vector<std::byte> NodePayload(std::int64_t value)
{
    return Encoded({{.key = "service.name", .value = std::string{"node"}}},
                   Sum(value, mti::AggregationTemporality::Delta));
}

/// A full node's delta payload of two ResourceMetrics, one point each.
std::vector<std::byte> TwoScopeNodePayload(std::int64_t first, std::int64_t second)
{
    auto bytes = NodePayload(first);
    const auto more = NodePayload(second);
    // OTLP requests join by concatenation: the one field is repeated.
    bytes.insert(bytes.end(), more.begin(), more.end());
    return bytes;
}

mt::IngestResult Ingest(mt::LeafReceiver& rx,
                        std::string_view id,
                        const std::vector<std::byte>& payload)
{
    return rx.Ingest(
        mt::IngestRequest{.leaf_id = id, .payload = payload, .signal = mt::LeafSignal::Metrics});
}

/// "node" is trusted as a full node.
mt::LeafReceiverOptions Options()
{
    mt::LeafReceiverOptions options;
    options.leaves = {{"node", mt::LeafConfig{.time_mode = mt::LeafTimeMode::Unix}}};
    return options;
}

struct Setup
{
    mt::LeafReceiverOptions leaf = Options();
    std::chrono::milliseconds interval = kNeverTicks;
    mt::TemporalityPreference temporality = mt::TemporalityPreference::Cumulative;
    bool metric_exporter = true;
    bool metrics_decoder = true;
};

/// A Provider in the concentrator role whose metric exporter is a mock.
struct Concentrator
{
    mtm::MockMetricExporter* exporter = nullptr;  // owned by the provider; null without one
    std::unique_ptr<mts::SdkProvider> provider;
    std::shared_ptr<mt::LeafReceiver> receiver;

    explicit Concentrator(Setup setup = {})
    {
        auto owned = setup.metric_exporter ? std::make_unique<mtm::MockMetricExporter>() : nullptr;
        exporter = owned.get();
        provider = std::make_unique<mts::SdkProvider>(mts::SdkProviderArgs{
            .diagnostics = std::make_unique<mts::DiagnosticsCounters>(),
            .transport = std::make_unique<mtm::MockTransport>(),
            .exporter = std::make_unique<mtm::MockExporter>(),
            .processor = std::make_unique<mtm::MockSpanProcessor>(),
            .resource = std::make_shared<const mt::Resource>(),
            .sampler = mt::MakeAlwaysOnSampler(),
            .metric_exporter = std::move(owned),
            .metric_interval = setup.interval,
            .metric_temporality = setup.temporality,
            .leaf_receiver = std::move(setup.leaf),
            .leaf_decoder = std::make_unique<mt::wire::OtlpTraceDecoder>(),
            .leaf_metrics_decoder =
                setup.metrics_decoder ? std::make_unique<mt::wire::OtlpMetricsDecoder>() : nullptr,
        });
        receiver = provider->GetLeafReceiver();
    }

    [[nodiscard]] std::uint64_t Drops(mt::DropReason reason) const
    {
        return provider->GetExporterHealth().drop_counters.at(static_cast<std::size_t>(reason));
    }

    /// The exported leaf and node points' values, in order.
    [[nodiscard]] std::vector<std::int64_t> LeafValues() const
    {
        const std::scoped_lock lk{exporter->scopes_mu};
        std::vector<std::int64_t> values;
        for (const auto& handle : exporter->exported_batches)
        {
            if (handle.Scope().name != "leaf-lib")
            {
                continue;
            }
            const std::span<const mti::MetricRecord> metrics = handle.Metrics();
            values.push_back(std::get<std::int64_t>(
                std::get<mti::SumData>(metrics.front().data).points.front().value));
        }
        return values;
    }
};

using V = std::vector<std::int64_t>;

// ---------------------------------------------------------------------------
// When there is a pipeline
// ---------------------------------------------------------------------------

TEST(LeafMetricsPipelineTest, OnlyAllocateAMetricsDecoderWithAMetricExporter)
{
    mts::SdkProviderArgs traces{};
    traces.EnableLeafReceiver({});
    EXPECT_NE(traces.leaf_decoder, nullptr);
    EXPECT_EQ(traces.leaf_metrics_decoder, nullptr);

    mts::SdkProviderArgs both{};
    both.metric_exporter = std::make_unique<mtm::MockMetricExporter>();
    both.EnableLeafReceiver({});
    EXPECT_NE(both.leaf_decoder, nullptr);
    EXPECT_NE(both.leaf_metrics_decoder, nullptr);
}

TEST(LeafMetricsPipelineTest, WithNoMetricExporterAMetricsPayloadIsDisabled)
{
    const Concentrator c{{.metric_exporter = false}};
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 1)).status, mt::IngestStatus::Disabled);
    EXPECT_EQ(c.receiver->Stats().payloads_accepted, 0U);
}

TEST(LeafMetricsPipelineTest, WithNoMetricsDecoderAMetricsPayloadIsDisabled)
{
    const Concentrator c{{.metrics_decoder = false}};
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 1)).status, mt::IngestStatus::Disabled);
}

TEST(LeafMetricsPipelineTest, AProviderWithNoLeafReceiverHasNone)
{
    const Concentrator c{{.leaf = mt::LeafReceiverOptions{.enabled = false}}};
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 1)).status, mt::IngestStatus::Disabled);
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.exporter->flush_call_count.load(), 0) << "no reader until the first GetMeter";
}

// ---------------------------------------------------------------------------
// Every collection drains
// ---------------------------------------------------------------------------

TEST(LeafMetricsPipelineTest, ForceFlushExportsWhatWasAcceptedWithNoMeterInTheProcess)
{
    const Concentrator c;
    const auto r = Ingest(*c.receiver, "a", LeafPayload(1, 10));
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.metric_points_accepted, 1U);
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(2, 20)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(Ingest(*c.receiver, "node", NodePayload(1)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(Ingest(*c.receiver, "node", NodePayload(2)).status, mt::IngestStatus::Accepted);

    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{20, 1, 2}));
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{20, 1, 2})) << "nothing is exported twice";
}

TEST(LeafMetricsPipelineTest, ThePeriodicTickExportsDespiteAThrowingCallback)
{
    const Concentrator c{{.interval = 5ms}};
    const auto meter = c.provider->GetMeter("app");
    [[maybe_unused]] const auto gauge = meter->CreateObservableGauge<double>(
        "boom",
        "",
        "",
        [](mt::ObservableResult<double>&) { throw std::runtime_error("callback"); });
    ASSERT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 10)).status, mt::IngestStatus::Accepted);
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (c.LeafValues().empty() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(c.LeafValues(), (V{10}));
}

TEST(LeafMetricsPipelineTest, ShutdownsFinalCollectionExports)
{
    const Concentrator c;
    ASSERT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 10)).status, mt::IngestStatus::Accepted);
    ASSERT_EQ(Ingest(*c.receiver, "node", NodePayload(3)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(c.provider->Shutdown(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{10, 3}));
    EXPECT_EQ(c.Drops(mt::DropReason::PostShutdown), 0U);
}

TEST(LeafMetricsPipelineTest, AfterShutdownAPayloadIsShutDownAndCounted)
{
    const Concentrator c;
    EXPECT_EQ(c.provider->Shutdown(kTimeout), mt::Status::Completed);
    const auto r = Ingest(*c.receiver, "a", LeafPayload(1, 10));
    EXPECT_EQ(r.status, mt::IngestStatus::ShutDown);
    EXPECT_EQ(r.metric_points_accepted + r.metric_points_dropped, 0U);
    EXPECT_EQ(c.receiver->Stats().payloads_post_shutdown, 1U);
    EXPECT_EQ(c.LeafValues(), V{});
}

TEST(LeafMetricsPipelineTest, TheReceiverMayOutliveItsProvider)
{
    Concentrator c;
    ASSERT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 10)).status, mt::IngestStatus::Accepted);
    c.provider.reset();
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(2, 20)).status, mt::IngestStatus::ShutDown);
}

TEST(LeafMetricsPipelineTest, AThrowingCallbackCannotStarveLeafPointsAtFlushOrShutdown)
{
    const Concentrator c;
    const auto meter = c.provider->GetMeter("app");
    [[maybe_unused]] const auto gauge = meter->CreateObservableGauge<double>(
        "boom",
        "",
        "",
        [](mt::ObservableResult<double>&) { throw std::runtime_error("callback"); });
    ASSERT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 10)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{10}));
    ASSERT_EQ(Ingest(*c.receiver, "a", LeafPayload(2, 20)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(c.provider->Shutdown(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{10, 20}));
    EXPECT_EQ(c.Drops(mt::DropReason::PostShutdown), 0U);
}

// A second Shutdown returns while the first is still in its final collection;
// it must not discard the points that collection is about to take.
TEST(LeafMetricsPipelineTest, AShutdownDuringAnothersFinalCollectionDiscardsNothing)
{
    const Concentrator c;
    std::atomic<bool> collecting{false};
    std::atomic<bool> release{false};
    [[maybe_unused]] const auto gauge = c.provider->GetMeter("app")->CreateObservableGauge<double>(
        "slow",
        "",
        "",
        [&collecting, &release](mt::ObservableResult<double>& result)
        {
            collecting.store(true);
            while (!release.load())
            {
                std::this_thread::yield();
            }
            result.Observe(1.0, {});
        });
    ASSERT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 10)).status, mt::IngestStatus::Accepted);
    std::thread first{[&c] { (void)c.provider->Shutdown(kTimeout); }};
    while (!collecting.load())
    {
        std::this_thread::yield();
    }
    (void)c.provider->Shutdown(kTimeout);
    release.store(true);
    first.join();
    EXPECT_EQ(c.LeafValues(), (V{10}));
    EXPECT_EQ(c.Drops(mt::DropReason::PostShutdown), 0U);
}

// ---------------------------------------------------------------------------
// With the Provider's own metrics
// ---------------------------------------------------------------------------

TEST(LeafMetricsPipelineTest, TheSdksBatchesComeFirstAndTheSelectorIsTheirsAlone)
{
    const Concentrator c{{.temporality = mt::TemporalityPreference::Delta}};
    ASSERT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 10)).status, mt::IngestStatus::Accepted);
    const auto counter = c.provider->GetMeter("app")->CreateCounter<std::int64_t>("own");
    counter->Add(5, {});
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    const std::scoped_lock lk{c.exporter->scopes_mu};
    ASSERT_EQ(c.exporter->exported_batches.size(), 2U);
    EXPECT_EQ(c.exporter->exported_batches[0].Scope().name, "app");
    EXPECT_EQ(c.exporter->exported_batches[1].Scope().name, "leaf-lib");
    const auto temporality = [&c](std::size_t i)
    {
        const std::span<const mti::MetricRecord> metrics =
            c.exporter->exported_batches.at(i).Metrics();
        return std::get<mti::SumData>(metrics.front().data).temporality;
    };
    EXPECT_EQ(temporality(0), mti::AggregationTemporality::Delta);
    EXPECT_EQ(temporality(1), mti::AggregationTemporality::Cumulative);
}

// ---------------------------------------------------------------------------
// The options reach the queue
// ---------------------------------------------------------------------------

TEST(LeafMetricsPipelineTest, TheQueueIsBoundedByTheOptions)
{
    auto options = Options();
    options.max_queued_leaf_metric_points = 2;
    const Concentrator c{{.leaf = options}};
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 1)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(Ingest(*c.receiver, "b", LeafPayload(1, 2)).status, mt::IngestStatus::Accepted);
    const auto r = Ingest(*c.receiver, "d", LeafPayload(1, 3));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_dropped, 1U);
    EXPECT_EQ(c.Drops(mt::DropReason::QueueFull), 1U);
}

TEST(LeafMetricsPipelineTest, APayloadOfSeveralResourceMetricsIsQueuedWholeOrNotAtAll)
{
    auto options = Options();
    options.max_queued_leaf_metric_points = 3;
    const Concentrator c{{.leaf = std::move(options)}};
    EXPECT_EQ(Ingest(*c.receiver, "node", TwoScopeNodePayload(1, 2)).status,
              mt::IngestStatus::Accepted);
    const auto r = Ingest(*c.receiver, "node", TwoScopeNodePayload(3, 4));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.metric_points_accepted, 0U) << "one of its two points would have fitted";
    EXPECT_EQ(r.metric_points_dropped, 2U);
    EXPECT_EQ(c.Drops(mt::DropReason::QueueFull), 2U);
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{1, 2}));
}

TEST(LeafMetricsPipelineTest, AnEvictedLeafsSnapshotIsDroppedAndCounted)
{
    auto options = Options();
    options.max_leaves = 1;
    const Concentrator c{{.leaf = options}};
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 1)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(Ingest(*c.receiver, "b", LeafPayload(1, 2)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(c.Drops(mt::DropReason::QueueFull), 1U);
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{2}));
}

// A leaf reboot between collections: the old boot's last value and the new
// boot's both arrive, in that order.
TEST(LeafMetricsPipelineTest, ARebootKeepsThePreRebootValue)
{
    const Concentrator c;
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(8, 80, 7)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(1, 1, 9)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(Ingest(*c.receiver, "a", LeafPayload(2, 2, 9)).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(c.LeafValues(), (V{80, 2}));
}

// ---------------------------------------------------------------------------
// Through SdkBuilder
// ---------------------------------------------------------------------------

/// A built concentrator whose exports go to a fake application transport.
struct Built
{
    mtm::FakeExportTransport* transport = nullptr;  // owned by the provider
    std::shared_ptr<mt::Provider> provider;
    std::shared_ptr<mt::LeafReceiver> receiver;
};

Built Build(bool metrics,
            mt::LeafReceiverOptions options,
            std::chrono::milliseconds send_delay = std::chrono::milliseconds{0})
{
    auto owned = std::make_unique<mtm::FakeExportTransport>();
    owned->send_delay.at(static_cast<std::size_t>(mt::ExportSignal::Metrics)) = send_delay;
    Built built{.transport = owned.get(), .provider = nullptr, .receiver = nullptr};
    auto result =
        mt::SdkBuilder()
            .WithExportTransport(std::move(owned),
                                 mt::ExportTransportOptions{.traces = true, .metrics = metrics})
            .WithMetricInterval(kNeverTicks)
            .WithLeafReceiver(std::move(options))
            .Build();
    EXPECT_TRUE(result.has_value()) << (result ? "" : result.error().message);
    if (result)
    {
        built.provider = std::move(*result);
        built.receiver = built.provider->GetLeafReceiver();
    }
    return built;
}

TEST(LeafMetricsPipelineTest, ABuiltProviderTakesMetricsWithMetricsOnAndRefusesThemOff)
{
    {
        const Built on = Build(true, Options());
        ASSERT_NE(on.provider, nullptr);
        EXPECT_EQ(Ingest(*on.receiver, "a", LeafPayload(1, 1)).status, mt::IngestStatus::Accepted);
        EXPECT_EQ(on.provider->ForceFlush(kTimeout), mt::Status::Completed);
        EXPECT_EQ(on.transport->Sent().size(), 1U);
    }
    const Built off = Build(false, Options());
    ASSERT_NE(off.provider, nullptr);
    EXPECT_EQ(Ingest(*off.receiver, "a", LeafPayload(1, 1)).status, mt::IngestStatus::Disabled);
}

// ---------------------------------------------------------------------------
// From another Provider's ExportTransport (issue #640)
// ---------------------------------------------------------------------------

/// Long enough to collect and queue; a flush this short then gives up on a
/// held request.
constexpr auto kQueueOnly = 50ms;

/// Collect into the exporter's queue behind @p from's held request.
void QueueBehindHeldSend(const Built& from)
{
    ASSERT_EQ(from.provider->ForceFlush(kQueueOnly), mt::Status::TimedOut);
}

/// Release @p from's held first request and wait for the one that joined all
/// that queued behind it.
std::vector<std::byte> JoinedRequest(const Built& from)
{
    from.transport->Release();
    EXPECT_TRUE(from.transport->WaitForSends(mt::ExportSignal::Metrics, 2, kTimeout));
    const auto sent = from.transport->Sent();
    return sent.size() < 2 ? std::vector<std::byte>{} : sent.at(1).bytes;
}

/// How many ResourceMetrics @p request holds.
std::size_t ResourceMetricsIn(const std::vector<std::byte>& request)
{
    const auto decoded = mt::wire::OtlpMetricsDecoder{}.Decode(
        request, mti::MetricsDecodeLimits{.max_points = 512, .max_arena_bytes = 1U << 20U});
    return decoded.has_value() ? decoded->size() : 0;
}

/// Ingest @p request as "node" and collect it.
void IngestAndFlush(const Concentrator& c, const std::vector<std::byte>& request)
{
    const auto r = Ingest(*c.receiver, "node", request);
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.metric_points_dropped, 0U);
    EXPECT_EQ(c.provider->ForceFlush(kTimeout), mt::Status::Completed);
}

/// Add @p metric's points to @p points, each value after @p prefix.
void AppendPoints(std::vector<std::string>& points,
                  const std::string& prefix,
                  const mti::MetricRecord& metric)
{
    for (const auto& point : std::get<mti::SumData>(metric.data).points)
    {
        points.push_back(prefix + std::to_string(std::get<std::int64_t>(point.value)));
    }
}

/// Every exported point as "<@p attribute of its Resource>/<scope>=<value>".
std::vector<std::string> ExportedPoints(const Concentrator& c, std::string_view attribute)
{
    const std::scoped_lock lk{c.exporter->scopes_mu};
    std::vector<std::string> points;
    for (const auto& handle : c.exporter->exported_batches)
    {
        const auto& attrs = handle.ResourceRef().Attributes();
        const auto id = std::ranges::find(attrs, attribute, &mt::KeyValue::key);
        const std::string prefix =
            (id == attrs.end() ? std::string{"none"} : std::get<std::string>(id->value)) + "/" +
            handle.Scope().name + "=";
        for (const auto& metric : handle.Metrics())
        {
            AppendPoints(points, prefix, metric);
        }
    }
    std::ranges::sort(points);
    return points;
}

/// A full node with one recorded counter in each of @p scopes, valued 1, 2...;
/// @return the request that joined them.
std::vector<std::byte> NodeRequest(const std::vector<std::string_view>& scopes)
{
    const Built node = Build(true, mt::LeafReceiverOptions{.enabled = false});
    if (node.provider == nullptr)
    {
        return {};
    }
    // The held request is a first collection of the first scope alone.
    node.transport->Hold();
    std::int64_t value = 1;
    for (const std::string_view scope : scopes)
    {
        node.provider->GetMeter(scope)->CreateCounter<std::int64_t>("events")->Add(value++, {});
        if (scope == scopes.front())
        {
            QueueBehindHeldSend(node);
            EXPECT_TRUE(node.transport->WaitForSends(mt::ExportSignal::Metrics, 1, kTimeout));
        }
    }
    QueueBehindHeldSend(node);
    return JoinedRequest(node);
}

TEST(LeafMetricsPipelineTest, AFullNodesTwoMeterScopesArriveUnderTheirScopes)
{
    const auto request = NodeRequest({"net", "disk"});
    ASSERT_EQ(ResourceMetricsIn(request), 2U);
    const Concentrator c;
    IngestAndFlush(c, request);
    EXPECT_EQ(ExportedPoints(c, "device.id"),
              (std::vector<std::string>{"node/disk=2", "node/net=1"}));
    EXPECT_EQ(c.Drops(mt::DropReason::LeafPayloadMalformed), 0U);
}

TEST(LeafMetricsPipelineTest, AFullNodesThreeMeterScopesArriveUnderTheirScopes)
{
    const auto request = NodeRequest({"net", "disk", "app"});
    ASSERT_EQ(ResourceMetricsIn(request), 3U);
    const Concentrator c;
    IngestAndFlush(c, request);
    EXPECT_EQ(ExportedPoints(c, "device.id"),
              (std::vector<std::string>{"node/app=3", "node/disk=2", "node/net=1"}));
}

// A concentrator forwarding its leaves is a full node to the next one, which
// writes one transport id over every Resource, so the leaves' series look the
// same (design §4.1). With no leaf_id_attribute it writes none, and they keep
// their own ids.
TEST(LeafMetricsPipelineTest, AChainedConcentratorsLeavesArriveAndCanKeepTheirIds)
{
    const Built edge = Build(true, Options());
    ASSERT_NE(edge.provider, nullptr);
    edge.transport->Hold();
    ASSERT_EQ(Ingest(*edge.receiver, "first", LeafPayload(1, 9)).status,
              mt::IngestStatus::Accepted);
    QueueBehindHeldSend(edge);
    ASSERT_TRUE(edge.transport->WaitForSends(mt::ExportSignal::Metrics, 1, kTimeout));
    std::int64_t value = 1;
    for (const std::string_view leaf : {"a", "b", "c"})
    {
        ASSERT_EQ(Ingest(*edge.receiver, leaf, LeafPayload(1, value++)).status,
                  mt::IngestStatus::Accepted);
    }
    QueueBehindHeldSend(edge);
    const auto request = JoinedRequest(edge);
    ASSERT_EQ(ResourceMetricsIn(request), 3U);

    auto options = Options();
    options.leaf_id_attribute = "";
    const Concentrator keeps{{.leaf = std::move(options)}};
    IngestAndFlush(keeps, request);
    EXPECT_EQ(ExportedPoints(keeps, "device.id"),
              (std::vector<std::string>{"a/leaf-lib=1", "b/leaf-lib=2", "c/leaf-lib=3"}));

    const Concentrator restamps;
    IngestAndFlush(restamps, request);
    EXPECT_EQ(ExportedPoints(restamps, "device.id"),
              (std::vector<std::string>{"node/leaf-lib=1", "node/leaf-lib=2", "node/leaf-lib=3"}));
}

// One collection of a fleet is one export batch per leaf, so the exporter's
// queue must hold as many batches as the leaf table allows leaves, not the 256
// that bound a Provider's own scopes. How they are joined into requests
// depends on when the reader's ticks and the exporter's worker run; the
// exporter's own tests pin the joining down.
TEST(LeafMetricsPipelineTest, AFleetOfManyLeavesIsExportedWhole)
{
    constexpr int kLeaves = 1000;
    const Built built = Build(true, Options(), 1ms);
    ASSERT_NE(built.provider, nullptr);
    for (int i = 0; i < kLeaves; ++i)
    {
        ASSERT_EQ(Ingest(*built.receiver, "leaf" + std::to_string(i), LeafPayload(1, i)).status,
                  mt::IngestStatus::Accepted);
    }
    EXPECT_EQ(built.provider->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(built.provider->GetExporterHealth().batches_sent,
              static_cast<std::uint64_t>(kLeaves));
    EXPECT_EQ(built.provider->GetExporterHealth().drop_counters.at(
                  static_cast<std::size_t>(mt::DropReason::QueueFull)),
              0U);
}

// ---------------------------------------------------------------------------
// Concurrency (TSAN)
// ---------------------------------------------------------------------------

constexpr int kPayloads = 400;

/// Ingest `kPayloads` delta payloads of two ResourceMetrics, one point each;
/// how many points were accepted.
void IngestNodePayloads(const Concentrator& c, std::atomic<std::uint64_t>& accepted)
{
    const auto payload = TwoScopeNodePayload(-1, -1);
    for (int i = 0; i < kPayloads; ++i)
    {
        accepted.fetch_add(Ingest(*c.receiver, "node", payload).metric_points_accepted);
    }
}

/// Ingest every second one of a leaf's `kPayloads` payloads.
void IngestLeafPayloads(const Concentrator& c, int first)
{
    for (int i = first; i <= kPayloads; i += 2)
    {
        (void)Ingest(*c.receiver, "a", LeafPayload(i, i));
    }
}

void RecordAndFlushUntil(const Concentrator& c, const std::atomic<bool>& done)
{
    const auto counter = c.provider->GetMeter("app")->CreateCounter<std::int64_t>("own");
    while (!done.load())
    {
        counter->Add(1, {});
        (void)c.provider->ForceFlush(kTimeout);
    }
}

// Ingest races the periodic tick, ForceFlush, SDK recording and Shutdown:
// every full-node point reported accepted is exported, and a leaf's exported
// values never go backwards.
TEST(LeafMetricsPipelineTest, IngestConcurrentWithCollectionsAndShutdownLosesNothingAccepted)
{
    constexpr std::size_t kNodeThreads = 3;
    const Concentrator c{{.interval = 1ms}};
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<bool> done{false};

    std::vector<std::thread> threads;
    threads.reserve(kNodeThreads + 3);
    for (std::size_t t = 0; t < kNodeThreads; ++t)
    {
        threads.emplace_back([&] { IngestNodePayloads(c, accepted); });
    }
    // Two threads carry one leaf's payloads, so its newer ones overtake its
    // older ones between the sequence check and the queue.
    threads.emplace_back([&] { IngestLeafPayloads(c, 1); });
    threads.emplace_back([&] { IngestLeafPayloads(c, 2); });
    threads.emplace_back([&] { RecordAndFlushUntil(c, done); });
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(c.provider->Shutdown(kTimeout), mt::Status::Completed);
    done.store(true);
    for (auto& t : threads)
    {
        t.join();
    }

    const auto values = c.LeafValues();
    EXPECT_EQ(static_cast<std::uint64_t>(std::ranges::count(values, -1)), accepted.load());
    std::vector<std::int64_t> leaf;
    std::ranges::copy_if(values, std::back_inserter(leaf), [](std::int64_t v) { return v != -1; });
    EXPECT_TRUE(std::ranges::is_sorted(leaf));
    EXPECT_EQ(c.Drops(mt::DropReason::QueueFull), 0U);
}

}  // namespace
