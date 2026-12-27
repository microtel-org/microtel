// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The leaf logs pipeline in a Provider (docs/leaf-metrics-logs-design.md §4.1;
// ICP 0050, ICP 0056): logs payloads are taken when a leaf receiver and a log
// exporter are both configured and are Disabled otherwise, share the
// Provider's log queue, and leave through the leaf log exporter. Real upb
// decoders and encoder; what a built Provider sends goes to a fake application
// transport and is decoded back.

#include "microtel/attribute.hpp"
#include "microtel/export_transport.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/exporter.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/internal/sampler.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/logger.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sampler.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "fakes/fake_export_transport.hpp"
#include "fakes/fake_log_exporter.hpp"
#include "mocks/mock_exporter.hpp"
#include "mocks/mock_metric_exporter.hpp"
#include "mocks/mock_span_processor.hpp"
#include "mocks/mock_transport.hpp"
#include "sdk/diagnostics_counters.hpp"
#include "sdk/sdk_provider.hpp"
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
#include <memory>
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
constexpr std::size_t kCap = 4096;

// ---------------------------------------------------------------------------
// Payloads
// ---------------------------------------------------------------------------

/// A leaf's payload number @p seq: one record per body.
std::vector<std::byte> LeafPayload(std::int64_t seq, const std::vector<std::string>& bodies)
{
    std::vector<mt::LogRecord> records;
    records.reserve(bodies.size());
    for (const auto& body : bodies)
    {
        mt::LogRecord record;
        record.severity_number = mt::SeverityNumber::Info;
        record.body = body;
        records.push_back(std::move(record));
    }
    const std::vector<mt::KeyValue> resource{
        {.key = "microtel.leaf.proto", .value = std::int64_t{2}},
        {.key = "microtel.leaf.signal", .value = std::int64_t{2}},
        {.key = "microtel.leaf.time_mode", .value = std::int64_t{0}},
        {.key = "microtel.leaf.seq", .value = seq},
        {.key = "microtel.leaf.boot_id", .value = std::int64_t{7}}};
    mt::wire::OtlpEncoder encoder;
    const auto payload = encoder.Encode(
        mti::LogBatchHandle{std::move(records),
                            std::make_shared<const mt::Resource>(resource),
                            mti::InstrumentationScope{.name = "leaf-lib", .version = "1"}});
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

mt::IngestResult Ingest(mt::LeafReceiver& rx,
                        std::string_view id,
                        const std::vector<std::byte>& payload,
                        mt::LeafSignal signal = mt::LeafSignal::Logs)
{
    return rx.Ingest(mt::IngestRequest{
        .leaf_id = id, .payload = payload, .received_at = std::nullopt, .signal = signal});
}

/// "node" is trusted as a full node.
mt::LeafReceiverOptions Options()
{
    mt::LeafReceiverOptions options;
    options.leaves = {
        {"node", mt::LeafConfig{.time_mode = mt::LeafTimeMode::Unix, .resource = {}}}};
    return options;
}

// ---------------------------------------------------------------------------
// A built concentrator, and what it sent
// ---------------------------------------------------------------------------

struct Built
{
    mtm::FakeExportTransport* transport = nullptr;  // owned by the provider
    std::shared_ptr<mt::Provider> provider;
    std::shared_ptr<mt::LeafReceiver> receiver;

    [[nodiscard]] std::uint64_t Drops(mt::DropReason reason) const
    {
        return provider->GetExporterHealth().drop_counters.at(static_cast<std::size_t>(reason));
    }
};

/// @p signals of `ExportTransportOptions`; only a flush drains the queues.
/// @param profile one per live Provider.
Built Build(mt::ExportTransportOptions signals,
            mt::LeafReceiverOptions options = Options(),
            std::string profile = "edge")
{
    auto owned = std::make_unique<mtm::FakeExportTransport>();
    Built built{.transport = owned.get(), .provider = nullptr, .receiver = nullptr};
    mt::BatchOptions batch;
    batch.schedule_delay = std::chrono::hours{1};
    auto result = mt::SdkBuilder()
                      .WithProfileName(std::move(profile))
                      .WithServiceName("concentrator")
                      .WithExportTransport(std::move(owned), signals)
                      .WithBatch(batch)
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

constexpr mt::ExportTransportOptions kLogsOn{
    .traces = true, .metrics = false, .logs = true, .max_request_bytes = kCap};

/// One logs request, decoded.
struct SentLogs
{
    std::size_t bytes = 0;
    std::size_t batches = 0;           ///< its ResourceLogs
    bool own = false;                  ///< holds a record of the Provider's own
    std::vector<std::string> records;  ///< "<device.id>/<scope>=<body>"
};

std::string TextOf(const std::vector<mt::KeyValue>& attrs, std::string_view key)
{
    const auto it = std::ranges::find(attrs, key, &mt::KeyValue::key);
    return it == attrs.end() ? std::string{"none"} : std::get<std::string>(it->value);
}

SentLogs DecodeLogs(const std::vector<std::byte>& request)
{
    const auto decoded = mt::wire::OtlpLogsDecoder{}.Decode(
        request,
        mti::LogsDecodeLimits{
            .max_records = 100000, .max_depth = 16, .max_arena_bytes = std::size_t{1} << 26U});
    SentLogs sent{.bytes = request.size(), .batches = 0, .own = false, .records = {}};
    EXPECT_TRUE(decoded.has_value());
    if (!decoded.has_value())
    {
        return sent;
    }
    sent.batches = decoded->size();
    for (const auto& rl : *decoded)
    {
        sent.own = sent.own || TextOf(rl.resource, "service.name") == "concentrator";
        const auto& scope = rl.scopes.at(0);
        const std::string prefix = TextOf(rl.resource, "device.id") + "/" + scope.scope.name + "=";
        for (const auto& record : scope.records)
        {
            sent.records.push_back(prefix + std::get<std::string>(record.body));
        }
    }
    return sent;
}

std::vector<SentLogs> LogsSent(const mtm::FakeExportTransport& transport)
{
    std::vector<SentLogs> logs;
    for (const auto& request : transport.Sent())
    {
        if (request.signal == mt::ExportSignal::Logs)
        {
            logs.push_back(DecodeLogs(request.bytes));
        }
    }
    return logs;
}

/// Every record of @p sent, sorted; only the leaves' or only the Provider's.
std::vector<std::string> Records(const std::vector<SentLogs>& sent, bool own)
{
    std::vector<std::string> records;
    for (const auto& request : sent)
    {
        if (request.own == own)
        {
            records.insert(records.end(), request.records.begin(), request.records.end());
        }
    }
    std::ranges::sort(records);
    return records;
}

// ---------------------------------------------------------------------------
// When there is a pipeline
// ---------------------------------------------------------------------------

TEST(LeafLogsPipelineTest, OnlyAllocateALogsDecoderWithALogExporter)
{
    mts::SdkProviderArgs traces{};
    traces.EnableLeafReceiver({});
    EXPECT_EQ(traces.leaf_logs_decoder, nullptr);

    mts::SdkProviderArgs both{};
    both.log_exporter = std::make_unique<mtm::FakeLogExporter>();
    both.EnableLeafReceiver({});
    EXPECT_NE(both.leaf_logs_decoder, nullptr);
}

TEST(LeafLogsPipelineTest, ABuiltProviderTakesLogsWithLogsOnAndRefusesThemOff)
{
    {
        const Built on = Build(kLogsOn);
        ASSERT_NE(on.provider, nullptr);
        const auto r = Ingest(*on.receiver, "a", LeafPayload(1, {"x", "y"}));
        EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
        EXPECT_EQ(r.log_records_accepted, 2U);
        EXPECT_EQ(on.provider->ForceFlush(kTimeout), mt::Status::Completed);
        EXPECT_EQ(Records(LogsSent(*on.transport), false),
                  (std::vector<std::string>{"a/leaf-lib=x", "a/leaf-lib=y"}))
            << "with no logger in the process";
    }
    const Built off = Build({.traces = true, .metrics = false, .logs = false});
    ASSERT_NE(off.provider, nullptr);
    EXPECT_EQ(Ingest(*off.receiver, "a", LeafPayload(1, {"x"})).status, mt::IngestStatus::Disabled);
    EXPECT_EQ(off.receiver->Stats().payloads_rejected, 0U);
}

// ---------------------------------------------------------------------------
// Joined requests (ICP 0056)
// ---------------------------------------------------------------------------

constexpr std::size_t kLeaves = 200;

/// Two records from each of `kLeaves` leaves, "<id>" each, and one from each of
/// three of the Provider's own scopes; flushed.
/// @return what the leaves sent, as `Records` lists it.
std::vector<std::string> SendAFleet(const Built& built)
{
    std::vector<std::string> expected;
    for (const char* const scope : {"l1", "l2", "l3"})
    {
        mt::LogRecord record;
        record.body = std::string{"own"};
        built.provider->GetLogger(scope)->Emit(std::move(record));
    }
    for (std::size_t i = 0; i < kLeaves; ++i)
    {
        const std::string id = "leaf" + std::to_string(i);
        EXPECT_EQ(Ingest(*built.receiver, id, LeafPayload(1, {id + "a", id + "b"})).status,
                  mt::IngestStatus::Accepted);
        for (const char* const suffix : {"a", "b"})
        {
            std::string record = id;
            record.append("/leaf-lib=").append(id).append(suffix);
            expected.push_back(std::move(record));
        }
    }
    EXPECT_EQ(built.provider->ForceFlush(kTimeout), mt::Status::Completed);
    std::ranges::sort(expected);
    return expected;
}

TEST(LeafLogsPipelineTest, AFleetsLogsAreJoinedUnderTheByteCapAndTheProvidersOwnAreNot)
{
    const Built built = Build(kLogsOn);
    ASSERT_NE(built.provider, nullptr);
    const auto expected = SendAFleet(built);
    const auto sent = LogsSent(*built.transport);

    EXPECT_EQ(Records(sent, false), expected) << "each once, under its leaf's own Resource";
    EXPECT_EQ(Records(sent, true),
              (std::vector<std::string>{"none/l1=own", "none/l2=own", "none/l3=own"}));
    std::size_t own_requests = 0;
    std::size_t leaf_requests = 0;
    for (const auto& request : sent)
    {
        ++(request.own ? own_requests : leaf_requests);
        EXPECT_LE(request.bytes, kCap);
        EXPECT_TRUE(!request.own || request.batches == 1U) << "one of its own batches each";
    }
    EXPECT_EQ(own_requests, 3U);
    // At least what the cap makes of them; the worker may wake part-way.
    EXPECT_GT(leaf_requests, 1U);
    EXPECT_LT(leaf_requests, kLeaves / 4);
    EXPECT_EQ(built.Drops(mt::DropReason::QueueFull), 0U);
}

// The cap stops joining; it splits nothing. One leaf's records of one drain
// are one batch, sent whole.
TEST(LeafLogsPipelineTest, OneLeafsBatchOverTheByteCapIsSentWholeAndAlone)
{
    const Built built = Build(kLogsOn);
    ASSERT_NE(built.provider, nullptr);
    constexpr std::size_t kRecords = 30;
    const std::vector<std::string> bodies(kRecords, std::string(100, 'x'));
    ASSERT_EQ(Ingest(*built.receiver, "small1", LeafPayload(1, {"s"})).status,
              mt::IngestStatus::Accepted);
    // Two payloads, each under the cap.
    for (const std::int64_t seq : {1, 2})
    {
        const auto payload = LeafPayload(seq, bodies);
        ASSERT_LT(payload.size(), kCap);
        ASSERT_EQ(Ingest(*built.receiver, "big", payload).status, mt::IngestStatus::Accepted);
    }
    ASSERT_EQ(Ingest(*built.receiver, "small2", LeafPayload(1, {"s"})).status,
              mt::IngestStatus::Accepted);
    ASSERT_EQ(built.provider->ForceFlush(kTimeout), mt::Status::Completed);

    const auto sent = LogsSent(*built.transport);
    const auto over = std::ranges::find_if(sent, [](const SentLogs& s) { return s.bytes > kCap; });
    ASSERT_NE(over, sent.end());
    EXPECT_EQ(over->batches, 1U);
    EXPECT_EQ(over->records.size(), 2 * kRecords);
    EXPECT_EQ(std::ranges::count_if(sent, [](const SentLogs& s) { return s.bytes > kCap; }), 1);
    EXPECT_EQ(Records(sent, false).size(), (2 * kRecords) + 2);
}

/// Hands every joined leaf request of @p edge to @p next as "node", and
/// flushes it.
void Forward(const Built& edge, const Built& next)
{
    for (const auto& request : edge.transport->Sent())
    {
        if (request.signal == mt::ExportSignal::Logs && !DecodeLogs(request.bytes).own)
        {
            const auto r = Ingest(*next.receiver, "node", request.bytes);
            EXPECT_EQ(r.status, mt::IngestStatus::Accepted);
        }
    }
    EXPECT_EQ(next.provider->ForceFlush(kTimeout), mt::Status::Completed);
}

// A concentrator that forwards over an ExportTransport is a full node to the
// next one. With no leaf_id_attribute there, the leaves keep their ids; with
// the default, the sender's is written over all of them (design §4.1).
TEST(LeafLogsPipelineTest, AChainedConcentratorsLeavesArriveAndCanKeepTheirIds)
{
    const Built edge = Build(kLogsOn);
    ASSERT_NE(edge.provider, nullptr);
    const auto expected = SendAFleet(edge);

    auto options = Options();
    options.leaf_id_attribute = "";
    const Built keeps = Build(kLogsOn, std::move(options), "keeps");
    ASSERT_NE(keeps.provider, nullptr);
    Forward(edge, keeps);
    EXPECT_EQ(Records(LogsSent(*keeps.transport), false), expected);
    EXPECT_EQ(keeps.receiver->Stats().leaf_id_conflicts, 0U);

    const Built restamps = Build(kLogsOn, Options(), "restamps");
    ASSERT_NE(restamps.provider, nullptr);
    Forward(edge, restamps);
    const auto restamped = Records(LogsSent(*restamps.transport), false);
    EXPECT_EQ(restamped.size(), expected.size());
    EXPECT_TRUE(std::ranges::all_of(restamped,
                                    [](const std::string& r) { return r.starts_with("node/"); }));
    EXPECT_GT(restamps.receiver->Stats().leaf_id_conflicts, 0U);
}

// ---------------------------------------------------------------------------
// The shared queue
// ---------------------------------------------------------------------------

/// Holds its worker inside the first Export, so the queue fills. Test-local.
class HeldExporter final : public mtm::FakeLogExporter
{
public:
    /// Outlives the exporter, which the provider owns.
    struct Gate
    {
        std::atomic<bool> release{false};
        std::atomic<bool> entered{false};
        std::vector<std::string> bodies;  ///< read once the provider is gone
    };

    explicit HeldExporter(std::shared_ptr<Gate> gate) noexcept : m_gate(std::move(gate)) {}

    mti::ExportResult Export(mti::LogBatchHandle&& batch) noexcept override
    {
        m_gate->entered = true;
        m_gate->entered.notify_all();
        m_gate->release.wait(false);
        for (const auto& record : batch.Records())
        {
            m_gate->bodies.push_back(std::get<std::string>(record.body));
        }
        return FakeLogExporter::Export(std::move(batch));
    }

private:
    std::shared_ptr<Gate> m_gate;
};

mts::SdkProviderArgs DirectArgs(std::unique_ptr<mti::ILogExporter> exporter)
{
    return mts::SdkProviderArgs{
        .diagnostics = std::make_unique<mts::DiagnosticsCounters>(),
        .transport = std::make_unique<mtm::MockTransport>(),
        .exporter = std::make_unique<mtm::MockExporter>(),
        .processor = std::make_unique<mtm::MockSpanProcessor>(),
        .resource = std::make_shared<const mt::Resource>(),
        .sampler = mt::MakeAlwaysOnSampler(),
        .log_exporter = std::move(exporter),
        .leaf_receiver = Options(),
        .leaf_decoder = std::make_unique<mt::wire::OtlpTraceDecoder>(),
        .leaf_logs_decoder = std::make_unique<mt::wire::OtlpLogsDecoder>(),
    };
}

struct PartWay
{
    mt::IngestResult result;
    std::uint64_t queue_full = 0;
    std::vector<std::string> exported;
};

/// The Provider's own three records fill the worker's hands; a leaf's payload
/// of four then meets an empty queue of three.
PartWay FillPartWay(mt::DropPolicy policy)
{
    const auto gate = std::make_shared<HeldExporter::Gate>();
    auto args = DirectArgs(std::make_unique<HeldExporter>(gate));
    args.log_batch_opts = mt::BatchOptions{.max_queue_size = 3,
                                           .max_export_batch_size = 3,
                                           .schedule_delay = std::chrono::hours{1},
                                           .drop_policy = policy};
    auto provider = std::make_unique<mts::SdkProvider>(std::move(args));
    const auto logger = provider->GetLogger("own");
    for (int i = 0; i < 3; ++i)
    {
        mt::LogRecord record;
        record.body = std::string{"own"};
        logger->Emit(std::move(record));
    }
    gate->entered.wait(false);
    PartWay out;
    out.result = Ingest(*provider->GetLeafReceiver(), "a", LeafPayload(1, {"a", "b", "c", "d"}));
    out.queue_full = provider->GetExporterHealth().drop_counters.at(
        static_cast<std::size_t>(mt::DropReason::QueueFull));
    gate->release = true;
    gate->release.notify_all();
    EXPECT_EQ(provider->Shutdown(kTimeout), mt::Status::Completed);
    provider.reset();
    out.exported = gate->bodies;
    return out;
}

TEST(LeafLogsPipelineTest, LeafLogsShareTheProvidersQueueAndDropNewestRefusesTheRest)
{
    const auto r = FillPartWay(mt::DropPolicy::DropNewest);
    EXPECT_EQ(r.result.status, mt::IngestStatus::PartiallyAccepted);
    EXPECT_EQ(r.result.log_records_accepted, 3U);
    EXPECT_EQ(r.result.log_records_dropped, 1U);
    EXPECT_EQ(r.queue_full, 1U);
    EXPECT_EQ(r.exported, (std::vector<std::string>{"own", "own", "own", "a", "b", "c"}));
}

TEST(LeafLogsPipelineTest, UnderDropOldestTheNewestLeafRecordsAreKept)
{
    const auto r = FillPartWay(mt::DropPolicy::DropOldest);
    EXPECT_EQ(r.result.status, mt::IngestStatus::Accepted);
    EXPECT_EQ(r.queue_full, 1U);
    EXPECT_EQ(r.exported, (std::vector<std::string>{"own", "own", "own", "b", "c", "d"}));
}

// The early-built processor is the one SetBatchOptions retunes, before any
// GetLogger: with a batch size of 1, one record leaves with no flush.
TEST(LeafLogsPipelineTest, SetBatchOptionsBeforeAnyLoggerRetunesTheProcessor)
{
    const Built built = Build(kLogsOn);
    ASSERT_NE(built.provider, nullptr);
    mt::BatchOptions one;
    one.schedule_delay = std::chrono::hours{1};
    one.max_export_batch_size = 1;
    ASSERT_EQ(built.provider->SetBatchOptions(one), mt::Status::Completed);
    ASSERT_EQ(Ingest(*built.receiver, "a", LeafPayload(1, {"x"})).status,
              mt::IngestStatus::Accepted);
    EXPECT_TRUE(built.transport->WaitForSends(mt::ExportSignal::Logs, 1, kTimeout));
}

// ---------------------------------------------------------------------------
// Shutdown and lifetime
// ---------------------------------------------------------------------------

TEST(LeafLogsPipelineTest, ShutdownExportsWhatWasAcceptedAndRefusesTheRest)
{
    const Built built = Build(kLogsOn);
    ASSERT_NE(built.provider, nullptr);
    ASSERT_EQ(Ingest(*built.receiver, "a", LeafPayload(1, {"x"})).status,
              mt::IngestStatus::Accepted);
    EXPECT_EQ(built.provider->Shutdown(kTimeout), mt::Status::Completed);
    EXPECT_EQ(Records(LogsSent(*built.transport), false),
              (std::vector<std::string>{"a/leaf-lib=x"}));
    EXPECT_EQ(Ingest(*built.receiver, "a", LeafPayload(2, {"y"})).status,
              mt::IngestStatus::ShutDown);
    EXPECT_EQ(built.receiver->Stats().payloads_post_shutdown, 1U);
}

/// Ingest one payload as @p signal, over and over, until it is refused.
void IngestUntilShutDown(mt::LeafReceiver& receiver, mt::LeafSignal signal)
{
    const auto payload = LeafPayload(1, {"x"});
    const std::string id = "leaf" + std::to_string(static_cast<int>(signal));
    auto status = mt::IngestStatus::Accepted;
    while (status != mt::IngestStatus::ShutDown)
    {
        status = Ingest(receiver, id, payload, signal).status;
    }
}

// Every signal on, and a caller of each still inside Ingest while the Provider
// goes: what the receiver borrows must live as long as it does. Run under ASAN
// and TSAN in CI.
TEST(LeafLogsPipelineTest, TheReceiverMayOutliveItsProviderWithEverySignalOn)
{
    Built built = Build({.traces = true, .metrics = true, .logs = true, .max_request_bytes = kCap});
    ASSERT_NE(built.provider, nullptr);
    const auto receiver = built.receiver;
    std::atomic<int> refused{0};
    std::vector<std::thread> threads;
    for (const auto signal :
         {mt::LeafSignal::Traces, mt::LeafSignal::Metrics, mt::LeafSignal::Logs})
    {
        threads.emplace_back(
            [&receiver, &refused, signal]
            {
                IngestUntilShutDown(*receiver, signal);
                ++refused;
            });
    }
    built.provider.reset();
    for (auto& thread : threads)
    {
        thread.join();
    }
    EXPECT_EQ(refused.load(), 3);
    EXPECT_GE(receiver->Stats().payloads_post_shutdown, 3U);
}

// ---------------------------------------------------------------------------
// Concurrency (TSAN)
// ---------------------------------------------------------------------------

constexpr std::int64_t kPayloads = 300;

/// Ingest `kPayloads` one-record payloads of leaf @p id.
void IngestMany(const Built& built, const std::string& id, std::atomic<std::uint64_t>& accepted)
{
    for (std::int64_t seq = 1; seq <= kPayloads; ++seq)
    {
        accepted += Ingest(*built.receiver, id, LeafPayload(seq, {std::to_string(seq)}))
                        .log_records_accepted;
    }
}

/// Emit from ever-new loggers until @p stop.
void EmitUntil(const Built& built, const std::atomic<bool>& stop)
{
    for (int i = 0; !stop.load(); ++i)
    {
        mt::LogRecord record;
        record.body = std::string{"own"};
        built.provider->GetLogger("own" + std::to_string(i % 8))->Emit(std::move(record));
        std::this_thread::yield();
    }
}

void FlushUntil(const Built& built, const std::atomic<bool>& stop)
{
    while (!stop.load())
    {
        (void)built.provider->ForceFlush(kTimeout);
    }
}

// Ingest from two leaves, new loggers, flushes, and a Shutdown part-way:
// every record Ingest called accepted is exported, once.
TEST(LeafLogsPipelineTest, IngestRacesGetLoggerForceFlushAndShutdown)
{
    const Built built = Build(kLogsOn);
    ASSERT_NE(built.provider, nullptr);
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    threads.emplace_back([&] { IngestMany(built, "a", accepted); });
    threads.emplace_back([&] { IngestMany(built, "b", accepted); });
    threads.emplace_back([&] { EmitUntil(built, stop); });
    threads.emplace_back([&] { FlushUntil(built, stop); });
    while (accepted.load() < static_cast<std::uint64_t>(kPayloads))
    {
        std::this_thread::yield();
    }
    EXPECT_EQ(built.provider->Shutdown(kTimeout), mt::Status::Completed);
    stop = true;
    for (auto& thread : threads)
    {
        thread.join();
    }
    // Every body with its leaf's id is one record, so a repeat would show.
    auto exported = Records(LogsSent(*built.transport), false);
    EXPECT_EQ(exported.size(), accepted.load());
    const auto repeats = std::ranges::unique(exported);
    EXPECT_TRUE(repeats.empty());
    EXPECT_EQ(built.Drops(mt::DropReason::QueueFull), 0U);
}

}  // namespace
