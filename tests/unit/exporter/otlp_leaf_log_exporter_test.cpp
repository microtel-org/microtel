// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for OtlpLeafLogExporter (ICP 0056): a concentrator's leaf logs,
// joined into requests. The queue, worker and retry machinery it shares with
// the other exporters is tested through them.

#include "exporter/otlp_leaf_log_exporter.hpp"

#include "microtel/internal/exporter.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_encoder.hpp"
#include "microtel/internal/wire_codec.hpp"
#include "microtel/internal/wire_result.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/status.hpp"

#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_steady_clock.hpp"
#include "fakes/scripted_wire_codec.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtmk = microtel::testing;
namespace mte = microtel::exporter;

namespace
{

constexpr auto kFlushTimeout = std::chrono::milliseconds(500);
constexpr auto kSustainedFlushTimeout = std::chrono::seconds{5};

std::uint64_t DropCount(const mtmk::FakeDiagnosticsSink& sink, mt::DropReason reason)
{
    return sink.drop_counters.at(static_cast<std::size_t>(reason));
}

// Zero-delay retry config: retries happen without sleeping, for fast tests.
mte::RetryPolicyConfig ZeroDelayRetry(std::uint32_t max_attempts)
{
    return mte::RetryPolicyConfig{
        .max_attempts = max_attempts,
        .initial_backoff = std::chrono::milliseconds{0},
        .max_backoff = std::chrono::milliseconds{0},
        .backoff_multiplier = 1.0,
        .jitter_fraction = 0.0,
        .retry_budget = std::chrono::minutes(5),
    };
}

mti::WireResult RetryableFailure()
{
    return mti::WireResult{.success = false, .retryable = true};
}

mti::WireResult NonRetryableFailure()
{
    return mti::WireResult{.success = false, .retryable = false};
}

}  // namespace

// ---------------------------------------------------------------------------
// One drain, joined into requests (ICP 0056), as the metric exporter's
// (ICP 0054). With leaf logs a processor drain is one batch per leaf: sent one
// request each they overrun the transport's request queue.
// ---------------------------------------------------------------------------

namespace
{

/// A batch of @p records records in the scope @p name, of a Resource of its own.
mti::LogBatchHandle NamedBatch(const std::string& name, std::size_t records = 1)
{
    return mti::LogBatchHandle{std::vector<mt::LogRecord>(records),
                               std::make_shared<mt::Resource>(),
                               mti::InstrumentationScope{.name = name, .version = "1"}};
}

/// Encodes a batch as its scope's name followed by ';', so a joined request
/// reads as the names of its batches, in order. The calls numbered in
/// `empty_calls` (from 1) return an empty payload, as an encoder that could
/// not allocate its arena does.
class NameEncoder final : public mti::ILogEncoder
{
public:
    std::set<std::size_t> empty_calls;

    [[nodiscard]] mti::EncodedPayload Encode(const mti::LogBatchHandle& batch) override
    {
        if (empty_calls.contains(++m_calls))
        {
            return {};
        }
        const std::string text = batch.Scope().name + ";";
        auto bytes = std::make_unique<std::byte[]>(text.size());
        std::memcpy(bytes.get(), text.data(), text.size());
        return mti::EncodedPayload{std::move(bytes), text.size()};
    }

private:
    std::size_t m_calls = 0;
};

using mtmk::ScriptedWireCodec;
using Names = std::vector<std::string>;

/// Hold the worker in a first request ("first;"), queue @p names behind it,
/// then let it go: they are drained together.
void QueueBehindAHeldRequest(mte::OtlpLeafLogExporter& exporter,
                             ScriptedWireCodec& codec,
                             const Names& names,
                             std::size_t records = 1)
{
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));
    for (const auto& name : names)
    {
        ASSERT_EQ(exporter.Export(NamedBatch(name, records)), mti::ExportResult::Success);
    }
    codec.Release();
}

}  // namespace

TEST(OtlpLeafLogExporterTest, OneDrainOfManyResourcesIsOneRequestInQueueOrder)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 4;
    cfg.max_request_bytes = 8;  // both caps met exactly, neither passed
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "a", "c"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;a;c;"}));
    EXPECT_EQ(sink.batches_sent, 5U) << "counted once per batch, as before joining";
}

TEST(OtlpLeafLogExporterTest, ADrainOverTheRecordCapIsSeveralRequestsOneAfterAnother)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 4;
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg};
    // One stream's batches, spread over the requests, keep their order.
    QueueBehindAHeldRequest(exporter, codec, {"s1", "s2", "s3", "s4", "s5"}, 2);
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "s1;s2;", "s3;s4;", "s5;"}));
    EXPECT_EQ(codec.MaxInFlight(), 1U) << "never two requests at once";
}

TEST(OtlpLeafLogExporterTest, ADrainOverTheByteCapIsSeveralRequests)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_request_bytes = 6;  // "aa;bb;" fits, a third does not
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg};
    QueueBehindAHeldRequest(exporter, codec, {"aa", "bb", "cc"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "aa;bb;", "cc;"}));
}

TEST(OtlpLeafLogExporterTest, ABatchOverEitherCapGoesAloneAndWhole)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 4;
    cfg.max_request_bytes = 6;
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));
    ASSERT_EQ(exporter.Export(NamedBatch("a")), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("over-the-bytes")), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("b")), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("n", 5)), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("c")), mti::ExportResult::Success);
    codec.Release();
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;", "over-the-bytes;", "b;", "n;", "c;"}));
}

// A retried request is resolved before the next is sent, so the order on the
// wire stays the queue's; and it is retried whole, counted once per batch.
TEST(OtlpLeafLogExporterTest, ARetriedRequestIsResolvedWholeBeforeTheNextIsSent)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 2;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "a;b;", "c;"}));
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryableFailureRecovered), 2U);
    EXPECT_EQ(sink.batches_sent, 4U);
    EXPECT_EQ(sink.batches_failed, 0U);
}

// A request that fails for good is not sent again later, and the requests
// behind it, one stream's, still go in order.
TEST(OtlpLeafLogExporterTest, AJoinedRequestWhoseRetriesRunOutLeavesTheRestInOrder)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, RetryableFailure(), RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 2;
    cfg.retry_policy = ZeroDelayRetry(2);
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"s1", "s2", "s3", "s4", "s5"});
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "s1;s2;", "s1;s2;", "s3;s4;", "s5;"}));
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 2U)
        << "counted once per batch";
    EXPECT_EQ(sink.batches_sent, 4U);
    EXPECT_EQ(sink.batches_failed, 2U);
}

TEST(OtlpLeafLogExporterTest, AJoinedRequestRefusedIsNotRetriedAndTheRestOfTheDrainGoes)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, NonRetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 2;
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "c;"}));
    EXPECT_EQ(DropCount(sink, mt::DropReason::NonRetryableFailure), 2U);
    EXPECT_EQ(sink.batches_sent, 2U);
    EXPECT_EQ(sink.batches_failed, 2U);
}

// ---------------------------------------------------------------------------
// An encode that failed (an empty payload). Joined, the batch would vanish
// from the request and still be counted as delivered with it.
// ---------------------------------------------------------------------------

TEST(OtlpLeafLogExporterTest, ABatchThatEncodedToNothingIsNotJoined)
{
    NameEncoder encoder;
    encoder.empty_calls = {3};  // "first", "a", then "b"
    ScriptedWireCodec codec;
    codec.hold_first = true;
    // As ExportTransportCodec answers an empty payload: retryable.
    codec.script = {
        mti::WireResult{.success = true}, mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c", "d"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;", "", "b;", "c;d;"}))
        << "alone, then re-encoded by its retry, in order";
    EXPECT_EQ(sink.batches_sent, 5U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryableFailureRecovered), 1U);
}

TEST(OtlpLeafLogExporterTest, ARetryThatLosesABatchToTheEncoderIsNotSentWithoutIt)
{
    NameEncoder encoder;
    encoder.empty_calls = {5};  // "first", "a", "b", then the retry's "a", "b"
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "a;b;"})) << "never \"a;\" alone";
    EXPECT_EQ(sink.batches_sent, 3U);
}

// ---------------------------------------------------------------------------
// The drain's deadline and Shutdown
// ---------------------------------------------------------------------------

namespace
{

/// A collector that is down until @p outage of fake time has passed, then
/// accepts. Every attempt made while it is down moves the clock on by
/// `kAttemptTakes`, and really takes longer than `kShortDeadline`, so requests
/// that shared a drain's deadline would run out of it.
class OutageCodec final : public mti::IWireCodec
{
public:
    static constexpr auto kAttemptTakes = std::chrono::seconds(2);
    static constexpr auto kShortDeadline = std::chrono::milliseconds(1);

    OutageCodec(mtmk::FakeSteadyClock& clock, std::chrono::seconds outage)
        : m_clock(&clock), m_up_at(clock.Now() + outage)
    {
    }

    // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
    [[nodiscard]] mti::WireResult Send(mti::EncodedPayload&& /*payload*/,
                                       std::chrono::milliseconds /*deadline*/) override
    {
        if (m_clock->Now() >= m_up_at)
        {
            return mti::WireResult{.success = true};
        }
        m_clock->Advance(kAttemptTakes);
        std::this_thread::sleep_for(2 * kShortDeadline);
        return RetryableFailure();
    }

private:
    mtmk::FakeSteadyClock* m_clock;
    mti::TimePointSteady m_up_at;
};

/// Full batches lost of 100 queued, one request each, when the collector
/// comes back after @p outage. Five attempts of 2 s are 10 s a request.
std::uint64_t BatchesLostToAnOutageOf(std::chrono::seconds outage)
{
    constexpr std::size_t kBatches = 100;
    NameEncoder encoder;
    mtmk::FakeSteadyClock clock;
    OutageCodec codec{clock, outage};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.export_deadline = OutageCodec::kShortDeadline;
    cfg.retry_policy = ZeroDelayRetry(5);
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink, &clock};
    for (std::size_t i = 0; i < kBatches; ++i)
    {
        EXPECT_EQ(exporter.Export(NamedBatch("s", mte::kDefaultMaxRecordsPerRequest)),
                  mti::ExportResult::Success);
    }
    (void)exporter.ForceFlush(std::chrono::seconds(30));
    EXPECT_EQ(sink.batches_sent + sink.batches_failed, kBatches);
    return sink.batches_failed;
}

}  // namespace

// Every request has its own deadline and retries, so an outage costs only the
// requests whose retries it outlasted, not the backlog behind them (ICP 0056).
TEST(OtlpLeafLogExporterTest, AnOutageCostsOnlyTheRequestsWhoseRetriesItOutlasted)
{
    EXPECT_EQ(BatchesLostToAnOutageOf(std::chrono::seconds(20)), 2U);
    EXPECT_EQ(BatchesLostToAnOutageOf(std::chrono::seconds(30)), 3U);
    EXPECT_EQ(BatchesLostToAnOutageOf(std::chrono::seconds(100)), 10U);
}

// A retry that got through after more than one export_deadline does not cost
// the rest of the drain.
TEST(OtlpLeafLogExporterTest, ARequestDeliveredLateStillLetsTheRestOfTheDrainGo)
{
    constexpr auto kDeadline = std::chrono::milliseconds(200);
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.slow_send = 2;  // "a", attempt 0
    codec.slow_for = kDeadline + std::chrono::milliseconds(150);
    codec.script = {mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    cfg.export_deadline = kDeadline;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
    EXPECT_EQ(exporter.ForceFlush(std::chrono::seconds(10)), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;", "a;", "b;", "c;"}));
    EXPECT_EQ(sink.batches_sent, 4U);
    EXPECT_EQ(sink.batches_failed, 0U);
}

// Shutdown against a never-answering collector, with many leaves queued: the
// request in flight is cancelled (the application transport's hook) and no
// further request of the drain is sent, so Shutdown keeps to its timeout.
TEST(OtlpLeafLogExporterTest, ShutdownAgainstABlackholedCollectorKeepsToItsTimeout)
{
    constexpr auto kTimeout = std::chrono::milliseconds(300);
    constexpr std::size_t kLeaves = 1000;
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.blackhole = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    cfg.export_deadline = std::chrono::seconds(5);
    cfg.retry_policy = ZeroDelayRetry(1);
    cfg.on_shutdown_timeout = [&codec] { codec.Cancel(); };
    {
        mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
        for (std::size_t i = 0; i < kLeaves; ++i)
        {
            (void)exporter.Export(NamedBatch("leaf" + std::to_string(i)));
        }
        ASSERT_TRUE(codec.WaitForSends(1));
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(exporter.Shutdown(kTimeout), mt::Status::TimedOut);
        EXPECT_LT(std::chrono::steady_clock::now() - start,
                  kTimeout + std::chrono::milliseconds(500));
    }  // Join the late worker before reading its final accounting.
    EXPECT_EQ(codec.Sent().size(), 1U) << "nothing sent after the shutdown timeout";
    EXPECT_EQ(sink.batches_failed, kLeaves) << "and every batch accounted for";
}

// The same with no hook to cancel the request in flight (HTTP, gRPC): it ends
// as the collector answers, and the rest of the drain is not sent.
TEST(OtlpLeafLogExporterTest, ShutdownMidDrainSendsNoFurtherRequestOfIt)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.hold_send = 2;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    {
        mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
        QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
        ASSERT_TRUE(codec.WaitForSends(2));
        auto shutdown =
            std::async(std::launch::async,
                       [&exporter] { return exporter.Shutdown(std::chrono::milliseconds(50)); });
        const auto result = shutdown.wait_for(std::chrono::seconds(1));
        codec.ReleaseHeld();
        EXPECT_EQ(result, std::future_status::ready);
        EXPECT_EQ(shutdown.get(), mt::Status::TimedOut);
    }  // The remaining two batches are accounted for after the timeout.
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;"}));
    EXPECT_EQ(sink.batches_sent, 2U);
    EXPECT_EQ(sink.batches_failed, 2U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 2U);
}

// A collector that hangs, no hook to cancel (HTTP, gRPC), and a full queue:
// both waits end by their own timeouts, and once Shutdown's has, the request in
// flight is the last one sent.
TEST(OtlpLeafLogExporterTest, AHangingCollectorAndAFullQueueHoldNeitherForceFlushNorShutdown)
{
    constexpr std::size_t kQueued = 1000;
    constexpr auto kTimeout = std::chrono::milliseconds(50);
    constexpr auto kBound = kTimeout + std::chrono::milliseconds(500);
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.blackhole = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    cfg.max_queued_records = kQueued;
    cfg.export_deadline = std::chrono::seconds(2);
    {
        mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
        ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
        ASSERT_TRUE(codec.WaitForSends(1));
        for (std::size_t i = 0; i < kQueued; ++i)
        {
            ASSERT_EQ(exporter.Export(NamedBatch("leaf")), mti::ExportResult::Success);
        }
        ASSERT_EQ(exporter.Export(NamedBatch("over")), mti::ExportResult::Dropped);

        const auto flush_start = std::chrono::steady_clock::now();
        EXPECT_EQ(exporter.ForceFlush(kTimeout), mt::Status::TimedOut);
        EXPECT_LT(std::chrono::steady_clock::now() - flush_start, kBound);

        const auto shutdown_start = std::chrono::steady_clock::now();
        EXPECT_EQ(exporter.Shutdown(kTimeout), mt::Status::TimedOut);
        EXPECT_LT(std::chrono::steady_clock::now() - shutdown_start, kBound);
    }  // Join the late worker before reading its final accounting.
    EXPECT_EQ(codec.Sent().size(), 1U) << "nothing sent after the shutdown timeout";
    EXPECT_EQ(sink.batches_failed, kQueued + 1);
}

// The same with a collector that refuses at once: Shutdown ends the backoff,
// an hour long here so that nothing else can, each queued request gets its one attempt, and every
// batch is counted.
TEST(OtlpLeafLogExporterTest, ShutdownWithAFullQueueAndAnUnreachableCollectorIsBounded)
{
    constexpr std::size_t kQueued = 1000;
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.fallback = RetryableFailure();
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(5);
    cfg.retry_policy.initial_backoff = std::chrono::hours(1);
    cfg.retry_policy.max_backoff = std::chrono::hours(1);
    cfg.retry_policy.retry_budget = std::chrono::hours(24);
    cfg.max_records_per_request = 1;
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));
    for (std::size_t i = 0; i < kQueued; ++i)
    {
        ASSERT_EQ(exporter.Export(NamedBatch("leaf")), mti::ExportResult::Success);
    }
    EXPECT_EQ(exporter.Shutdown(std::chrono::minutes(1)), mt::Status::Failed);
    EXPECT_EQ(codec.Sent().size(), kQueued + 1) << "one attempt each, no retry";
    EXPECT_EQ(sink.batches_failed, kQueued + 1);
}

// ---------------------------------------------------------------------------
// The queue's record budget (as #345 for spans)
// ---------------------------------------------------------------------------

TEST(OtlpLeafLogExporterTest, TheQueueIsBoundedInRecordsAndLaterBatchesAreDroppedInRecords)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_queued_records = 10;
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1)) << "drained, so its record no longer counts";

    EXPECT_EQ(exporter.Export(NamedBatch("a", 4)), mti::ExportResult::Success);
    EXPECT_EQ(exporter.Export(NamedBatch("b", 6)), mti::ExportResult::Success) << "the cap itself";
    EXPECT_EQ(exporter.Export(NamedBatch("c", 1)), mti::ExportResult::Dropped);
    EXPECT_EQ(exporter.Export(NamedBatch("d", 3)), mti::ExportResult::Dropped);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 4U);

    codec.Release();
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(exporter.Export(NamedBatch("e", 10)), mti::ExportResult::Success)
        << "a drain frees the whole budget";
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "e;"}));
}

// SetBatchOptions can raise the processor's batches past the budget, which is
// fixed at build time: they must not all be refused.
TEST(OtlpLeafLogExporterTest, ABatchLargerThanTheBudgetIsAcceptedIntoAnEmptyQueue)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporterConfig cfg;
    cfg.max_queued_records = 10;
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, cfg, &sink};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));

    EXPECT_EQ(exporter.Export(NamedBatch("huge", 11)), mti::ExportResult::Success);
    EXPECT_EQ(exporter.Export(NamedBatch("a", 1)), mti::ExportResult::Dropped);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    codec.Release();
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
}

// The case leaf logs bring: one processor drain of 512 records from 512
// leaves, handed over while a request is in flight. The former bound of 256
// batches dropped half of it.
TEST(OtlpLeafLogExporterTest, ADrainOf512SingleRecordBatchesIsQueuedWholeAndSentAsOneRequest)
{
    constexpr std::size_t kLeaves = 512;
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLeafLogExporter exporter{&encoder, &codec, {}, &sink};
    Names names;
    std::string joined;
    for (std::size_t i = 0; i < kLeaves; ++i)
    {
        names.push_back("leaf" + std::to_string(i));
        joined += names.back() + ";";
    }
    QueueBehindAHeldRequest(exporter, codec, names);
    ASSERT_EQ(exporter.ForceFlush(kSustainedFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 0U);
    EXPECT_EQ(sink.batches_sent, kLeaves + 1);
    EXPECT_EQ(codec.Sent(), (Names{"first;", joined}));
}

TEST(OtlpLeafLogExporterTest, TheRecordBudgetIs256FullBatchesAndSaturates)
{
    EXPECT_EQ(mte::QueuedRecordBudget(512), 131072U);
    EXPECT_EQ(mte::QueuedRecordBudget(1), 256U);
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    EXPECT_EQ(mte::QueuedRecordBudget(kMax), kMax);
}
