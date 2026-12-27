// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// SdkLeafReceiver's logs ingest (docs/leaf-metrics-logs-design.md §4.1, §4.3,
// §4.4; ICP 0050): the envelope, payload validation, sequence state with late
// payloads, Resources, times, limits and counts. Payloads are hand-built
// results of the dumb mock decoder, or real bytes through the upb decoders
// where the two halves have to agree. Accepted records go to a recording
// processor, or to a real BatchLogRecordProcessor for its queue.

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/log_sink.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_clock.hpp"
#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_leaf_log_processor.hpp"
#include "fakes/fake_log_exporter.hpp"
#include "fakes/fake_span_processor.hpp"
#include "fakes/fake_steady_clock.hpp"
#include "mocks/mock_leaf_metrics_sink.hpp"
#include "mocks/mock_otlp_logs_decoder.hpp"
#include "mocks/mock_sampler.hpp"
#include "sdk/batch_log_record_processor.hpp"
#include "sdk/leaf_logs.hpp"
#include "sdk/leaf_receiver.hpp"
#include "wire/encoder/otlp_encoder.hpp"
#include "wire/encoder/otlp_logs_decoder.hpp"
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
#include <iterator>
#include <memory>
#include <optional>
#include <set>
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

using namespace std::chrono_literals;

namespace
{

constexpr std::string_view kLeaf = "can0:0x1a4";
constexpr std::string_view kNode = "node";
constexpr std::int64_t kSecond = 1'000'000'000;
/// A record's time and the payload's encode time, on the leaf's clock.
constexpr std::int64_t kEmit = 60 * kSecond;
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

/// The reserved keys of a leaf's logs payload (design §2.3).
struct Header
{
    std::int64_t proto = 2;
    std::optional<std::int64_t> signal = 2;
    std::optional<std::int64_t> seq = 1;
    mt::LeafTimeMode mode = mt::LeafTimeMode::ConcentratorStamped;
    std::optional<std::int64_t> encode_time = kEncode;
    std::optional<std::int64_t> sync_age;
    std::optional<std::int64_t> boot_id;
    std::optional<std::int64_t> dropped_logs;
    std::optional<std::int64_t> truncated_bodies;
    std::string version = "1.0";
};

std::vector<mt::KeyValue> Reserved(const Header& h)
{
    std::vector<mt::KeyValue> attrs{
        {.key = "service.name", .value = std::string{"boiler"}},
        {.key = "service.version", .value = h.version},
        {.key = "microtel.leaf.proto", .value = h.proto},
        {.key = "microtel.leaf.time_mode", .value = static_cast<std::int64_t>(h.mode)},
    };
    const std::pair<const char*, std::optional<std::int64_t>> optional[] = {
        {"microtel.leaf.signal", h.signal},
        {"microtel.leaf.seq", h.seq},
        {"microtel.leaf.encode_time", h.encode_time},
        {"microtel.leaf.sync_age", h.sync_age},
        {"microtel.leaf.boot_id", h.boot_id},
        {"microtel.leaf.dropped_logs", h.dropped_logs},
        {"microtel.leaf.truncated_bodies", h.truncated_bodies},
    };
    for (const auto& [key, value] : optional)
    {
        if (value.has_value())
        {
            attrs.push_back({.key = key, .value = *value});
        }
    }
    return attrs;
}

mt::LogRecord Record(std::string body, std::int64_t time = kEmit)
{
    mt::LogRecord rec;
    rec.time = Ns(time);
    rec.severity_number = mt::SeverityNumber::Info;
    rec.body = std::move(body);
    return rec;
}

mti::DecodedResourceLogs Logs(std::vector<mt::KeyValue> resource,
                              std::vector<mt::LogRecord> records)
{
    mti::DecodedResourceLogs rl;
    rl.resource = std::move(resource);
    rl.scopes.push_back(mti::DecodedScopeLogs{
        .scope = mti::InstrumentationScope{.name = "leaf-lib", .version = "1"},
        .records = std::move(records),
    });
    return rl;
}

/// A leaf's payload of one record named after its sequence number.
mti::DecodedResourceLogs LeafPayload(const Header& h)
{
    return Logs(Reserved(h), {Record("seq " + std::to_string(h.seq.value_or(0)))});
}

mti::DecodedResourceLogs DropsOnly(Header h, std::int64_t dropped)
{
    h.dropped_logs = dropped;
    return Logs(Reserved(h), {});
}

/// A full node's ResourceLogs: no leaf header, its own times.
mti::DecodedResourceLogs NodePayload(const std::string& service, std::vector<mt::LogRecord> records)
{
    return Logs({{.key = "service.name", .value = service}}, std::move(records));
}

// One byte is enough: the mock decoder never reads the payload.
constexpr std::byte kOneByte[1] = {std::byte{0}};

mt::IngestRequest LogsRequest(std::int64_t received = kArrival, std::string_view leaf_id = kLeaf)
{
    return mt::IngestRequest{.leaf_id = leaf_id,
                             .payload = std::span<const std::byte>{kOneByte},
                             .received_at = Ns(received),
                             .signal = mt::LeafSignal::Logs};
}

std::uint64_t Drops(const mtm::FakeDiagnosticsSink& sink, mt::DropReason reason)
{
    return sink.drop_counters.at(static_cast<std::size_t>(reason));
}

std::string BodyOf(const mt::LogRecord& record)
{
    const auto* const s = std::get_if<std::string>(&record.body);
    return s != nullptr ? *s : std::string{"(not a string)"};
}

std::optional<mt::AttributeValue> Attr(const mt::Resource& resource, std::string_view key)
{
    const auto& attrs = resource.Attributes();
    const auto it = std::ranges::find(attrs, key, &mt::KeyValue::key);
    return it == attrs.end() ? std::nullopt : std::optional{it->value};
}

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

class LeafReceiverLogsTest : public ::testing::Test
{
public:
    mtm::FakeSpanProcessor spans;
    mtm::FakeLeafLogProcessor logs;
    mtm::FakeDiagnosticsSink sink;
    mtm::MockSampler sampler;
    mtm::MockLeafMetricsSink metrics_sink;
    mtm::MockOtlpLogsDecoder* decoder = nullptr;  // owned by the receiver
    mt::LeafReceiverOptions options;
    mts::LogLimitOptions limits;
    mtm::FakeClock wall;
    mtm::FakeSteadyClock steady;

    LeafReceiverLogsTest()
    {
        options.leaves.emplace_back(
            std::string{kNode},
            mt::LeafConfig{.time_mode = mt::LeafTimeMode::Unix, .resource = {}});
    }

    mts::LeafReceiverDeps Deps()
    {
        return mts::LeafReceiverDeps{
            .owner = nullptr,
            .sampler = &sampler,
            .processor = &spans,
            .batch_processor = nullptr,
            .diagnostics = &sink,
            .decoder = std::make_unique<mt::wire::OtlpTraceDecoder>(),
            .span_limits = {},
            .clock = &wall,
            .steady_clock = &steady,
            .metrics_decoder = std::make_unique<mt::wire::OtlpMetricsDecoder>(),
            .metrics_sink = &metrics_sink,
            .logs_decoder = std::make_unique<mt::wire::OtlpLogsDecoder>(),
            .log_owner = nullptr,
            .log_processor = &logs,
            .batch_log_processor = nullptr,
            .log_limits = limits,
        };
    }

    /// A receiver whose logs decoder is the mock.
    std::unique_ptr<mts::SdkLeafReceiver> Make(mts::BatchLogRecordProcessor* batch = nullptr)
    {
        auto deps = Deps();
        auto mock = std::make_unique<mtm::MockOtlpLogsDecoder>();
        decoder = mock.get();
        deps.logs_decoder = std::move(mock);
        if (batch != nullptr)
        {
            deps.log_processor = batch;
            deps.batch_log_processor = batch;
        }
        return std::make_unique<mts::SdkLeafReceiver>(options, std::move(deps));
    }

    /// A receiver with the upb decoder of every signal.
    std::unique_ptr<mts::SdkLeafReceiver> MakeReal()
    {
        return std::make_unique<mts::SdkLeafReceiver>(options, Deps());
    }

    mt::IngestResult SendAll(mts::SdkLeafReceiver& rx,
                             std::vector<mti::DecodedResourceLogs> payload,
                             std::int64_t received = kArrival,
                             std::string_view leaf_id = kLeaf) const
    {
        decoder->result_to_return = std::move(payload);
        return rx.Ingest(LogsRequest(received, leaf_id));
    }

    mt::IngestResult Send(mts::SdkLeafReceiver& rx,
                          mti::DecodedResourceLogs payload,
                          std::int64_t received = kArrival,
                          std::string_view leaf_id = kLeaf) const
    {
        std::vector<mti::DecodedResourceLogs> v;
        v.push_back(std::move(payload));
        return SendAll(rx, std::move(v), received, leaf_id);
    }

    /// Ingest a payload expected to be refused as Malformed, counted once.
    void ExpectMalformed(mts::SdkLeafReceiver& rx,
                         std::vector<mti::DecodedResourceLogs> payload,
                         std::string_view leaf_id = kLeaf) const
    {
        const auto before = Drops(sink, mt::DropReason::LeafPayloadMalformed);
        const auto emitted = logs.emitted.size();
        const auto r = SendAll(rx, std::move(payload), kArrival, leaf_id);
        EXPECT_EQ(r.status, mt::IngestStatus::Malformed);
        EXPECT_EQ(r.log_records_accepted + r.log_records_dropped, 0U);
        EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadMalformed), before + 1);
        EXPECT_EQ(logs.emitted.size(), emitted);
    }

    void ExpectMalformed(mts::SdkLeafReceiver& rx,
                         mti::DecodedResourceLogs payload,
                         std::string_view leaf_id = kLeaf) const
    {
        std::vector<mti::DecodedResourceLogs> v;
        v.push_back(std::move(payload));
        ExpectMalformed(rx, std::move(v), leaf_id);
    }
};

// ---------------------------------------------------------------------------
// The pipeline, the limits and the hand-off
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverLogsTest, WithoutADecoderOrAProcessorALogsPayloadIsDisabled)
{
    auto no_processor = Deps();
    no_processor.log_processor = nullptr;
    auto no_decoder = Deps();
    no_decoder.logs_decoder = nullptr;
    for (auto* const deps : {&no_processor, &no_decoder})
    {
        mts::SdkLeafReceiver rx{options, std::move(*deps)};
        EXPECT_EQ(rx.Ingest(LogsRequest()).status, mt::IngestStatus::Disabled);
        EXPECT_EQ(rx.Stats().payloads_rejected, 0U);
    }
}

TEST_F(LeafReceiverLogsTest, AnAcceptedPayloadReachesTheProcessorUnderTheLeafsResource)
{
    auto rx = Make();
    auto payload = LeafPayload({});
    payload.scopes.front().records.push_back(Record("second"));
    const auto r = Send(*rx, std::move(payload));
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.log_records_accepted, 2U);
    EXPECT_EQ(r.log_records_dropped, 0U);
    ASSERT_EQ(logs.emitted.size(), 2U);
    const auto& first = logs.emitted[0];
    EXPECT_EQ(BodyOf(first.record), "seq 1");
    EXPECT_EQ(first.scope.name, "leaf-lib");
    ASSERT_NE(first.resource, nullptr);
    EXPECT_EQ(first.resource, logs.emitted[1].resource) << "one object, so one export batch";
    EXPECT_EQ(Attr(*first.resource, "service.name"), mt::AttributeValue{std::string{"boiler"}});
    EXPECT_EQ(Attr(*first.resource, "device.id"), mt::AttributeValue{std::string{kLeaf}});
    for (const auto& kv : first.resource->Attributes())
    {
        EXPECT_FALSE(kv.key.starts_with("microtel.leaf.")) << kv.key;
    }
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.log_payloads_accepted, 1U);
    EXPECT_EQ(stats.payloads_accepted, 1U);
}

TEST_F(LeafReceiverLogsTest, TheDecoderGetsTheRecordLimitAndTheLogsArenaCap)
{
    options.max_payload_bytes = 4096;
    options.max_log_records_per_payload = 33;
    auto rx = Make();
    (void)Send(*rx, LeafPayload({}));
    EXPECT_EQ(decoder->last_limits.max_records, 33U);
    EXPECT_EQ(decoder->last_limits.max_depth, 16U);
    EXPECT_EQ(decoder->last_limits.max_arena_bytes, mts::LogsArenaCap(4096, 33));
}

TEST_F(LeafReceiverLogsTest, ADecoderFailureAndAnOversizedPayloadAreRejectedAsTheySay)
{
    options.max_payload_bytes = 1;
    auto rx = Make();
    decoder->result_to_return = mt::make_unexpected(mti::DecodeFailure::TooLarge);
    EXPECT_EQ(rx->Ingest(LogsRequest()).status, mt::IngestStatus::TooLarge);
    decoder->result_to_return = mt::make_unexpected(mti::DecodeFailure::Malformed);
    EXPECT_EQ(rx->Ingest(LogsRequest()).status, mt::IngestStatus::Malformed);
    const std::vector<std::byte> two(2);
    auto request = LogsRequest();
    request.payload = two;
    EXPECT_EQ(rx->Ingest(request).status, mt::IngestStatus::TooLarge);
    EXPECT_EQ(decoder->decode_call_count, 2) << "refused before the decode";
    EXPECT_EQ(Drops(sink, mt::DropReason::LeafPayloadTooLarge), 2U);
    EXPECT_EQ(rx->Stats().payloads_rejected, 3U);
}

TEST_F(LeafReceiverLogsTest, AfterShutdownAPayloadIsRefusedUndecoded)
{
    auto rx = Make();
    rx->MarkShutDown();
    EXPECT_EQ(Send(*rx, LeafPayload({})).status, mt::IngestStatus::ShutDown);
    EXPECT_EQ(decoder->decode_call_count, 0);
    EXPECT_EQ(rx->Stats().payloads_post_shutdown, 1U);
}

TEST_F(LeafReceiverLogsTest, SurplusAndUnrepresentableAttributesAreCountedAsTheLimit)
{
    limits.max_attributes = 2;
    auto rx = Make();
    auto payload = LeafPayload({});
    auto& record = payload.scopes.front().records.front();
    record.attributes.assign(5, mt::KeyValue{.key = "k", .value = true});
    // What the decoder reports for one attribute it could not hold.
    record.dropped_attributes_count = 1;
    payload.dropped_log_attributes = 1;
    EXPECT_EQ(Send(*rx, std::move(payload)).status, mt::IngestStatus::Accepted);
    ASSERT_EQ(logs.emitted.size(), 1U);
    EXPECT_EQ(logs.emitted[0].record.attributes.size(), 2U);
    EXPECT_EQ(logs.emitted[0].record.dropped_attributes_count, 4U);
    EXPECT_EQ(Drops(sink, mt::DropReason::LogAttributeLimit), 4U);
}

// ---------------------------------------------------------------------------
// The log queue
// ---------------------------------------------------------------------------

mti::DecodedResourceLogs FourRecords()
{
    auto payload = LeafPayload({});
    payload.scopes.front().records = {Record("a"), Record("b"), Record("c"), Record("d")};
    return payload;
}

/// A queue of three that only a flush drains.
mt::BatchOptions QueueOfThree(mt::DropPolicy policy)
{
    return mt::BatchOptions{.max_queue_size = 3,
                            .max_export_batch_size = 3,
                            .schedule_delay = std::chrono::hours{1},
                            .drop_policy = policy};
}

std::vector<std::string> Exported(const mtm::FakeLogExporter& exporter)
{
    std::vector<std::string> bodies;
    for (const auto& batch : exporter.exported)
    {
        for (const auto& record : batch.Records())
        {
            bodies.push_back(BodyOf(record));
        }
    }
    return bodies;
}

/// Holds its worker inside the first Export, so the queue fills. Test-local.
class HeldExporter final : public mtm::FakeLogExporter
{
public:
    std::atomic<bool> release{false};
    std::atomic<bool> entered{false};

    [[nodiscard]] mti::ExportResult Export(mti::LogBatchHandle&& batch) noexcept override
    {
        entered = true;
        entered.notify_all();
        release.wait(false);
        return FakeLogExporter::Export(std::move(batch));
    }
};

struct FilledPartWay
{
    mt::IngestResult result;
    std::vector<std::string> exported;  ///< of the payload's records
};

/// Hands in a payload of four while the worker is held and the queue of three
/// is empty.
FilledPartWay FillPartWay(LeafReceiverLogsTest& t, mt::DropPolicy policy)
{
    HeldExporter exporter;
    mts::BatchLogRecordProcessor batch{
        &exporter, std::make_shared<const mt::Resource>(), QueueOfThree(policy), &t.sink};
    const std::vector<std::string> own(3, "own");
    for (const auto& body : own)
    {
        batch.OnEmit(Record(body), mti::InstrumentationScope{.name = "own"});
    }
    exporter.entered.wait(false);
    auto rx = t.Make(&batch);
    FilledPartWay out{.result = t.Send(*rx, FourRecords()), .exported = {}};
    exporter.release = true;
    exporter.release.notify_all();
    EXPECT_EQ(batch.Shutdown(5s), mt::Status::Completed);
    out.exported = Exported(exporter);
    out.exported.erase(out.exported.begin(),
                       out.exported.begin() + static_cast<std::ptrdiff_t>(own.size()));
    return out;
}

TEST_F(LeafReceiverLogsTest, AQueueThatFillsPartWayRefusesTheRest)
{
    const auto r = FillPartWay(*this, mt::DropPolicy::DropNewest);
    EXPECT_EQ(r.result.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.result.log_records_accepted, 3U);
    EXPECT_EQ(r.result.log_records_dropped, 1U);
    EXPECT_EQ(r.exported, (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_EQ(Drops(sink, mt::DropReason::QueueFull), 1U);
}

TEST_F(LeafReceiverLogsTest, UnderDropOldestEveryRecordIsTakenAndTheOldestGoes)
{
    const auto r = FillPartWay(*this, mt::DropPolicy::DropOldest);
    EXPECT_EQ(r.result.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.result.log_records_accepted, 4U);
    EXPECT_EQ(r.exported, (std::vector<std::string>{"b", "c", "d"}));
    EXPECT_EQ(Drops(sink, mt::DropReason::QueueFull), 1U);
}

TEST_F(LeafReceiverLogsTest, AProcessorThatHasStoppedRefusesEveryRecord)
{
    mtm::FakeLogExporter exporter;
    mts::BatchLogRecordProcessor batch{&exporter,
                                       std::make_shared<const mt::Resource>(),
                                       QueueOfThree(mt::DropPolicy::DropNewest),
                                       &sink};
    ASSERT_EQ(batch.Shutdown(5s), mt::Status::Completed);
    auto rx = Make(&batch);
    const auto r = Send(*rx, FourRecords());
    EXPECT_EQ(r.log_records_dropped, 4U);
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(Drops(sink, mt::DropReason::PostShutdown), 4U);
}

// ---------------------------------------------------------------------------
// Validation: every rule rejects the whole payload
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverLogsTest, AnEnvelopeThatDoesNotSayLogsIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx, LeafPayload({.proto = 1}));
    ExpectMalformed(*rx, LeafPayload({.proto = 3}));
    for (const std::optional<std::int64_t> signal : {std::optional<std::int64_t>{},
                                                     std::optional<std::int64_t>{0},
                                                     std::optional<std::int64_t>{1},
                                                     std::optional<std::int64_t>{3}})
    {
        ExpectMalformed(*rx, LeafPayload({.signal = signal}));
    }
    ExpectMalformed(*rx, LeafPayload({.seq = std::nullopt}));
    ExpectMalformed(*rx, LeafPayload({.seq = 0}));
    ExpectMalformed(*rx, LeafPayload({.seq = -1}));
}

TEST_F(LeafReceiverLogsTest, AKnownKeyOfTheWrongTypeIsMalformed)
{
    auto rx = Make();
    for (const char* const key : {"microtel.leaf.dropped_logs", "microtel.leaf.truncated_bodies"})
    {
        auto payload = LeafPayload({});
        payload.resource.push_back({.key = key, .value = std::string{"1"}});
        ExpectMalformed(*rx, std::move(payload));
    }
}

TEST_F(LeafReceiverLogsTest, ATimeModeWithoutItsAttributesIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(
        *rx, LeafPayload({.mode = mt::LeafTimeMode::BootRelative, .encode_time = std::nullopt}));
    ExpectMalformed(*rx, LeafPayload({.mode = mt::LeafTimeMode::SyncRelative}));
    ExpectMalformed(*rx, LeafPayload({.mode = mt::LeafTimeMode::Unix}));
    EXPECT_EQ(Send(*rx, LeafPayload({.mode = mt::LeafTimeMode::BootRelative})).status,
              mt::IngestStatus::Accepted)
        << "no boot_id means a zero one";
}

TEST_F(LeafReceiverLogsTest, AHeaderOnlyPayloadIsMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx, Logs(Reserved({}), {}));
    ExpectMalformed(*rx, DropsOnly({}, 0));
    ExpectMalformed(*rx, DropsOnly({}, -4));
    ExpectMalformed(*rx, Logs(Reserved({.truncated_bodies = 3}), {}));
}

TEST_F(LeafReceiverLogsTest, NoResourceLogsAndAMixOfLeafAndNodeAreMalformed)
{
    auto rx = Make();
    ExpectMalformed(*rx, std::vector<mti::DecodedResourceLogs>{});
    const auto node = NodePayload("n", {Record("x")});
    const auto leaf = LeafPayload({});
    for (const std::string_view sender : {kLeaf, kNode})
    {
        ExpectMalformed(*rx, {leaf, leaf}, sender);
        ExpectMalformed(*rx, {node, leaf}, sender);
        ExpectMalformed(*rx, {leaf, node}, sender);
    }
}

TEST_F(LeafReceiverLogsTest, ALeafRecordWithoutAStringBodyRefusesThePayload)
{
    auto rx = Make();
    auto not_a_string = LeafPayload({});
    not_a_string.non_string_bodies = 1;
    ExpectMalformed(*rx, std::move(not_a_string));
    // Refused on its own count too: a skipped record must never leave the rest
    // of a leaf's payload accepted.
    auto skipped = LeafPayload({});
    skipped.unrepresentable_bodies = 1;
    ExpectMalformed(*rx, std::move(skipped));
}

TEST_F(LeafReceiverLogsTest, AnUnknownLeafIsRefusedBeforeTheDecode)
{
    options.unknown_leaf = mt::UnknownLeafPolicy::Reject;
    auto rx = Make();
    EXPECT_EQ(Send(*rx, LeafPayload({})).status, mt::IngestStatus::UnknownLeaf);
    EXPECT_EQ(decoder->decode_call_count, 0);
}

// ---------------------------------------------------------------------------
// A full node (ICP 0036)
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverLogsTest, AnUndeclaredPayloadIsTakenFromAUnixSenderOnly)
{
    auto rx = Make();
    ExpectMalformed(*rx, NodePayload("n", {Record("x")}));
    EXPECT_EQ(Send(*rx, NodePayload("n", {Record("x")}), kArrival, kNode).status,
              mt::IngestStatus::Accepted);
}

TEST_F(LeafReceiverLogsTest, AFullNodesTimesAreKeptAndAnUnsetObservedTimeIsTheArrival)
{
    auto rx = Make();
    auto stamped = Record("stamped", 5);
    stamped.observed_time = Ns(9);
    auto no_time = Record("no time", 0);
    no_time.observed_time = Ns(9);
    (void)Send(
        *rx, NodePayload("n", {stamped, no_time, Record("no observed", 5)}), kArrival, kNode);
    ASSERT_EQ(logs.emitted.size(), 3U);
    EXPECT_EQ(NsOf(logs.emitted[0].record.time), 5);
    EXPECT_EQ(NsOf(logs.emitted[0].record.observed_time), 9);
    EXPECT_EQ(NsOf(logs.emitted[1].record.time), 0) << "unknown stays unknown";
    EXPECT_EQ(NsOf(logs.emitted[2].record.observed_time), kArrival);

    // An arrival before the epoch is clamped.
    (void)Send(*rx, NodePayload("n", {Record("early", 5)}), -kSecond, kNode);
    EXPECT_EQ(NsOf(logs.emitted.back().record.observed_time), 0);
}

TEST_F(LeafReceiverLogsTest, ATimelessRecordRefusesAFullNodesPayload)
{
    auto rx = Make();
    auto payload = NodePayload("n", {Record("x")});
    payload.timeless_records = 1;
    ExpectMalformed(*rx, std::move(payload), kNode);
    // Skipped for its body, so that no record is left to look at.
    auto skipped = NodePayload("n", {});
    skipped.unrepresentable_bodies = 1;
    skipped.non_string_bodies = 1;
    skipped.timeless_records = 1;
    ExpectMalformed(*rx, std::move(skipped), kNode);
}

TEST_F(LeafReceiverLogsTest, AFullNodesUnrepresentableBodiesAreDroppedAndTheRestKept)
{
    auto rx = Make();
    auto payload = NodePayload("n", {Record("kept")});
    payload.unrepresentable_bodies = 2;
    payload.non_string_bodies = 2;
    auto r = Send(*rx, std::move(payload), kArrival, kNode);
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.log_records_accepted, 1U);
    EXPECT_EQ(r.log_records_dropped, 2U);

    auto only = NodePayload("n", {});
    only.unrepresentable_bodies = 1;
    only.non_string_bodies = 1;
    r = Send(*rx, std::move(only), kArrival, kNode);
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.log_records_accepted, 0U);
    EXPECT_EQ(r.log_records_dropped, 1U);
    EXPECT_EQ(rx->Stats().log_payloads_accepted, 2U);
}

TEST_F(LeafReceiverLogsTest, AFullNodesEveryResourceLogsKeepsItsOwnResource)
{
    options.leaf_id_attribute = "";
    auto rx = Make();
    const auto r = SendAll(*rx,
                           {NodePayload("a", {Record("1")}),
                            NodePayload("b", {}),
                            NodePayload("c", {Record("2"), Record("3")})},
                           kArrival,
                           kNode);
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.log_records_accepted, 3U);
    ASSERT_EQ(logs.emitted.size(), 3U);
    EXPECT_EQ(Attr(*logs.emitted[0].resource, "service.name"),
              mt::AttributeValue{std::string{"a"}});
    EXPECT_EQ(Attr(*logs.emitted[2].resource, "service.name"),
              mt::AttributeValue{std::string{"c"}});
}

// A sender configured unix may still send a leaf payload, and is then a leaf.
TEST_F(LeafReceiverLogsTest, ADeclaredPayloadFromAUnixSenderIsALeafs)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1}), kArrival, kNode);
    EXPECT_EQ(NsOf(logs.emitted.at(0).record.observed_time), kArrival);
    EXPECT_EQ(NsOf(logs.emitted.at(0).record.time), kArrival - (kEncode - kEmit));
    (void)Send(*rx, LeafPayload({.seq = 3}), kArrival, kNode);
    EXPECT_EQ(rx->Stats().payloads_lost, 1U);
}

// ---------------------------------------------------------------------------
// Times
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverLogsTest, ALeafsTimeIsCorrectedByItsModeAndObservedOnArrival)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({}), kArrival, "clock");
    (void)Send(*rx, LeafPayload({.encode_time = std::nullopt}), kArrival, "no clock");
    constexpr std::int64_t kSynced = kArrival - (5 * kSecond);
    auto synced = LeafPayload(
        {.mode = mt::LeafTimeMode::SyncRelative, .encode_time = kArrival, .sync_age = kSecond});
    synced.scopes.front().records.front().time = Ns(kSynced);
    (void)Send(*rx, synced, kArrival, "synced");
    ASSERT_EQ(logs.emitted.size(), 3U);
    EXPECT_EQ(NsOf(logs.emitted[0].record.time), kArrival - (kEncode - kEmit));
    EXPECT_EQ(NsOf(logs.emitted[1].record.time), kArrival);
    EXPECT_EQ(NsOf(logs.emitted[2].record.time), kSynced);
    for (const auto& emitted : logs.emitted)
    {
        EXPECT_EQ(NsOf(emitted.record.observed_time), kArrival);
    }
    EXPECT_EQ(rx->Stats().time_fallbacks, 0U);

    synced.resource = Reserved({.mode = mt::LeafTimeMode::SyncRelative,
                                .encode_time = kArrival,
                                .sync_age = 7200 * kSecond});
    (void)Send(*rx, std::move(synced), kArrival, "stale sync");
    EXPECT_EQ(rx->Stats().time_fallbacks, 1U);
}

Header BootRelative(std::int64_t seq, std::int64_t encoded)
{
    return Header{.seq = seq, .mode = mt::LeafTimeMode::BootRelative, .encode_time = encoded};
}

// A late payload uses the leaf's anchor and adds nothing to it: its long delay
// would otherwise move every later record.
TEST_F(LeafReceiverLogsTest, ALateBootRelativePayloadUsesTheAnchorAndDoesNotMoveIt)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload(BootRelative(1, kEncode)), kArrival);
    (void)Send(
        *rx, LeafPayload(BootRelative(3, kEncode + (2 * kSecond))), kArrival + (2 * kSecond));
    constexpr std::int64_t kAnchored = kArrival - (kEncode - kEmit);
    // Encoded one second in, and 40 s on the way.
    (void)Send(*rx, LeafPayload(BootRelative(2, kEncode + kSecond)), kArrival + (41 * kSecond));
    ASSERT_EQ(logs.emitted.size(), 3U);
    EXPECT_EQ(NsOf(logs.emitted[2].record.time), kAnchored);
    EXPECT_EQ(NsOf(logs.emitted[2].record.observed_time), kArrival + (41 * kSecond));
    (void)Send(
        *rx, LeafPayload(BootRelative(4, kEncode + (3 * kSecond))), kArrival + (3 * kSecond));
    EXPECT_EQ(NsOf(logs.emitted[3].record.time), kAnchored);
}

// ---------------------------------------------------------------------------
// Sequence, reboots and what a refused payload leaves alone
// ---------------------------------------------------------------------------

TEST_F(LeafReceiverLogsTest, ALatePayloadIsTakenOnceAndComesOffTheLostCount)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1}));
    (void)Send(*rx, LeafPayload({.seq = 4}));
    EXPECT_EQ(rx->Stats().payloads_lost, 2U);
    EXPECT_EQ(Send(*rx, LeafPayload({.seq = 2})).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(rx->Stats().payloads_lost, 1U);
    const auto again = Send(*rx, LeafPayload({.seq = 2}));
    EXPECT_EQ(again.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(again.log_records_dropped, 1U);
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.payloads_duplicate, 1U);
    EXPECT_EQ(stats.payloads_lost, 1U);
    EXPECT_EQ(stats.log_payloads_accepted, 3U);
    EXPECT_EQ(logs.emitted.size(), 3U);
}

TEST_F(LeafReceiverLogsTest, APayloadOlderThanTheFirstSeenLeavesTheLostCountAtZero)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 9}));
    EXPECT_EQ(Send(*rx, LeafPayload({.seq = 8})).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(rx->Stats().payloads_lost, 0U);
}

TEST_F(LeafReceiverLogsTest, APayloadBelowTheWindowOfItsBootIsStale)
{
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.seq = 1, .boot_id = 7}));
    (void)Send(*rx, LeafPayload({.seq = 100, .boot_id = 7}));
    const auto r = Send(*rx, LeafPayload({.seq = 35, .boot_id = 7}));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(rx->Stats().payloads_stale, 1U);
    EXPECT_EQ(rx->Stats().payloads_lost, 98U) << "it stays lost";
    EXPECT_EQ(rx->Stats().leaf_restarts, 0U);
}

// The leaf came back on new firmware; a payload of the old one still arrives.
// Neither the cached Resource nor any count but payloads_stale may move.
TEST_F(LeafReceiverLogsTest, AStaleOrDuplicatePayloadsResourceChangesNothing)
{
    options.max_leaf_resource_bytes = 80;
    auto rx = Make();
    (void)Send(*rx, LeafPayload({.boot_id = 1}));
    (void)Send(*rx, LeafPayload({.boot_id = 2, .version = "2.0"}));
    const auto current = logs.emitted.back().resource;
    const auto before = rx->Stats();

    for (const Header& h : {Header{.seq = 2, .boot_id = 1, .version = "1.0"},
                            Header{.seq = 1, .boot_id = 2, .version = "1.0"}})
    {
        auto refused = LeafPayload(h);
        refused.resource.push_back({.key = "over", .value = std::string(200, 'x')});
        refused.dropped_resource_attributes = 1;
        refused.dropped_log_attributes = 1;
        EXPECT_EQ(Send(*rx, std::move(refused)).status, mt::IngestStatus::PartiallyAccepted);
    }
    const auto after = rx->Stats();
    EXPECT_EQ(after.payloads_stale, before.payloads_stale + 1);
    EXPECT_EQ(after.payloads_duplicate, before.payloads_duplicate + 1);
    EXPECT_EQ(after.resource_attributes_dropped, before.resource_attributes_dropped);
    EXPECT_EQ(Drops(sink, mt::DropReason::LogAttributeLimit), 0U);
    EXPECT_EQ(after.leaf_restarts, before.leaf_restarts);

    (void)Send(*rx, LeafPayload({.seq = 2, .boot_id = 2, .version = "2.0"}));
    EXPECT_EQ(logs.emitted.back().resource, current) << "still the cached object";
}

TEST_F(LeafReceiverLogsTest, AnAcceptedPayloadsOverBudgetResourceIsCountedAndWarnedOnce)
{
    options.max_leaf_resource_bytes = 80;
    std::vector<std::string> lines;
    mt::SetLogSink([&lines](mt::LogLevel, std::string_view line) { lines.emplace_back(line); });
    auto rx = Make();
    for (const std::int64_t seq : {1, 2})
    {
        auto payload = LeafPayload({.seq = seq});
        payload.resource.push_back({.key = "over", .value = std::string(200, 'x')});
        (void)Send(*rx, std::move(payload));
    }
    mt::ResetLogSink();
    EXPECT_EQ(rx->Stats().resource_attributes_dropped, 1U) << "the second came from the table";
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find("max_leaf_resource_bytes"), std::string::npos);
}

TEST_F(LeafReceiverLogsTest, ADropsOnlyPayloadIsCountedOnceAndExportsNothing)
{
    auto rx = Make();
    auto r = Send(*rx, DropsOnly({.seq = 1, .boot_id = 1}, 3));
    EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.log_records_accepted + r.log_records_dropped, 0U);
    // A duplicate, then a stale one, count no drop again.
    r = Send(*rx, DropsOnly({.seq = 1, .boot_id = 1}, 3));
    EXPECT_EQ(r.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.log_records_dropped, 0U);
    (void)Send(*rx, DropsOnly({.seq = 1, .boot_id = 2}, 4));
    EXPECT_EQ(Send(*rx, DropsOnly({.seq = 2, .boot_id = 1}, 3)).status,
              mt::IngestStatus::PartiallyAccepted);
    const auto stats = rx->Stats();
    EXPECT_EQ(stats.leaf_reported_drops, 7U);
    EXPECT_EQ(stats.log_payloads_accepted, 2U);
    EXPECT_TRUE(logs.emitted.empty());
}

// Truncated bodies are delivered, so they are not among the leaf's drops.
TEST_F(LeafReceiverLogsTest, TruncatedBodiesAreCountedOncePerAcceptedPayload)
{
    auto rx = Make();
    const auto first = LeafPayload({.boot_id = 1, .dropped_logs = 2, .truncated_bodies = 3});
    (void)Send(*rx, first);
    EXPECT_EQ(rx->Stats().leaf_truncated_bodies, 3U);
    EXPECT_EQ(rx->Stats().leaf_reported_drops, 2U);
    // A duplicate, a payload of the boot it left, and a refused one add none.
    (void)Send(*rx, first);
    (void)Send(*rx, LeafPayload({.boot_id = 2, .truncated_bodies = 4}));
    (void)Send(*rx, LeafPayload({.seq = 2, .boot_id = 1, .truncated_bodies = 9}));
    ExpectMalformed(*rx, LeafPayload({.proto = 1, .truncated_bodies = 9}));
    EXPECT_EQ(rx->Stats().leaf_truncated_bodies, 7U);
    // A late one within the window is accepted, and adds its own.
    (void)Send(*rx, LeafPayload({.seq = 3, .boot_id = 2}));
    (void)Send(*rx, LeafPayload({.seq = 2, .boot_id = 2, .truncated_bodies = 1}));
    EXPECT_EQ(rx->Stats().leaf_truncated_bodies, 8U);
}

TEST_F(LeafReceiverLogsTest, NegativeCountsAreIgnoredOnAPayloadWithRecords)
{
    auto rx = Make();
    EXPECT_EQ(Send(*rx, LeafPayload({.dropped_logs = -5, .truncated_bodies = -5})).status,
              mt::IngestStatus::Accepted);
    EXPECT_EQ(rx->Stats().leaf_reported_drops, 0U);
    EXPECT_EQ(rx->Stats().leaf_truncated_bodies, 0U);
}

// The transport id wins; a payload that declares another is counted once,
// whether a leaf or a full node sent it, accepted or not.
TEST_F(LeafReceiverLogsTest, ALogsPayloadDeclaringAnotherIdIsCounted)
{
    auto rx = Make();
    const mt::KeyValue other{.key = "device.id", .value = std::string{"someone else"}};
    auto leaf = LeafPayload({.boot_id = 1});
    leaf.resource.push_back(other);
    (void)Send(*rx, leaf);
    EXPECT_EQ(rx->Stats().leaf_id_conflicts, 1U);
    (void)Send(*rx, std::move(leaf));
    EXPECT_EQ(rx->Stats().payloads_duplicate, 1U);
    EXPECT_EQ(rx->Stats().leaf_id_conflicts, 2U) << "a duplicate is still a sighting";

    auto node = NodePayload("n", {Record("x")});
    node.resource.push_back(other);
    (void)SendAll(*rx, {NodePayload("m", {Record("y")}), node, node}, kArrival, kNode);
    EXPECT_EQ(rx->Stats().leaf_id_conflicts, 3U) << "once per payload";
    (void)Send(*rx, NodePayload("n", {Record("x")}), kArrival, kNode);
    EXPECT_EQ(rx->Stats().leaf_id_conflicts, 3U);
}

TEST_F(LeafReceiverLogsTest, ALogsPayloadsEvictionReachesTheMetricsSink)
{
    options.max_leaves = 1;
    auto rx = Make();
    (void)Send(*rx, LeafPayload({}), kArrival, "a");
    (void)Send(*rx, LeafPayload({}), kArrival, "b");
    ASSERT_EQ(metrics_sink.dropped_leaves.size(), 1U);
    EXPECT_EQ(metrics_sink.dropped_leaves.front().id, "a");
}

// ---------------------------------------------------------------------------
// Real bytes: the decoder and the rules together
// ---------------------------------------------------------------------------

std::vector<std::byte> BytesOf(const mti::EncodedPayload& p)
{
    return {p.Bytes().begin(), p.Bytes().end()};
}

std::vector<std::byte> EncodeLogs(std::vector<mt::KeyValue> resource,
                                  std::vector<mt::LogRecord> records)
{
    mt::wire::OtlpEncoder encoder;
    return BytesOf(encoder.Encode(
        mti::LogBatchHandle{std::move(records),
                            std::make_shared<const mt::Resource>(std::move(resource)),
                            mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}}));
}

std::vector<std::byte> EncodeMetrics(std::vector<mt::KeyValue> resource, mti::MetricData data)
{
    std::vector<mti::MetricRecord> metrics;
    metrics.push_back(
        mti::MetricRecord{.name = "m", .description = "", .unit = "", .data = std::move(data)});
    mt::wire::OtlpEncoder encoder;
    return BytesOf(encoder.Encode(
        mti::MetricBatchHandle{std::move(metrics),
                               std::make_shared<const mt::Resource>(std::move(resource)),
                               mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}}));
}

mt::IngestStatus IngestBytes(mts::SdkLeafReceiver& rx,
                             const std::vector<std::byte>& bytes,
                             std::string_view leaf_id,
                             mt::LeafSignal signal = mt::LeafSignal::Logs)
{
    return rx
        .Ingest(mt::IngestRequest{
            .leaf_id = leaf_id, .payload = bytes, .received_at = Ns(kArrival), .signal = signal})
        .status;
}

// ICP 0050 Decision 5: a full node's requests of the other signals, which
// declare nothing, are told apart by what they decode to.
TEST_F(LeafReceiverLogsTest, AFullNodesRequestOfAnotherSignalIsMalformedAsLogs)
{
    const auto rx = MakeReal();
    const std::vector<mt::KeyValue> resource{{.key = "service.name", .value = std::string{"n"}}};
    const mti::NumberPoint point{.attributes = {},
                                 .start_time = Ns(1),
                                 .time = Ns(2),
                                 .value = std::int64_t{1},
                                 .exemplars = {}};
    const mti::MetricData shapes[] = {
        mti::SumData{.temporality = mti::AggregationTemporality::Delta,
                     .is_monotonic = true,
                     .points = {point}},
        mti::GaugeData{.points = {point}},
        mti::GaugeData{},
    };
    for (const auto& data : shapes)
    {
        const auto bytes = EncodeMetrics(resource, data);
        EXPECT_EQ(IngestBytes(*rx, bytes, kNode), mt::IngestStatus::Malformed) << data.index();
    }
    mti::SpanRecord span;
    span.context.trace_id = mt::TraceId{mt::TraceId::Bytes{1}};
    span.context.span_id = mt::SpanId{mt::SpanId::Bytes{1}};
    span.name = "op";
    span.start_time = Ns(1);
    span.end_time = Ns(2);
    mt::wire::OtlpEncoder encoder;
    const auto trace = BytesOf(encoder.Encode(
        mti::BatchHandle{std::vector<mti::SpanRecord>{span},
                         std::make_shared<const mt::Resource>(resource),
                         mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}}));
    EXPECT_EQ(IngestBytes(*rx, trace, kNode), mt::IngestStatus::Malformed);
    EXPECT_EQ(IngestBytes(*rx, trace, kNode, mt::LeafSignal::Traces), mt::IngestStatus::Accepted);

    const auto own = EncodeLogs(resource, {Record("x")});
    EXPECT_EQ(IngestBytes(*rx, own, kNode, mt::LeafSignal::Traces), mt::IngestStatus::Malformed);
    EXPECT_EQ(IngestBytes(*rx, own, kNode, mt::LeafSignal::Metrics), mt::IngestStatus::Malformed);
    EXPECT_EQ(IngestBytes(*rx, own, kNode), mt::IngestStatus::Accepted);
}

TEST_F(LeafReceiverLogsTest, ALeafsNonStringBodyRefusesTheWholePayload)
{
    const auto rx = MakeReal();
    auto number = Record("");
    number.body = std::int64_t{4};
    auto absent = Record("");
    absent.body = false;  // encoded as no body
    EXPECT_EQ(IngestBytes(*rx, EncodeLogs(Reserved({}), {Record("ok"), number}), kLeaf),
              mt::IngestStatus::Malformed);
    EXPECT_EQ(IngestBytes(*rx, EncodeLogs(Reserved({}), {Record("ok"), absent}), kLeaf),
              mt::IngestStatus::Malformed);
    EXPECT_EQ(IngestBytes(*rx, EncodeLogs(Reserved({}), {Record("ok"), Record("")}), kLeaf),
              mt::IngestStatus::Accepted);
}

// Every IngestRequest::signal against every declared one, on real logs bytes:
// only logs as logs is taken.
TEST_F(LeafReceiverLogsTest, TheThreePartsOfTheEnvelopeMustAgree)
{
    const auto rx = MakeReal();
    for (const auto request :
         {mt::LeafSignal::Traces, mt::LeafSignal::Metrics, mt::LeafSignal::Logs})
    {
        for (const std::int64_t declared : {0, 1, 2, 3})
        {
            const auto bytes = EncodeLogs(Reserved({.signal = declared}), {Record("x")});
            const bool agree = request == mt::LeafSignal::Logs && declared == 2;
            EXPECT_EQ(IngestBytes(*rx, bytes, kLeaf, request),
                      agree ? mt::IngestStatus::Accepted : mt::IngestStatus::Malformed)
                << static_cast<int>(request) << " " << declared;
        }
    }
}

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

TEST_F(LeafReceiverLogsTest, TheLeafsGoldenVectorsAreAcceptedAsTheirOwnSignalOnly)
{
    const auto rx = MakeReal();
    int logs_seen = 0;
    for (const auto& entry : std::filesystem::directory_iterator{MICROTEL_LEAF_VECTORS_DIR})
    {
        const std::string name = entry.path().filename().string();
        if (entry.path().extension() != ".bin")
        {
            continue;
        }
        const auto bytes = ReadVector(entry.path());
        const bool is_logs = name.starts_with("logs_");
        logs_seen += is_logs ? 1 : 0;
        EXPECT_EQ(IngestBytes(*rx, bytes, name + "-l"),
                  is_logs ? mt::IngestStatus::Accepted : mt::IngestStatus::Malformed)
            << name;
        if (is_logs)
        {
            EXPECT_EQ(IngestBytes(*rx, bytes, name + "-t", mt::LeafSignal::Traces),
                      mt::IngestStatus::Malformed)
                << name;
            EXPECT_EQ(IngestBytes(*rx, bytes, name + "-m", mt::LeafSignal::Metrics),
                      mt::IngestStatus::Malformed)
                << name;
        }
    }
    EXPECT_EQ(logs_seen, 7);
    EXPECT_EQ(rx->Stats().leaf_reported_drops, 2U) << "logs_drops_only and logs_reserved";
    EXPECT_EQ(rx->Stats().leaf_truncated_bodies, 5U) << "logs_truncated and logs_reserved";
    const bool correlated = std::ranges::any_of(
        logs.emitted, [](const auto& e) { return e.record.trace_id.IsValid(); });
    EXPECT_TRUE(correlated) << "logs_in_span keeps its ids";
}

// ---------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------

/// Payloads 1 to @p n of one boot, one record each.
std::vector<std::vector<std::byte>> EncodedSequence(std::size_t n)
{
    std::vector<std::vector<std::byte>> payloads;
    payloads.reserve(n);
    for (std::size_t i = 1; i <= n; ++i)
    {
        const auto seq = static_cast<std::int64_t>(i);
        payloads.push_back(EncodeLogs(Reserved({.seq = seq, .boot_id = 1}),
                                      {Record("seq " + std::to_string(seq))}));
    }
    return payloads;
}

/// Hands every payload in, first to last or last to first.
void IngestAll(mts::SdkLeafReceiver& rx,
               const std::vector<std::vector<std::byte>>& payloads,
               bool reversed)
{
    for (std::size_t i = 0; i < payloads.size(); ++i)
    {
        const std::size_t at = reversed ? payloads.size() - 1 - i : i;
        (void)IngestBytes(rx, payloads[at], kLeaf);
    }
}

// The same payloads from several threads, each sending them in its own order:
// every one is accepted exactly once, and none stays lost. Run under TSAN in
// CI.
TEST_F(LeafReceiverLogsTest, ConcurrentPayloadsOfOneLeafAreEachAcceptedOnce)
{
    constexpr std::size_t kPayloads = 40;  // within the reorder window
    constexpr std::size_t kThreads = 4;
    mtm::FakeLogExporter exporter;
    mts::BatchLogRecordProcessor batch{
        &exporter, std::make_shared<const mt::Resource>(), mt::BatchOptions{}, nullptr};
    auto deps = Deps();
    deps.diagnostics = nullptr;
    deps.log_processor = &batch;
    deps.batch_log_processor = &batch;
    mts::SdkLeafReceiver rx{options, std::move(deps)};
    const auto payloads = EncodedSequence(kPayloads);
    // Seq 1 first, so every later gap is counted.
    ASSERT_EQ(IngestBytes(rx, payloads.front(), kLeaf), mt::IngestStatus::Accepted);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&rx, &payloads, t] { IngestAll(rx, payloads, t % 2 == 1); });
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    ASSERT_EQ(batch.Shutdown(5s), mt::Status::Completed);
    const auto bodies = Exported(exporter);
    EXPECT_EQ(bodies.size(), kPayloads);
    EXPECT_EQ((std::set<std::string>{bodies.begin(), bodies.end()}).size(), kPayloads);
    const auto stats = rx.Stats();
    EXPECT_EQ(stats.log_payloads_accepted, kPayloads);
    EXPECT_EQ(stats.payloads_lost, 0U);
    EXPECT_EQ(stats.payloads_duplicate, (kThreads * kPayloads) + 1 - kPayloads);
}

}  // namespace
