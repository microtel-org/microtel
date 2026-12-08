// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Leaf metrics end to end (docs/leaf-metrics-logs-design.md §4, §6; ICP 0050):
// C leaves → an in-memory link → LeafReceiver::Ingest in a concentrator
// Provider → the leaf metrics queue and the Provider's metrics pipeline → a
// real OpenTelemetry Collector, over OTLP/HTTP and OTLP/gRPC.
//
// One source, four binaries: conformance_leaf_{metrics,all_on}_{upb,wire}_test
// link the metrics-only and the all-on profile with each encoder backend
// (tests/conformance/leaf/CMakeLists.txt), every metric kind in both. The
// tests that send spans too are in the all-on binaries only.
//
// The assertions read the collector's `otlp/leaf` metrics file, one line per
// request (see leaf_e2e_test.cpp). Every metric is named after a per-run
// marker, so a name finds one leaf's metric.

#include "microtel/export_transport.hpp"
#include "microtel/leaf.h"
#include "microtel/leaf_receiver.hpp"
#include "microtel/meter.hpp"
#include "microtel/protocol.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "conformance/support/collector_output.hpp"
#include "conformance/support/conformance_env.hpp"
#include "conformance/support/leaf_link.hpp"
#include "conformance/support/metric_conformance.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using namespace microtel::testing::leaf;  // NOLINT(google-build-using-namespace) — a test body

using microtel::testing::CountOccurrences;
using microtel::testing::EnclosingObject;

constexpr std::size_t kSeriesBufferBytes = 4096;
/// More leaves than the transport lets wait at once (64).
constexpr std::size_t kLeafCount = 200;
/// Nesting from a metric's name outward: the metric, its ScopeMetrics, its
/// ResourceMetrics.
constexpr std::size_t kResourceMetricsLevel = 3;

/// The leaf's clock at its metrics attach (`A`) and at its first encode (`E`).
constexpr std::uint64_t kAttachAt = 1'000;
constexpr std::uint64_t kEncodeAt = 10'000;
/// How much later each next payload is encoded, and received.
constexpr std::int64_t kStep = 60'000'000'000;

/// The instruments every test leaf has, by index.
constexpr microtel_leaf_instrument_t kCounter = 0;
constexpr microtel_leaf_instrument_t kUpDown = 1;
constexpr microtel_leaf_instrument_t kGaugeF64 = 2;
constexpr microtel_leaf_instrument_t kGaugeI64 = 3;
constexpr microtel_leaf_instrument_t kHistogram = 4;

constexpr std::array<std::int64_t, 2> kBounds{10, 100};

/// A metrics-sending C leaf, its instruments named after @p marker.
class MetricsLeaf
{
public:
    MetricsLeaf(microtel_leaf_time_mode_t mode,
                const std::string& marker,
                std::int64_t index = 0,
                std::uint32_t boot_id = 0)
        : m_names{marker + ".counter",
                  marker + ".updown",
                  marker + ".gauge",
                  marker + ".gauge_int",
                  marker + ".histogram"},
          m_leaf(mode, "leaf-e2e-metrics", index, boot_id)
    {
        Describe(kCounter, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64);
        Describe(kUpDown, MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER, MICROTEL_LEAF_VALUE_INT64);
        Describe(kGaugeF64, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE);
        Describe(kGaugeI64, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_INT64);
        Describe(kHistogram, MICROTEL_LEAF_METRIC_KIND_HISTOGRAM, MICROTEL_LEAF_VALUE_INT64);
        m_instruments[kHistogram].bounds = kBounds.data();
        m_instruments[kHistogram].bound_count = kBounds.size();
        m_instruments[kHistogram].unit = kUnit.data();
        m_instruments[kHistogram].unit_len = kUnit.size();
        m_leaf.SetClock(kAttachAt);
        microtel_leaf_metrics_config_t config{};
        config.struct_size = sizeof(config);
        config.instruments = m_instruments.data();
        config.instrument_count = m_instruments.size();
        m_status =
            microtel_leaf_metrics_attach(m_leaf.Leaf(), &config, m_series.data(), m_series.size());
    }

    [[nodiscard]] bool Ready() const
    {
        return m_leaf.InitStatus() == MICROTEL_LEAF_OK && m_status == MICROTEL_LEAF_OK;
    }

    TestLeaf& Base()
    {
        return m_leaf;
    }

    /// Adds to the counter's series for zone "a".
    microtel_leaf_status_t Add(std::int64_t increment)
    {
        const std::string key = "zone";
        const std::string value = "a";
        const microtel_leaf_kv_t kv = StringKv(key, value);
        return microtel_leaf_counter_add(m_leaf.Leaf(), kCounter, increment, &kv, 1);
    }

    /// One measurement or more on every instrument.
    microtel_leaf_status_t RecordEveryKind()
    {
        const std::array<microtel_leaf_status_t, 7> results{
            Add(5),
            microtel_leaf_updown_counter_add(m_leaf.Leaf(), kUpDown, 7, nullptr, 0),
            microtel_leaf_updown_counter_add(m_leaf.Leaf(), kUpDown, -10, nullptr, 0),
            microtel_leaf_gauge_set_f64(m_leaf.Leaf(), kGaugeF64, 2.5, nullptr, 0),
            microtel_leaf_gauge_set_i64(m_leaf.Leaf(), kGaugeI64, -71, nullptr, 0),
            microtel_leaf_histogram_record(m_leaf.Leaf(), kHistogram, 4, nullptr, 0),
            microtel_leaf_histogram_record(m_leaf.Leaf(), kHistogram, 400, nullptr, 0),
        };
        const auto* const failed = std::ranges::find_if(
            results, [](microtel_leaf_status_t st) { return st != MICROTEL_LEAF_OK; });
        return failed == results.end() ? MICROTEL_LEAF_OK : *failed;
    }

    /// One metrics payload, through the streaming encoder.
    Frame Encode(std::string leaf_id, std::uint64_t encode_at)
    {
        Frame frame{.leaf_id = std::move(leaf_id), .bytes = {}, .write_calls = 0};
        m_leaf.SetClock(encode_at);
        std::size_t written = 0;
        EXPECT_EQ(microtel_leaf_metrics_encode_to(m_leaf.Leaf(), &AppendToFrame, &frame, &written),
                  MICROTEL_LEAF_OK);
        EXPECT_EQ(written, frame.bytes.size());
        return frame;
    }

private:
    static constexpr std::string_view kUnit = "ms";

    void Describe(microtel_leaf_instrument_t which,
                  microtel_leaf_metric_kind_t kind,
                  microtel_leaf_value_type_t value_type)
    {
        auto& desc = m_instruments.at(which);
        desc.name = m_names.at(which).data();
        desc.name_len = m_names.at(which).size();
        desc.kind = kind;
        desc.value_type = value_type;
    }

    std::array<std::string, 5> m_names;  ///< borrowed by the leaf
    std::array<microtel_leaf_instrument_desc_t, 5> m_instruments{};
    std::array<std::uint8_t, kSeriesBufferBytes> m_series{};
    TestLeaf m_leaf;
    microtel_leaf_status_t m_status = MICROTEL_LEAF_ERR_STATE;
};

microtel::IngestResult IngestMetrics(microtel::LeafReceiver& receiver,
                                     const Frame& frame,
                                     std::int64_t received_at_ns = kReceivedAtNs)
{
    return Ingest(receiver, frame, received_at_ns, microtel::LeafSignal::Metrics);
}

std::string NameJson(const std::string& name)
{
    return R"("name":")" + name + R"(")";
}

/// A leaf start fixed by a payload received at @p received: the time since
/// attach before it (ICP 0050 Decision 2).
constexpr std::int64_t StartFor(std::int64_t received)
{
    return received - static_cast<std::int64_t>(kEncodeAt - kAttachAt);
}

/// The concentrator fixture, reading the collector's leaf metrics.
class LeafMetricsE2e : public LeafE2e
{
protected:
    /// Flushes, then the metric named @p name, as the collector decoded it;
    /// @p levels out from its name.
    std::string FlushAndReadMetric(const std::string& name, std::size_t levels = 1)
    {
        Flush();
        return ReadMetric(name, levels);
    }

    [[nodiscard]] std::string ReadMetric(const std::string& name, std::size_t levels = 1) const
    {
        const std::string line = ReadLine(m_metrics_file, NameJson(name));
        return EnclosingObject(line, NameJson(name), levels).value_or(std::string{});
    }

    /// How many times the metric named @p name has been exported.
    [[nodiscard]] std::size_t Exports(const std::string& name) const
    {
        return CountOccurrences(m_metrics_file, NameJson(name));
    }

    /// The @p expected exports of the metric named @p name, whatever order
    /// they arrived in: each was its own request, and requests of one
    /// collection are sent concurrently.
    [[nodiscard]] std::vector<std::string> ReadExports(const std::string& name,
                                                       std::size_t expected) const
    {
        auto exports =
            microtel::testing::metrics::AwaitMetricObjects(m_metrics_file, name, expected);
        EXPECT_EQ(exports.size(), expected) << name;
        return exports;
    }

    /// The one of @p exports that holds @p fragment.
    static std::string ExportWith(const std::vector<std::string>& exports,
                                  const std::string& fragment)
    {
        const auto it = std::ranges::find_if(exports,
                                             [&fragment](const std::string& e)
                                             { return e.find(fragment) != std::string::npos; });
        EXPECT_NE(it, exports.end()) << "no export with " << fragment;
        return it == exports.end() ? std::string{} : *it;
    }

    /// Wait for a marker metric, sent now, so every earlier export is in the
    /// file too.
    void Fence()
    {
        const std::string marker = microtel::testing::UniqueMarker();
        MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker);
        ASSERT_EQ(leaf.Add(1), MICROTEL_LEAF_OK);
        ASSERT_EQ(IngestMetrics(*m_receiver, leaf.Encode(marker, kEncodeAt)).status,
                  microtel::IngestStatus::Accepted);
        ASSERT_FALSE(FlushAndReadMetric(marker + ".counter").empty());
    }
};

// Every kind a leaf has, with its value, temporality and times, under the
// leaf's own Resource with the transport id and no reserved key.
TEST_P(LeafMetricsE2e, EveryKindReachesTheCollector)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker, 3);
    ASSERT_TRUE(leaf.Ready());
    ASSERT_EQ(leaf.RecordEveryKind(), MICROTEL_LEAF_OK);
    const Frame frame = leaf.Encode(marker + ".leaf", kEncodeAt);
    // The backend under test is the one linked (leaf.h, encode_to).
    EXPECT_EQ(frame.write_calls > 1U, kBackend == "wire") << frame.write_calls;

    const auto r = IngestMetrics(*m_receiver, frame);
    EXPECT_EQ(r.status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(r.metric_points_accepted, 5U);

    const std::string counter = FlushAndReadMetric(marker + ".counter");
    ASSERT_FALSE(counter.empty());
    ExpectContains(counter, R"("sum":{)");
    ExpectContains(counter, R"("asInt":"5")");
    ExpectContains(counter, R"("aggregationTemporality":2)");
    ExpectContains(counter, R"("isMonotonic":true)");
    ExpectContains(counter, R"({"key":"zone","value":{"stringValue":"a"}})");
    ExpectContains(counter, TimeJson("timeUnixNano", kReceivedAtNs));
    ExpectContains(counter, TimeJson("startTimeUnixNano", StartFor(kReceivedAtNs)));

    const std::string updown = ReadMetric(marker + ".updown");
    ExpectContains(updown, R"("asInt":"-3")");
    ExpectContains(updown, R"("aggregationTemporality":2)");
    EXPECT_EQ(updown.find("isMonotonic"), std::string::npos) << updown;

    const std::string gauge = ReadMetric(marker + ".gauge");
    ExpectContains(gauge, R"("gauge":{)");
    ExpectContains(gauge, R"("asDouble":2.5)");
    ExpectContains(ReadMetric(marker + ".gauge_int"), R"("asInt":"-71")");

    const std::string histogram = ReadMetric(marker + ".histogram");
    ExpectContains(histogram, R"("unit":"ms")");
    ExpectContains(histogram, R"("count":"2")");
    ExpectContains(histogram, R"("sum":404)");
    ExpectContains(histogram, R"("min":4)");
    ExpectContains(histogram, R"("max":400)");
    ExpectContains(histogram, R"("explicitBounds":[10,100])");
    ExpectContains(histogram, R"("bucketCounts":["1","0","1"])");
    ExpectContains(histogram, R"("aggregationTemporality":2)");

    const std::string resource = ReadMetric(marker + ".counter", kResourceMetricsLevel);
    ExpectContains(resource, DeviceIdJson(marker + ".leaf"));
    ExpectContains(resource,
                   R"({"key":"service.name","value":{"stringValue":"leaf-e2e-metrics"}})");
    ExpectContains(resource, R"({"key":"sensor.index","value":{"intValue":"3"}})");
    ExpectContains(resource, R"("scope":{"name":"leaf.e2e"})");
    EXPECT_EQ(resource.find("microtel.leaf."), std::string::npos)
        << "reserved leaf attributes reached the collector: " << resource;
}

// Many leaves in one collection: each exported once, under its own Resource,
// and none of their requests refused by a busy transport.
TEST_P(LeafMetricsE2e, ManyLeavesEachUnderItsOwnResource)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const auto name = [&marker](std::size_t i) { return marker + "." + std::to_string(i); };
    for (std::size_t i = 0; i < kLeafCount; ++i)
    {
        MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, name(i));
        ASSERT_EQ(leaf.Add(static_cast<std::int64_t>(i) + 100), MICROTEL_LEAF_OK);
        EXPECT_EQ(IngestMetrics(*m_receiver, leaf.Encode(name(i) + ".leaf", kEncodeAt)).status,
                  microtel::IngestStatus::Accepted);
    }
    Flush();
    for (std::size_t i = 0; i < kLeafCount; ++i)
    {
        const std::string counter = name(i) + ".counter";
        const std::string resource = ReadMetric(counter, kResourceMetricsLevel);
        ExpectContains(resource, R"("asInt":")" + std::to_string(i + 100) + R"(")");
        ExpectContains(resource, DeviceIdJson(name(i) + ".leaf"));
        EXPECT_EQ(Exports(counter), 1U);
    }
    const auto drops = m_provider->GetExporterHealth().drop_counters;
    EXPECT_EQ(drops.at(static_cast<std::size_t>(microtel::DropReason::TransportBusy)), 0U);
    EXPECT_EQ(drops.at(static_cast<std::size_t>(microtel::DropReason::QueueFull)), 0U);
}

// A lost payload is repaired by the next (ICP 0050 Decision 1): it counts in
// payloads_lost, and the collector ends with the right cumulative value, on
// the same stream, i.e. with the start the first payload fixed.
TEST_P(LeafMetricsE2e, ALostPayloadIsRepairedByTheNext)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const std::string id = marker + ".leaf";
    const std::string counter = marker + ".counter";
    MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker);
    ASSERT_EQ(leaf.Add(3), MICROTEL_LEAF_OK);
    ASSERT_EQ(IngestMetrics(*m_receiver, leaf.Encode(id, kEncodeAt)).status,
              microtel::IngestStatus::Accepted);
    const std::string first = FlushAndReadMetric(counter);
    ExpectContains(first, R"("asInt":"3")");
    ExpectContains(first, TimeJson("startTimeUnixNano", StartFor(kReceivedAtNs)));

    ASSERT_EQ(leaf.Add(4), MICROTEL_LEAF_OK);
    const Frame lost = leaf.Encode(id, kEncodeAt + kStep);
    EXPECT_FALSE(lost.bytes.empty()) << "encoded, and dropped on the link";

    ASSERT_EQ(leaf.Add(5), MICROTEL_LEAF_OK);
    const std::int64_t later = kReceivedAtNs + (2 * kStep);
    EXPECT_EQ(IngestMetrics(*m_receiver, leaf.Encode(id, kEncodeAt + (2 * kStep)), later).status,
              microtel::IngestStatus::Accepted);
    EXPECT_EQ(m_receiver->Stats().payloads_lost, 1U);

    Flush();
    const std::string repaired = ExportWith(ReadExports(counter, 2), R"("asInt":"12")");
    ExpectContains(repaired, TimeJson("timeUnixNano", later));
    ExpectContains(repaired, TimeJson("startTimeUnixNano", StartFor(kReceivedAtNs)));
    Fence();
    EXPECT_EQ(Exports(counter), 2U);
}

// Payloads between two collections coalesce: only the newest is exported, and
// a duplicate and a late one never are.
TEST_P(LeafMetricsE2e, PayloadsBetweenCollectionsCoalesce)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const std::string id = marker + ".leaf";
    MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker);
    std::vector<Frame> frames;
    for (std::uint64_t i = 0; i < 3; ++i)
    {
        ASSERT_EQ(leaf.Add(10), MICROTEL_LEAF_OK);
        frames.push_back(leaf.Encode(id, kEncodeAt + i));
    }
    EXPECT_EQ(IngestMetrics(*m_receiver, frames[0]).status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(IngestMetrics(*m_receiver, frames[2]).status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(IngestMetrics(*m_receiver, frames[2]).status,
              microtel::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(IngestMetrics(*m_receiver, frames[1]).status,
              microtel::IngestStatus::PartiallyAccepted);
    const auto stats = m_receiver->Stats();
    EXPECT_EQ(stats.payloads_duplicate, 1U);
    EXPECT_EQ(stats.payloads_stale, 1U);

    ExpectContains(FlushAndReadMetric(marker + ".counter"), R"("asInt":"30")");
    Fence();
    EXPECT_EQ(Exports(marker + ".counter"), 1U);
}

// A leaf that reboots between two collections: the old boot's last value and
// the new boot's both arrive, as two streams with their own starts.
TEST_P(LeafMetricsE2e, ARebootKeepsThePreRebootValue)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const std::string id = marker + ".leaf";
    const std::int64_t rebooted_at = kReceivedAtNs + kStep;
    {
        MetricsLeaf before(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker, 0, 7);
        ASSERT_EQ(before.Add(80), MICROTEL_LEAF_OK);
        ASSERT_EQ(IngestMetrics(*m_receiver, before.Encode(id, kEncodeAt)).status,
                  microtel::IngestStatus::Accepted);
    }
    MetricsLeaf after(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker, 0, 9);
    ASSERT_EQ(after.Add(2), MICROTEL_LEAF_OK);
    ASSERT_EQ(IngestMetrics(*m_receiver, after.Encode(id, kEncodeAt), rebooted_at).status,
              microtel::IngestStatus::Accepted);
    EXPECT_EQ(m_receiver->Stats().leaf_restarts, 1U);

    Flush();
    const auto exports = ReadExports(marker + ".counter", 2);
    ExpectContains(ExportWith(exports, R"("asInt":"80")"),
                   TimeJson("startTimeUnixNano", StartFor(kReceivedAtNs)));
    ExpectContains(ExportWith(exports, R"("asInt":"2")"),
                   TimeJson("startTimeUnixNano", StartFor(rebooted_at)));
}

// The two other time modes: a trusted sync is Unix time already, and a
// boot-relative leaf's time is moved by its anchor, with one start per boot.
TEST_P(LeafMetricsE2e, TimeModesCorrectTimestamps)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    MetricsLeaf synced(MICROTEL_LEAF_TIME_SYNC_RELATIVE, marker + ".sync");
    MetricsLeaf boot(MICROTEL_LEAF_TIME_BOOT_RELATIVE, marker + ".boot");
    ASSERT_TRUE(synced.Ready());
    ASSERT_TRUE(boot.Ready());

    // The sync: the leaf clock read 5'000 when Unix time was R - 5 s.
    constexpr std::int64_t kSyncLeafNow = 5'000;
    constexpr std::int64_t kSyncUnix = kReceivedAtNs - 5'000'000'000;
    synced.Base().SetClock(kSyncLeafNow);
    ASSERT_EQ(microtel_leaf_clock_sync(synced.Base().Leaf(), kSyncUnix, kSyncLeafNow),
              MICROTEL_LEAF_OK);
    ASSERT_EQ(synced.Add(1), MICROTEL_LEAF_OK);
    ASSERT_EQ(boot.Add(1), MICROTEL_LEAF_OK);
    EXPECT_EQ(IngestMetrics(*m_receiver, synced.Encode(marker + ".sync-leaf", kEncodeAt)).status,
              microtel::IngestStatus::Accepted);
    EXPECT_EQ(IngestMetrics(*m_receiver, boot.Encode(marker + ".boot-leaf", kEncodeAt)).status,
              microtel::IngestStatus::Accepted);
    EXPECT_EQ(m_receiver->Stats().time_fallbacks, 0U);

    const std::string s = FlushAndReadMetric(marker + ".sync.counter");
    const std::int64_t sync_encode =
        kSyncUnix + static_cast<std::int64_t>(kEncodeAt) - kSyncLeafNow;
    ExpectContains(s, TimeJson("timeUnixNano", sync_encode));
    ExpectContains(s, TimeJson("startTimeUnixNano", StartFor(sync_encode)));
    const std::string b = ReadMetric(marker + ".boot.counter");
    ExpectContains(b, TimeJson("timeUnixNano", kReceivedAtNs));
    ExpectContains(b, TimeJson("startTimeUnixNano", StartFor(kReceivedAtNs)));
}

// A payload cut short on the link, and one handed over as the wrong signal,
// are refused whole and counted, and nothing of them reaches the collector.
TEST_P(LeafMetricsE2e, MalformedPayloadsAreRejectedAndCounted)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker);
    ASSERT_EQ(leaf.Add(1), MICROTEL_LEAF_OK);
    const Frame whole = leaf.Encode(marker + ".leaf", kEncodeAt);
    Frame truncated = whole;
    truncated.bytes.pop_back();
    EXPECT_EQ(IngestMetrics(*m_receiver, truncated).status, microtel::IngestStatus::Malformed);
    EXPECT_EQ(Ingest(*m_receiver, whole, kReceivedAtNs).status, microtel::IngestStatus::Malformed)
        << "a metrics payload handed over as traces";
    EXPECT_EQ(m_receiver->Stats().payloads_rejected, 2U);
    Fence();
    EXPECT_EQ(Exports(marker + ".counter"), 0U);
    EXPECT_EQ(m_provider->GetExporterHealth().drop_counters.at(
                  static_cast<std::size_t>(microtel::DropReason::LeafPayloadMalformed)),
              2U);
}

// What Shutdown's final collection takes: everything accepted before it.
TEST_P(LeafMetricsE2e, ShutdownExportsWhatWasAccepted)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker);
    ASSERT_EQ(leaf.Add(6), MICROTEL_LEAF_OK);
    ASSERT_EQ(IngestMetrics(*m_receiver, leaf.Encode(marker + ".leaf", kEncodeAt)).status,
              microtel::IngestStatus::Accepted);
    EXPECT_EQ(m_provider->Shutdown(kFlushTimeout), microtel::Status::Completed);
    ExpectContains(ReadMetric(marker + ".counter"), R"("asInt":"6")");
    ASSERT_EQ(leaf.Add(1), MICROTEL_LEAF_OK);
    EXPECT_EQ(IngestMetrics(*m_receiver, leaf.Encode(marker + ".leaf", kEncodeAt + 1)).status,
              microtel::IngestStatus::ShutDown);
    EXPECT_EQ(m_receiver->Stats().payloads_post_shutdown, 1U);
    m_provider.reset();
}

// ---------------------------------------------------------------------------
// A full C++ node on the link (ICP 0036)
// ---------------------------------------------------------------------------

/// The node's transport: keeps each metrics request, for the test to carry.
class MemoryExportTransport final : public microtel::ExportTransport
{
public:
    /// Outlives the transport, which the node owns.
    struct Link
    {
        std::mutex mu;
        std::vector<std::vector<std::byte>> requests;
    };

    explicit MemoryExportTransport(std::shared_ptr<Link> link) noexcept : m_link(std::move(link)) {}

    [[nodiscard]] microtel::SendResult Send(const microtel::ExportRequest& request) override
    {
        if (request.signal == microtel::ExportSignal::Metrics)
        {
            const std::scoped_lock lock{m_link->mu};
            m_link->requests.emplace_back(request.bytes.begin(), request.bytes.end());
        }
        return microtel::SendResult{.outcome = microtel::SendOutcome::Success,
                                    .retry_after = std::nullopt,
                                    .rejected = 0,
                                    .message = {}};
    }

    void Cancel() noexcept override {}

private:
    // Shared with the test: the node may be gone before it reads the link.
    std::shared_ptr<Link> m_link;
};

/// The full node's deltas, one payload each.
constexpr std::array<std::int64_t, 5> kNodeDeltas{3, 4, 5, 6, 7};

// Each of a full node's delta payloads is exported, in order, with the node's
// own temporality and Resource and no microtel.leaf.* key.
TEST_P(LeafMetricsE2e, AFullNodesDeltaPayloadsAreEachForwarded)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const auto link = std::make_shared<MemoryExportTransport::Link>();
    auto built = microtel::SdkBuilder{}
                     .WithProfileName(marker + ".node")
                     .WithServiceName("leaf-e2e-full-node")
                     .WithMetricInterval(kMetricInterval)
                     .WithMetricTemporality(microtel::TemporalityPreference::Delta)
                     .WithExportTransport(std::make_unique<MemoryExportTransport>(link),
                                          microtel::ExportTransportOptions{
                                              .traces = true, .metrics = true, .logs = false})
                     .Build();
    ASSERT_TRUE(built.has_value()) << built.error().message;
    const std::shared_ptr<microtel::Provider> node = std::move(*built);
    const auto counter =
        node->GetMeter("node.e2e", "1.0")->CreateCounter<std::int64_t>(marker + ".node");
    for (const std::int64_t n : kNodeDeltas)
    {
        counter->Add(n, {});
        ASSERT_EQ(node->ForceFlush(kFlushTimeout), microtel::Status::Completed);
    }
    EXPECT_EQ(node->Shutdown(kFlushTimeout), microtel::Status::Completed);
    const std::string id = std::string{kNodeIdPrefix} + marker;
    std::uint32_t accepted = 0;
    for (const auto& bytes : link->requests)
    {
        const auto r = m_receiver->Ingest(microtel::IngestRequest{
            .leaf_id = id,
            .payload = std::span<const std::byte>(bytes),
            .received_at = std::nullopt,
            .signal = microtel::LeafSignal::Metrics,
        });
        EXPECT_EQ(r.status, microtel::IngestStatus::Accepted);
        accepted += r.metric_points_accepted;
    }
    ASSERT_GE(accepted, kNodeDeltas.size());

    Flush();
    // In the order the node sent them: each payload of a delta stream must
    // reach the collector after the one before it.
    const auto exports = ReadExports(marker + ".node", kNodeDeltas.size());
    ASSERT_EQ(exports.size(), kNodeDeltas.size());
    for (std::size_t i = 0; i < kNodeDeltas.size(); ++i)
    {
        ExpectContains(exports[i], R"("asInt":")" + std::to_string(kNodeDeltas.at(i)) + R"(")");
        ExpectContains(exports[i], R"("aggregationTemporality":1)");
    }
    const std::string resource = ReadMetric(marker + ".node", kResourceMetricsLevel);
    ExpectContains(resource,
                   R"({"key":"service.name","value":{"stringValue":"leaf-e2e-full-node"}})");
    ExpectContains(resource, DeviceIdJson(id));
    ExpectContains(resource, R"("scope":{"name":"node.e2e","version":"1.0"})");
    EXPECT_EQ(resource.find("microtel.leaf."), std::string::npos) << resource;
    Fence();
    EXPECT_EQ(Exports(marker + ".node"), kNodeDeltas.size())
        << "each once, never coalesced or re-aggregated";
}

#if MICROTEL_LEAF_TRACES

// The all-on profile: one leaf's spans and metrics, each through its own
// payload and pipeline, under the same Resource.
TEST_P(LeafMetricsE2e, ALeafSendingSpansAndMetricsReachesBothPipelines)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const std::string id = marker + ".leaf";
    MetricsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, marker);
    ASSERT_TRUE(leaf.Ready());
    microtel_leaf_t* const raw = leaf.Base().Leaf();

    const std::string span_name = marker + ".span";
    microtel_leaf_span_t span = 0;
    leaf.Base().SetClock(2'000);
    ASSERT_EQ(microtel_leaf_span_start(raw,
                                       &span,
                                       span_name.data(),
                                       span_name.size(),
                                       MICROTEL_LEAF_SPAN_KIND_INTERNAL,
                                       nullptr),
              MICROTEL_LEAF_OK);
    ASSERT_EQ(leaf.RecordEveryKind(), MICROTEL_LEAF_OK);
    leaf.Base().SetClock(3'000);
    ASSERT_EQ(microtel_leaf_span_end(raw, span), MICROTEL_LEAF_OK);

    const Frame metrics = leaf.Encode(id, kEncodeAt);
    Frame traces{.leaf_id = id, .bytes = {}, .write_calls = 0};
    std::size_t written = 0;
    ASSERT_EQ(microtel_leaf_encode_to(raw, &AppendToFrame, &traces, &written), MICROTEL_LEAF_OK);

    EXPECT_EQ(Ingest(*m_receiver, traces, kReceivedAtNs).spans_accepted, 1U);
    EXPECT_EQ(IngestMetrics(*m_receiver, metrics).metric_points_accepted, 5U);
    const auto stats = m_receiver->Stats();
    EXPECT_EQ(stats.trace_payloads_accepted, 1U);
    EXPECT_EQ(stats.metric_payloads_accepted, 1U);
    EXPECT_EQ(stats.leaf_restarts, 0U) << "one boot, whichever signal came first";

    const std::string trace_line = FlushAndRead(span_name);
    ExpectContains(trace_line, DeviceIdJson(id));
    ExpectContains(ReadMetric(marker + ".counter", kResourceMetricsLevel), DeviceIdJson(id));
    ExpectContains(ReadMetric(marker + ".histogram"), R"("count":"2")");
}

#endif

INSTANTIATE_TEST_SUITE_P(Protocols,
                         LeafMetricsE2e,
                         ::testing::Values(microtel::Protocol::Http, microtel::Protocol::Grpc),
                         ProtocolName);

}  // namespace
