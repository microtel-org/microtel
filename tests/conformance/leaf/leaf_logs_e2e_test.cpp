// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Leaf logs end to end (docs/leaf-metrics-logs-design.md §3, §4, §6; ICP 0050,
// ICP 0056): C leaves → an in-memory link → LeafReceiver::Ingest in a
// concentrator Provider → the Provider's log pipeline → a real OpenTelemetry
// Collector, over OTLP/HTTP and OTLP/gRPC.
//
// One source, four binaries: conformance_leaf_logs_{upb,wire}_test link the
// logs-only profile and conformance_leaf_logs_all_on_{upb,wire}_test the
// all-on one, with each encoder backend (tests/conformance/leaf/
// CMakeLists.txt). The log-to-span correlation test needs a leaf that sends
// spans too, so it is in the all-on binaries only.
//
// The assertions read the collector's `otlp/leaf` logs file, one line per
// request (see leaf_e2e_test.cpp). Every body holds a per-run marker, so it
// finds one record.

#include "microtel/export_transport.hpp"
#include "microtel/leaf.h"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/logger.hpp"
#include "microtel/protocol.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "conformance/support/collector_output.hpp"
#include "conformance/support/conformance_env.hpp"
#include "conformance/support/leaf_link.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{

using namespace microtel::testing::leaf;  // NOLINT(google-build-using-namespace) — a test body

using microtel::testing::CountOccurrences;
using microtel::testing::EnclosingObject;

constexpr std::size_t kLogBufferBytes = 1024;
/// More leaves than the transport lets wait at once (64), and than the
/// Provider's own log exporter queues batches (256).
constexpr std::size_t kLeafCount = 300;
/// Nesting from a record's body outward: the body, the record, its ScopeLogs,
/// its ResourceLogs.
constexpr std::size_t kRecordLevel = 2;
constexpr std::size_t kResourceLogsLevel = 4;

/// The leaf's clock at an emit and at the encode.
constexpr std::uint64_t kEmitAt = 4'000;
constexpr std::uint64_t kEncodeAt = 10'000;
/// An emit's Unix time once the encode is taken to be the arrival.
constexpr std::int64_t kEmitUnix = kReceivedAtNs - static_cast<std::int64_t>(kEncodeAt - kEmitAt);

/// A logs-sending C leaf.
class LogsLeaf
{
public:
    explicit LogsLeaf(microtel_leaf_time_mode_t mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED,
                      std::int64_t index = 0,
                      std::uint16_t max_body = 0)
        : m_leaf(mode, "leaf-e2e-logs", index)
    {
        microtel_leaf_logs_config_t config{};
        config.struct_size = sizeof(config);
        config.max_body_bytes = max_body;
        m_status =
            microtel_leaf_logs_attach(m_leaf.Leaf(), &config, m_buffer.data(), m_buffer.size());
    }

    [[nodiscard]] bool Ready() const
    {
        return m_leaf.InitStatus() == MICROTEL_LEAF_OK && m_status == MICROTEL_LEAF_OK;
    }

    TestLeaf& Base()
    {
        return m_leaf;
    }

    microtel_leaf_status_t Emit(const std::string& body, std::uint64_t at = kEmitAt)
    {
        m_leaf.SetClock(at);
        return microtel_leaf_log_emit(
            m_leaf.Leaf(), MICROTEL_LEAF_SEVERITY_WARN, body.data(), body.size(), nullptr, 0);
    }

    /// One logs payload, through the streaming encoder.
    Frame Encode(std::string leaf_id, std::uint64_t at = kEncodeAt)
    {
        Frame frame{.leaf_id = std::move(leaf_id), .bytes = {}, .write_calls = 0};
        m_leaf.SetClock(at);
        std::size_t written = 0;
        EXPECT_EQ(microtel_leaf_logs_encode_to(m_leaf.Leaf(), &AppendToFrame, &frame, &written),
                  MICROTEL_LEAF_OK);
        EXPECT_EQ(written, frame.bytes.size());
        return frame;
    }

private:
    std::array<std::uint8_t, kLogBufferBytes> m_buffer{};
    TestLeaf m_leaf;
    microtel_leaf_status_t m_status = MICROTEL_LEAF_ERR_STATE;
};

microtel::IngestResult IngestLogs(microtel::LeafReceiver& receiver,
                                  const Frame& frame,
                                  std::int64_t received_at_ns = kReceivedAtNs)
{
    return Ingest(receiver, frame, received_at_ns, microtel::LeafSignal::Logs);
}

std::string BodyJson(const std::string& body)
{
    return R"("stringValue":")" + body + R"(")";
}

/// The concentrator fixture, reading the collector's leaf logs.
class LeafLogsE2e : public LeafE2e
{
protected:
    /// The record whose body is @p body, as the collector decoded it;
    /// @p levels out from its body.
    [[nodiscard]] std::string ReadRecord(const std::string& body,
                                         std::size_t levels = kRecordLevel) const
    {
        const std::string line = ReadLine(m_logs_file, BodyJson(body));
        return EnclosingObject(line, BodyJson(body), levels).value_or(std::string{});
    }

    /// How many times a record with body @p body has been exported.
    [[nodiscard]] std::size_t Exports(const std::string& body) const
    {
        return CountOccurrences(m_logs_file, BodyJson(body));
    }

    /// Wait for a marker record, sent now, so every earlier export is in the
    /// file too: leaf requests are sent one after another.
    void Fence()
    {
        const std::string marker = microtel::testing::UniqueMarker();
        LogsLeaf leaf;
        ASSERT_EQ(leaf.Emit(marker), MICROTEL_LEAF_OK);
        ASSERT_EQ(IngestLogs(*m_receiver, leaf.Encode(marker)).status,
                  microtel::IngestStatus::Accepted);
        Flush();
        ASSERT_FALSE(ReadRecord(marker).empty());
    }
};

// Everything a leaf's record has, with its time corrected and the receipt as
// its observed time, under the leaf's own Resource with the transport id and
// no reserved key.
TEST_P(LeafLogsE2e, ARecordReachesTheCollectorWhole)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    LogsLeaf leaf(MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, 3);
    ASSERT_TRUE(leaf.Ready());
    const std::string zone_key = "zone";
    const std::string zone = "a";
    const std::string count_key = "count";
    const std::array<microtel_leaf_kv_t, 2> attrs{StringKv(zone_key, zone), IntKv(count_key, -7)};
    leaf.Base().SetClock(kEmitAt);
    ASSERT_EQ(microtel_leaf_log_emit(leaf.Base().Leaf(),
                                     MICROTEL_LEAF_SEVERITY_ERROR,
                                     marker.data(),
                                     marker.size(),
                                     attrs.data(),
                                     attrs.size()),
              MICROTEL_LEAF_OK);
    const Frame frame = leaf.Encode(marker + ".leaf");
    // The backend under test is the one linked (leaf.h, encode_to).
    EXPECT_EQ(frame.write_calls > 1U, kBackend == "wire") << frame.write_calls;
    const auto r = IngestLogs(*m_receiver, frame);
    EXPECT_EQ(r.status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(r.log_records_accepted, 1U);

    Flush();
    const std::string record = ReadRecord(marker);
    ExpectContains(record, TimeJson("timeUnixNano", kEmitUnix));
    ExpectContains(record, TimeJson("observedTimeUnixNano", kReceivedAtNs));
    ExpectContains(record, R"("severityNumber":17)");
    ExpectContains(record, R"("body":{"stringValue":")" + marker + R"("})");
    ExpectContains(record, R"({"key":"zone","value":{"stringValue":"a"}})");
    ExpectContains(record, R"({"key":"count","value":{"intValue":"-7"}})");

    const std::string resource = ReadRecord(marker, kResourceLogsLevel);
    ExpectContains(resource, DeviceIdJson(marker + ".leaf"));
    ExpectContains(resource, R"({"key":"service.name","value":{"stringValue":"leaf-e2e-logs"}})");
    ExpectContains(resource, R"({"key":"sensor.index","value":{"intValue":"3"}})");
    ExpectContains(resource, R"("scope":{"name":"leaf.e2e"})");
    EXPECT_EQ(resource.find("microtel.leaf."), std::string::npos)
        << "reserved leaf attributes reached the collector: " << resource;
    Fence();
    EXPECT_EQ(Exports(marker), 1U);
}

// Many leaves in one flush, joined into a few requests (ICP 0056): each
// record exported once, under its own leaf's Resource, and none dropped.
TEST_P(LeafLogsE2e, ManyLeavesAreJoinedEachUnderItsOwnResource)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const auto name = [&marker](std::size_t i) { return marker + "." + std::to_string(i); };
    for (std::size_t i = 0; i < kLeafCount; ++i)
    {
        LogsLeaf leaf;
        ASSERT_EQ(leaf.Emit(name(i)), MICROTEL_LEAF_OK);
        ASSERT_EQ(IngestLogs(*m_receiver, leaf.Encode(name(i) + ".leaf")).status,
                  microtel::IngestStatus::Accepted);
    }
    Flush();
    std::set<std::string> requests;
    for (std::size_t i = 0; i < kLeafCount; ++i)
    {
        const std::string line = ReadLine(m_logs_file, BodyJson(name(i)));
        requests.insert(line);
        ExpectContains(
            EnclosingObject(line, BodyJson(name(i)), kResourceLogsLevel).value_or(std::string{}),
            DeviceIdJson(name(i) + ".leaf"));
        EXPECT_EQ(Exports(name(i)), 1U);
    }
    EXPECT_LT(requests.size(), kLeafCount / 10) << "one line is one request";
    const auto drops = m_provider->GetExporterHealth().drop_counters;
    EXPECT_EQ(drops.at(static_cast<std::size_t>(microtel::DropReason::TransportBusy)), 0U);
    EXPECT_EQ(drops.at(static_cast<std::size_t>(microtel::DropReason::QueueFull)), 0U);
}

// The two other time modes: a trusted sync is Unix time already, and a
// boot-relative leaf's time is moved by its anchor.
TEST_P(LeafLogsE2e, TimeModesCorrectTimestamps)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    LogsLeaf synced(MICROTEL_LEAF_TIME_SYNC_RELATIVE);
    LogsLeaf boot(MICROTEL_LEAF_TIME_BOOT_RELATIVE);
    ASSERT_TRUE(synced.Ready());
    ASSERT_TRUE(boot.Ready());
    // The sync: the leaf clock read 3'000 when Unix time was R - 5 s.
    constexpr std::int64_t kSyncLeafNow = 3'000;
    constexpr std::int64_t kSyncUnix = kReceivedAtNs - 5'000'000'000;
    synced.Base().SetClock(kSyncLeafNow);
    ASSERT_EQ(microtel_leaf_clock_sync(synced.Base().Leaf(), kSyncUnix, kSyncLeafNow),
              MICROTEL_LEAF_OK);
    ASSERT_EQ(synced.Emit(marker + ".sync"), MICROTEL_LEAF_OK);
    ASSERT_EQ(boot.Emit(marker + ".boot"), MICROTEL_LEAF_OK);
    EXPECT_EQ(IngestLogs(*m_receiver, synced.Encode(marker + ".sync-leaf")).status,
              microtel::IngestStatus::Accepted);
    EXPECT_EQ(IngestLogs(*m_receiver, boot.Encode(marker + ".boot-leaf")).status,
              microtel::IngestStatus::Accepted);
    EXPECT_EQ(m_receiver->Stats().time_fallbacks, 0U);
    Flush();
    ExpectContains(
        ReadRecord(marker + ".sync"),
        TimeJson("timeUnixNano", kSyncUnix + static_cast<std::int64_t>(kEmitAt) - kSyncLeafNow));
    ExpectContains(ReadRecord(marker + ".boot"), TimeJson("timeUnixNano", kEmitUnix));
}

// Reordering on the link: a late payload is exported once, a repeated one
// never, and one that stays missing is counted lost.
TEST_P(LeafLogsE2e, ALatePayloadArrivesOnceAndARepeatedOneNever)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    LogsLeaf leaf;
    std::vector<Frame> frames;
    for (int i = 0; i < 4; ++i)
    {
        ASSERT_EQ(leaf.Emit(marker + "." + std::to_string(i)), MICROTEL_LEAF_OK);
        frames.push_back(leaf.Encode(marker + ".leaf"));
    }
    EXPECT_EQ(IngestLogs(*m_receiver, frames[0]).status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(IngestLogs(*m_receiver, frames[3]).status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(IngestLogs(*m_receiver, frames[1]).status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(IngestLogs(*m_receiver, frames[1]).status, microtel::IngestStatus::PartiallyAccepted);
    const auto stats = m_receiver->Stats();
    EXPECT_EQ(stats.payloads_duplicate, 1U);
    EXPECT_EQ(stats.payloads_lost, 1U) << "frame 2";
    Flush();
    Fence();
    EXPECT_EQ(Exports(marker + ".0"), 1U);
    EXPECT_EQ(Exports(marker + ".1"), 1U);
    EXPECT_EQ(Exports(marker + ".2"), 0U);
    EXPECT_EQ(Exports(marker + ".3"), 1U);
}

// What a leaf drops and truncates is counted at the concentrator; a payload
// that only reports drops exports nothing.
TEST_P(LeafLogsE2e, DropsAndTruncationsAreCounted)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    LogsLeaf leaf(
        MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, 0, static_cast<std::uint16_t>(marker.size()));
    ASSERT_TRUE(leaf.Ready());
    ASSERT_EQ(leaf.Emit(marker + " and what does not fit"), MICROTEL_LEAF_OK);
    EXPECT_EQ(IngestLogs(*m_receiver, leaf.Encode(marker + ".leaf")).status,
              microtel::IngestStatus::Accepted);
    // More distinct attributes than a record may have.
    std::array<std::string, 5> keys{"a", "b", "c", "d", "e"};
    std::array<microtel_leaf_kv_t, 5> attrs{};
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        attrs.at(i) = IntKv(keys.at(i), 1);
    }
    ASSERT_EQ(
        microtel_leaf_log_emit(
            leaf.Base().Leaf(), MICROTEL_LEAF_SEVERITY_WARN, "x", 1, attrs.data(), attrs.size()),
        MICROTEL_LEAF_ERR_LIMIT);
    const auto drops_only = IngestLogs(*m_receiver, leaf.Encode(marker + ".leaf"));
    EXPECT_EQ(drops_only.status, microtel::IngestStatus::Accepted);
    EXPECT_EQ(drops_only.log_records_accepted, 0U);
    const auto stats = m_receiver->Stats();
    EXPECT_EQ(stats.leaf_truncated_bodies, 1U);
    EXPECT_EQ(stats.leaf_reported_drops, 1U);
    EXPECT_EQ(stats.log_payloads_accepted, 2U);
    Flush();
    EXPECT_FALSE(ReadRecord(marker).empty()) << "the body, cut where it stopped fitting";
}

// A payload cut short on the link, and one handed over as the wrong signal,
// are refused whole and counted, and nothing of them reaches the collector.
TEST_P(LeafLogsE2e, MalformedPayloadsAreRejectedAndCounted)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    LogsLeaf leaf;
    ASSERT_EQ(leaf.Emit(marker), MICROTEL_LEAF_OK);
    const Frame whole = leaf.Encode(marker + ".leaf");
    Frame truncated = whole;
    truncated.bytes.pop_back();
    EXPECT_EQ(IngestLogs(*m_receiver, truncated).status, microtel::IngestStatus::Malformed);
    EXPECT_EQ(Ingest(*m_receiver, whole, kReceivedAtNs, microtel::LeafSignal::Traces).status,
              microtel::IngestStatus::Malformed);
    EXPECT_EQ(Ingest(*m_receiver, whole, kReceivedAtNs, microtel::LeafSignal::Metrics).status,
              microtel::IngestStatus::Malformed);
    EXPECT_EQ(m_receiver->Stats().payloads_rejected, 3U);
    Fence();
    EXPECT_EQ(Exports(marker), 0U);
}

// What Shutdown drains: everything accepted before it.
TEST_P(LeafLogsE2e, ShutdownExportsWhatWasAccepted)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    LogsLeaf leaf;
    ASSERT_EQ(leaf.Emit(marker), MICROTEL_LEAF_OK);
    ASSERT_EQ(IngestLogs(*m_receiver, leaf.Encode(marker + ".leaf")).status,
              microtel::IngestStatus::Accepted);
    ASSERT_EQ(m_provider->Shutdown(kFlushTimeout), microtel::Status::Completed);
    EXPECT_FALSE(ReadRecord(marker).empty());
    ASSERT_EQ(leaf.Emit(marker), MICROTEL_LEAF_OK);
    EXPECT_EQ(IngestLogs(*m_receiver, leaf.Encode(marker + ".leaf")).status,
              microtel::IngestStatus::ShutDown);
    m_provider.reset();
}

// ---------------------------------------------------------------------------
// A full C++ node on the link (ICP 0036)
// ---------------------------------------------------------------------------

/// The node's transport: keeps each logs request, for the test to carry.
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
        if (request.signal == microtel::ExportSignal::Logs)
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

// A full node's record keeps its own times, severity text and event name,
// under the node's Resource.
TEST_P(LeafLogsE2e, AFullNodesRecordIsForwardedWithItsOwnTimes)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const auto link = std::make_shared<MemoryExportTransport::Link>();
    auto built = microtel::SdkBuilder{}
                     .WithProfileName(marker + ".node")
                     .WithServiceName("leaf-e2e-full-node")
                     .WithExportTransport(std::make_unique<MemoryExportTransport>(link),
                                          microtel::ExportTransportOptions{
                                              .traces = true, .metrics = false, .logs = true})
                     .Build();
    ASSERT_TRUE(built.has_value()) << built.error().message;
    const std::shared_ptr<microtel::Provider> node = std::move(*built);
    microtel::LogRecord record;
    record.time = UnixNs(kReceivedAtNs - 7);
    record.observed_time = UnixNs(kReceivedAtNs - 5);
    record.severity_number = microtel::SeverityNumber::Info2;
    record.severity_text = "NOTICE";
    record.event_name = "node.event";
    record.body = marker;
    node->GetLogger("node.e2e", "1.0")->Emit(std::move(record));
    EXPECT_EQ(node->Shutdown(kFlushTimeout), microtel::Status::Completed);
    ASSERT_EQ(link->requests.size(), 1U);
    const std::string id = std::string{kNodeIdPrefix} + marker;
    const auto r = m_receiver->Ingest(microtel::IngestRequest{
        .leaf_id = id,
        .payload = std::span<const std::byte>(link->requests.front()),
        .received_at = std::nullopt,
        .signal = microtel::LeafSignal::Logs,
    });
    EXPECT_EQ(r.status, microtel::IngestStatus::Accepted);

    Flush();
    const std::string got = ReadRecord(marker);
    ExpectContains(got, TimeJson("timeUnixNano", kReceivedAtNs - 7));
    ExpectContains(got, TimeJson("observedTimeUnixNano", kReceivedAtNs - 5));
    ExpectContains(got, R"("severityNumber":10)");
    ExpectContains(got, R"("severityText":"NOTICE")");
    ExpectContains(got, R"("eventName":"node.event")");
    const std::string resource = ReadRecord(marker, kResourceLogsLevel);
    ExpectContains(resource,
                   R"({"key":"service.name","value":{"stringValue":"leaf-e2e-full-node"}})");
    ExpectContains(resource, DeviceIdJson(id));
    ExpectContains(resource, R"("scope":{"name":"node.e2e","version":"1.0"})");
}

#if MICROTEL_LEAF_TRACES

/// The string field @p name of @p object, e.g. a record's `traceId`.
std::string StringField(const std::string& object, const std::string& name)
{
    const std::string key = "\"" + name + "\":\"";
    const std::size_t at = object.find(key);
    if (at == std::string::npos)
    {
        ADD_FAILURE() << "no " << name << " in: " << object;
        return {};
    }
    const std::size_t first = at + key.size();
    return object.substr(first, object.find('"', first) - first);
}

/// Emit @p body in @p span.
microtel_leaf_status_t EmitInSpan(LogsLeaf& leaf,
                                  microtel_leaf_span_t span,
                                  const std::string& body)
{
    return microtel_leaf_log_emit_in_span(leaf.Base().Leaf(),
                                          span,
                                          MICROTEL_LEAF_SEVERITY_INFO,
                                          body.data(),
                                          body.size(),
                                          nullptr,
                                          0);
}

// The all-on profile: a record emitted in a span carries, at the collector,
// the trace and span ids the collector has for that span, though the two
// arrived in different payloads and pipelines. One emitted outside has none.
TEST_P(LeafLogsE2e, ARecordInASpanHasThatSpansIdsAtTheCollector)
{
    ASSERT_NE(m_receiver, nullptr) << kNoConcentrator;
    const std::string marker = microtel::testing::UniqueMarker();
    const std::string id = marker + ".leaf";
    LogsLeaf leaf;
    ASSERT_TRUE(leaf.Ready());
    microtel_leaf_t* const raw = leaf.Base().Leaf();
    const std::array<std::string, 2> names{marker + ".span0", marker + ".span1"};
    std::array<microtel_leaf_span_t, 2> spans{};
    leaf.Base().SetClock(kEmitAt);
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        ASSERT_EQ(microtel_leaf_span_start(raw,
                                           &spans.at(i),
                                           names.at(i).data(),
                                           names.at(i).size(),
                                           MICROTEL_LEAF_SPAN_KIND_INTERNAL,
                                           nullptr),
                  MICROTEL_LEAF_OK);
        ASSERT_EQ(EmitInSpan(leaf, spans.at(i), names.at(i) + ".log"), MICROTEL_LEAF_OK);
        ASSERT_EQ(microtel_leaf_span_end(raw, spans.at(i)), MICROTEL_LEAF_OK);
    }
    ASSERT_EQ(leaf.Emit(marker + ".outside"), MICROTEL_LEAF_OK);
    // The spans leave first, so the records must have kept their ids.
    Frame traces{.leaf_id = id, .bytes = {}, .write_calls = 0};
    std::size_t written = 0;
    ASSERT_EQ(microtel_leaf_encode_to(raw, &AppendToFrame, &traces, &written), MICROTEL_LEAF_OK);
    EXPECT_EQ(Ingest(*m_receiver, traces, kReceivedAtNs).spans_accepted, 2U);
    EXPECT_EQ(IngestLogs(*m_receiver, leaf.Encode(id)).log_records_accepted, 3U);
    EXPECT_EQ(m_receiver->Stats().leaf_restarts, 0U);

    Flush();
    std::set<std::string> span_ids;
    for (const auto& name : names)
    {
        const std::string needle = R"("name":")" + name + R"(")";
        const std::string span =
            EnclosingObject(ReadLine(m_output_file, needle), needle, 1).value_or(std::string{});
        const std::string record = ReadRecord(name + ".log");
        EXPECT_EQ(StringField(record, "traceId"), StringField(span, "traceId"));
        EXPECT_EQ(StringField(record, "spanId"), StringField(span, "spanId"));
        span_ids.insert(StringField(record, "spanId"));
        ExpectContains(ReadRecord(name + ".log", kResourceLogsLevel), DeviceIdJson(id));
    }
    EXPECT_EQ(span_ids.size(), names.size()) << "each record its own span";
    const std::string outside = ReadRecord(marker + ".outside");
    EXPECT_FALSE(outside.empty());
    EXPECT_EQ(outside.find("spanId\":\"" + *span_ids.begin()), std::string::npos) << outside;
}

#endif

INSTANTIATE_TEST_SUITE_P(Protocols,
                         LeafLogsE2e,
                         ::testing::Values(microtel::Protocol::Http, microtel::Protocol::Grpc),
                         ProtocolName);

}  // namespace
