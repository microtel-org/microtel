// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for BatchSpanProcessor: queue, drop policy, ForceFlush,
// Shutdown, and worker-thread batching.

#include "sdk/batch_span_processor.hpp"

#include "microtel/context.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/batch_group_exporter.hpp"
#include "microtel/internal/exporter.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/span.hpp"
#include "microtel/status.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_blocking_exporter.hpp"
#include "fakes/fake_counting_exporter.hpp"
#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_exporter.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtfk = microtel::testing;

namespace
{

// Minimal concrete Span for testing OnStart (which is a no-op and ignores all args).
struct NullSpan final : mt::Span
{
    [[nodiscard]] mt::SpanContext GetContext() const noexcept override
    {
        return {};
    }
    [[nodiscard]] bool IsSampled() const noexcept override
    {
        return false;
    }
    void SetAttribute(std::string_view /*key*/, mt::AttributeValue /*value*/) noexcept override {}
    void AddEvent(std::string_view /*name*/,
                  mt::AttributeSpan /*attrs*/,
                  std::chrono::system_clock::time_point /*ts*/) noexcept override
    {
    }
    void AddLink(const mt::SpanContext& /*ctx*/, mt::AttributeSpan /*attrs*/) noexcept override {}
    void SetStatus(mt::StatusCode /*code*/, std::string_view /*desc*/) noexcept override {}
    void UpdateName(std::string_view /*name*/) noexcept override {}
    void End(std::chrono::system_clock::time_point /*end_time*/) noexcept override {}
};

}  // namespace

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static mti::SpanRecord MakeRecord(const std::string& name)
{
    mti::SpanRecord r;
    r.name = name;
    r.start_time = std::chrono::system_clock::now();
    return r;
}

static std::unique_ptr<mt::sdk::BatchSpanProcessor> MakeBsp(
    mtfk::FakeExporter& exp,
    mt::BatchOptions opts = mt::BatchOptions{},
    mtfk::FakeDiagnosticsSink* sink = nullptr,
    std::uint32_t max_record_bytes = mt::MemoryLimitOptions{}.max_record_bytes,
    std::uint64_t max_total_queue_bytes = mt::MemoryLimitOptions{}.max_total_queue_bytes)
{
    auto resource = std::make_shared<const mt::Resource>();
    return std::make_unique<mt::sdk::BatchSpanProcessor>(
        &exp, std::move(resource), opts, max_record_bytes, max_total_queue_bytes, sink);
}

static std::uint64_t DropCount(const mtfk::FakeDiagnosticsSink& sink, mt::DropReason reason)
{
    return sink.drop_counters.at(static_cast<std::size_t>(reason));
}

// Ends one span on @p bsp as the tracer named @p scope_name would have.
static void EndSpan(mt::sdk::BatchSpanProcessor& bsp,
                    const std::string& name,
                    const std::string& scope_name = "test",
                    const std::string& scope_version = "")
{
    bsp.OnEnd(MakeRecord(name),
              mti::InstrumentationScope{.name = scope_name, .version = scope_version});
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, Create_DoesNotCrash)
{
    mtfk::FakeExporter exp;
    const auto bsp = MakeBsp(exp);
    EXPECT_NE(bsp, nullptr);
}

TEST(BatchSpanProcessorTest, Shutdown_ReturnsCompleted)
{
    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp);
    const mt::Status s = bsp->Shutdown(std::chrono::milliseconds(500));
    EXPECT_EQ(s, mt::Status::Completed);
}

TEST(BatchSpanProcessorTest, Shutdown_Twice_ReturnsAlreadyShutDown)
{
    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp);
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
    const mt::Status s = bsp->Shutdown(std::chrono::milliseconds(500));
    EXPECT_EQ(s, mt::Status::AlreadyShutDown);
}

// The Shutdown timeout a stalled worker must not overrun, and how long the
// test waits for Shutdown to return before calling it blocked.
constexpr auto kStallTimeout = std::chrono::milliseconds(50);
constexpr auto kReturnBound = std::chrono::seconds(5);

// A worker stalled inside the exporter must not make Shutdown wait past its
// timeout, nor report Completed: the timeout bounds how long the caller waits,
// and the status tells it the worker did not finish. Shutdown runs on another
// thread so that, if it does block, the test fails instead of hanging.
TEST(BatchSpanProcessorTest, Shutdown_WorkerStalledInExport_ReturnsTimedOutWithinTimeout)
{
    mtfk::FakeBlockingExporter exp;
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 1;  // one span drains at once
    auto bsp = std::make_unique<mt::sdk::BatchSpanProcessor>(
        &exp, std::make_shared<const mt::Resource>(), opts);
    EndSpan(*bsp, "stalled");
    ASSERT_TRUE(exp.gate.WaitEntered(kReturnBound));

    auto shutdown = std::async(std::launch::async, [&bsp] { return bsp->Shutdown(kStallTimeout); });
    const bool returned = shutdown.wait_for(kReturnBound) == std::future_status::ready;
    exp.gate.Release();

    EXPECT_TRUE(returned) << "Shutdown(50ms) was still blocked after 5s";
    EXPECT_EQ(shutdown.get(), mt::Status::TimedOut);
    // The worker is released and exits; the join Shutdown skipped happens here.
    bsp->JoinWorker();
}

// A zero timeout is a budget already spent (ICP 0041 hands each stage 0 ms
// once the provider's deadline has passed). The worker only exits after
// Shutdown signals it, so in no time at all it cannot have been seen to
// finish: Shutdown(0) is always TimedOut, never a race the worker sometimes
// wins. SdkProviderTest.TracerOutlivesProvider_AfterTimedOutShutdown_WorkerIsJoined
// relies on it. Repeated, because the race it rules out is a narrow one.
TEST(BatchSpanProcessorTest, Shutdown_ZeroTimeout_IsAlwaysTimedOut)
{
    constexpr int kRounds = 200;
    int completed = 0;
    for (int i = 0; i < kRounds; ++i)
    {
        mtfk::FakeExporter exp;
        auto bsp = MakeBsp(exp);
        if (bsp->Shutdown(std::chrono::milliseconds{0}) != mt::Status::TimedOut)
        {
            ++completed;
        }
    }
    EXPECT_EQ(completed, 0) << "Shutdown(0ms) reported the worker finished";
}

// A caller's "wait forever" (issue #572). The wait used to add the timeout to
// "now", which overflowed and wrapped into the past, so Shutdown gave up at
// once on a worker still exporting. Released after kStallTimeout: a Shutdown
// that has not returned by then is waiting, as asked.
TEST(BatchSpanProcessorTest, Shutdown_UnboundedTimeout_WaitsForTheWorker)
{
    mtfk::FakeBlockingExporter exp;
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 1;
    auto bsp = std::make_unique<mt::sdk::BatchSpanProcessor>(
        &exp, std::make_shared<const mt::Resource>(), opts);
    EndSpan(*bsp, "stalled");
    ASSERT_TRUE(exp.gate.WaitEntered(kReturnBound));

    auto shutdown = std::async(std::launch::async,
                               [&bsp] { return bsp->Shutdown(std::chrono::milliseconds::max()); });
    const bool waited = shutdown.wait_for(kStallTimeout) == std::future_status::timeout;
    exp.gate.Release();

    EXPECT_TRUE(waited) << "Shutdown(milliseconds::max()) returned while the worker was exporting";
    EXPECT_EQ(shutdown.get(), mt::Status::Completed);
    bsp->JoinWorker();
}

TEST(BatchSpanProcessorTest, ForceFlush_UnboundedTimeout_WaitsForTheFlush)
{
    mtfk::FakeBlockingExporter exp;
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 1;
    auto bsp = std::make_unique<mt::sdk::BatchSpanProcessor>(
        &exp, std::make_shared<const mt::Resource>(), opts);
    EndSpan(*bsp, "stalled");
    ASSERT_TRUE(exp.gate.WaitEntered(kReturnBound));

    auto flush = std::async(std::launch::async,
                            [&bsp] { return bsp->ForceFlush(std::chrono::milliseconds::max()); });
    const bool waited = flush.wait_for(kStallTimeout) == std::future_status::timeout;
    exp.gate.Release();

    EXPECT_TRUE(waited)
        << "ForceFlush(milliseconds::max()) returned while the worker was exporting";
    EXPECT_EQ(flush.get(), mt::Status::Completed);
    (void)bsp->Shutdown(kReturnBound);
}

TEST(BatchSpanProcessorTest, OnStart_IsNoOp)
{
    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp);
    // OnStart is a no-op; just must not crash.
    NullSpan span;
    const mt::Context ctx;
    EXPECT_NO_THROW(bsp->OnStart(span, ctx));
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

// ---------------------------------------------------------------------------
// ForceFlush
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, ForceFlush_Empty_ReturnsCompleted)
{
    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp);
    const mt::Status s = bsp->ForceFlush(std::chrono::milliseconds(500));
    EXPECT_EQ(s, mt::Status::Completed);
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, ForceFlush_ExportsQueuedRecords)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);  // prevent timer-triggered export
    opts.max_export_batch_size = 512;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    EndSpan(*bsp, "span1");
    EndSpan(*bsp, "span2");

    const mt::Status s = bsp->ForceFlush(std::chrono::milliseconds(2000));
    EXPECT_EQ(s, mt::Status::Completed);

    std::size_t total = 0;
    for (const auto& batch : exp.received_batches)
    {
        total += batch.Spans().size();
    }
    EXPECT_EQ(total, 2U);

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, ForceFlush_AfterShutdown_ReturnsAlreadyShutDown)
{
    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp);
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
    const mt::Status s = bsp->ForceFlush(std::chrono::milliseconds(500));
    EXPECT_EQ(s, mt::Status::AlreadyShutDown);
}

// ---------------------------------------------------------------------------
// Batching
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, Shutdown_ExportsAllPendingRecords)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 512;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    constexpr int kN = 5;
    for (int i = 0; i < kN; ++i)
    {
        EndSpan(*bsp, "s" + std::to_string(i));
    }

    (void)bsp->Shutdown(std::chrono::milliseconds(2000));

    std::size_t total = 0;
    for (const auto& batch : exp.received_batches)
    {
        total += batch.Spans().size();
    }
    EXPECT_EQ(total, static_cast<std::size_t>(kN));
}

TEST(BatchSpanProcessorTest, BatchSize_TriggersMidSchedule)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);  // never fires by timer
    opts.max_export_batch_size = 3;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    // Enqueue 3 — should trigger an automatic export.
    EndSpan(*bsp, "a");
    EndSpan(*bsp, "b");
    EndSpan(*bsp, "c");

    const mt::Status flush = bsp->ForceFlush(std::chrono::milliseconds(2000));
    EXPECT_EQ(flush, mt::Status::Completed);
    EXPECT_FALSE(exp.received_batches.empty());
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

// ---------------------------------------------------------------------------
// Drop policy — DropNewest
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, DropNewest_DropsIncoming_WhenQueueFull)
{
    mt::BatchOptions opts;
    opts.max_queue_size = 2;
    opts.max_export_batch_size = 512;
    opts.schedule_delay = std::chrono::hours(1);
    opts.drop_policy = mt::DropPolicy::DropNewest;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    EndSpan(*bsp, "keep1");
    EndSpan(*bsp, "keep2");
    EndSpan(*bsp, "dropped");  // dropped

    (void)bsp->Shutdown(std::chrono::milliseconds(2000));

    std::size_t total = 0;
    for (const auto& batch : exp.received_batches)
    {
        total += batch.Spans().size();
    }
    EXPECT_EQ(total, 2U);
}

// ---------------------------------------------------------------------------
// Drop accounting — issue #169. The queue enforced its capacity but nothing
// counted the loss, so GetExporterHealth() could not tell "queue full" from
// "endpoint rejecting us". OnEnd runs on the calling thread here, which is
// this test's thread, so the non-atomic FakeDiagnosticsSink is safe to read.
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, Diagnostics_DropNewest_CountsQueueFull)
{
    mt::BatchOptions opts;
    opts.max_queue_size = 2;
    opts.max_export_batch_size = 512;
    opts.schedule_delay = std::chrono::hours(1);
    opts.drop_policy = mt::DropPolicy::DropNewest;

    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp, opts, &sink);

    EndSpan(*bsp, "keep1");
    EndSpan(*bsp, "keep2");
    EndSpan(*bsp, "dropped");

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::PostShutdown), 0U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

TEST(BatchSpanProcessorTest, Diagnostics_DropOldest_CountsQueueFull)
{
    mt::BatchOptions opts;
    opts.max_queue_size = 2;
    opts.max_export_batch_size = 512;
    opts.schedule_delay = std::chrono::hours(1);
    opts.drop_policy = mt::DropPolicy::DropOldest;

    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp, opts, &sink);

    EndSpan(*bsp, "evicted");
    EndSpan(*bsp, "keep1");
    EndSpan(*bsp, "new3");

    // Evicting the oldest loses exactly one span, the same as refusing the
    // newest — the policy picks which span, not how many.
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

TEST(BatchSpanProcessorTest, Diagnostics_OnEndAfterShutdown_CountsPostShutdown)
{
    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp, mt::BatchOptions{}, &sink);

    ASSERT_EQ(bsp->Shutdown(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EndSpan(*bsp, "too-late");

    EXPECT_EQ(DropCount(sink, mt::DropReason::PostShutdown), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 0U);
}

TEST(BatchSpanProcessorTest, Diagnostics_NullSink_IsNotDereferenced)
{
    mt::BatchOptions opts;
    opts.max_queue_size = 1;
    opts.schedule_delay = std::chrono::hours(1);

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);  // no sink

    EndSpan(*bsp, "a");
    EndSpan(*bsp, "dropped");
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
    EndSpan(*bsp, "after-shutdown");
}

// ---------------------------------------------------------------------------
// Record-size limit — memory-model.md §6, issue #181. `max_record_bytes` was declared
// in `MemoryLimitOptions` and enforced nowhere, and `record_too_large` was one
// of the six counters error-model.md §3 marked *(not yet produced)* for want of
// a detection point. `OnEnd` is that point: the record is measured before it is
// queued, so an oversized one never occupies the queue at all.
//
// The boundary tests take the estimate from `EstimateRecordBytes` itself rather
// than from a hard-coded size — the formula's constants are documented but not
// a contract, and a test that duplicated them would break on every tweak while
// asserting nothing about the limit.
// ---------------------------------------------------------------------------

namespace
{

/// A record with one attribute big enough to dominate the estimate.
mti::SpanRecord MakeFatRecord(const std::string& name)
{
    constexpr std::size_t kAttrValueBytes = 4096;
    auto record = MakeRecord(name);
    record.attributes.push_back(
        mt::KeyValue{.key = "payload", .value = std::string(kAttrValueBytes, 'x')});
    return record;
}

std::size_t TotalExported(const mtfk::FakeExporter& exp)
{
    std::size_t total = 0;
    for (const auto& batch : exp.received_batches)
    {
        total += batch.Spans().size();
    }
    return total;
}

}  // namespace

TEST(BatchSpanProcessorTest, EstimateRecordBytes_GrowsWithEveryOwnedBuffer)
{
    const auto bare = MakeRecord("span");
    const std::size_t bare_bytes = mt::sdk::EstimateRecordBytes(bare);
    EXPECT_GT(bare_bytes, std::string{"span"}.size()) << "fixed overhead is part of the estimate";

    auto with_attr = bare;
    with_attr.attributes.push_back(mt::KeyValue{.key = "k", .value = std::string(100, 'v')});
    const std::size_t attr_bytes = mt::sdk::EstimateRecordBytes(with_attr);
    EXPECT_GE(attr_bytes, bare_bytes + 101U);

    auto with_event = with_attr;
    with_event.events.push_back(
        mti::SpanEvent{.name = std::string(50, 'e'),
                       .timestamp = {},
                       .attributes = {mt::KeyValue{.key = "ek", .value = std::string(60, 'w')}}});
    const std::size_t event_bytes = mt::sdk::EstimateRecordBytes(with_event);
    EXPECT_GE(event_bytes, attr_bytes + 112U);

    auto with_link = with_event;
    with_link.links.push_back(
        mti::SpanLink{.linked_context = {},
                      .attributes = {mt::KeyValue{.key = "lk", .value = std::string(30, 'z')}}});
    EXPECT_GE(mt::sdk::EstimateRecordBytes(with_link), event_bytes + 32U);
}

// Every `AttributeValue` alternative has its own arm in the estimate, and an
// arm that reported nothing would let an unbounded array through the limit.
// Asserted as a growth relative to the same record without the attribute, so
// the test states the contribution of each type without duplicating the
// per-type constants.
TEST(BatchSpanProcessorTest, EstimateRecordBytes_CountsEveryAttributeValueKind)
{
    const auto bare = MakeRecord("span");
    const std::size_t bare_bytes = mt::sdk::EstimateRecordBytes(bare);

    const auto growth = [&bare, bare_bytes](mt::AttributeValue value)
    {
        auto record = bare;
        record.attributes.push_back(mt::KeyValue{.key = "k", .value = std::move(value)});
        return mt::sdk::EstimateRecordBytes(record) - bare_bytes;
    };

    constexpr std::size_t kKeyBytes = 1;  // "k"
    constexpr std::size_t kElements = 4;

    // Scalars cost a fixed width; the key is charged on top of it in each case.
    const std::size_t scalar = growth(true);
    EXPECT_GT(scalar, kKeyBytes);
    EXPECT_EQ(growth(std::int64_t{42}), scalar);
    EXPECT_EQ(growth(2.5), scalar);

    // Strings and arrays cost what they hold.
    EXPECT_EQ(growth(std::string(64, 's')), kKeyBytes + 64U);
    EXPECT_EQ(growth(std::vector<std::string>{std::string(10, 'a'), std::string(20, 'b')}),
              kKeyBytes + 30U);
    EXPECT_EQ(growth(std::vector<bool>(kElements, true)), kKeyBytes + kElements);
    EXPECT_EQ(growth(std::vector<std::int64_t>(kElements, 7)),
              kKeyBytes + (kElements * sizeof(std::int64_t)));
    EXPECT_EQ(growth(std::vector<double>(kElements, 1.5)),
              kKeyBytes + (kElements * sizeof(double)));
}

TEST(BatchSpanProcessorTest, RecordOverMaxRecordBytes_IsDroppedAndCounted)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);

    auto record = MakeFatRecord("too-big");
    const std::size_t estimate = mt::sdk::EstimateRecordBytes(record);
    ASSERT_GT(estimate, 1U);

    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp, opts, &sink, static_cast<std::uint32_t>(estimate - 1));

    bsp->OnEnd(std::move(record), mti::InstrumentationScope{.name = "test", .version = ""});

    EXPECT_EQ(DropCount(sink, mt::DropReason::RecordTooLarge), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 0U);

    // Dropped *before* the queue, not after: the flush has nothing to export.
    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(TotalExported(exp), 0U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

TEST(BatchSpanProcessorTest, RecordAtMaxRecordBytes_IsQueued)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);

    auto record = MakeFatRecord("exactly-at-the-limit");
    const std::size_t estimate = mt::sdk::EstimateRecordBytes(record);

    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp, opts, &sink, static_cast<std::uint32_t>(estimate));

    bsp->OnEnd(std::move(record), mti::InstrumentationScope{.name = "test", .version = ""});

    EXPECT_EQ(DropCount(sink, mt::DropReason::RecordTooLarge), 0U)
        << "the limit is a ceiling the record may reach, not one it may only approach";
    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(TotalExported(exp), 1U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

TEST(BatchSpanProcessorTest, RecordTooLarge_WithoutSink_IsStillDropped)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);

    auto record = MakeFatRecord("no-sink");
    const std::size_t estimate = mt::sdk::EstimateRecordBytes(record);

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts, nullptr, static_cast<std::uint32_t>(estimate - 1));

    bsp->OnEnd(std::move(record), mti::InstrumentationScope{.name = "test", .version = ""});

    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(TotalExported(exp), 0U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

// ---------------------------------------------------------------------------
// Aggregate queue-byte budget — memory-model.md §6, part of issue #181.
// `max_total_queue_bytes` was declared in `MemoryLimitOptions` and enforced
// nowhere, so `max_queue_size` bounded the queue in *records* only: 2048 fat
// records still fit whatever their size. `OnEnd` is the detection point, next
// to the per-record cap that already runs there.
//
// Overflow counts as `queue_full`, not a new `DropReason` — adding one is an
// ICP (interfaces.md §3.5), and `queue_full` is accurate: the queue is full,
// by the budget that filled first.
//
// Sizes come from `EstimateRecordBytes` rather than hard-coded numbers, for
// the same reason the `max_record_bytes` tests above do it. Equal-length names
// keep every fat record the same size.
// ---------------------------------------------------------------------------

namespace
{

/// Byte estimate of one `MakeFatRecord`; every 3-character name costs the same.
std::uint64_t FatRecordBytes()
{
    return static_cast<std::uint64_t>(mt::sdk::EstimateRecordBytes(MakeFatRecord("aaa")));
}

/// Queue options with the *count* cap far out of the way, so only the byte
/// budget can refuse a record.
mt::BatchOptions ByteBudgetOptions(mt::DropPolicy policy)
{
    mt::BatchOptions opts;
    opts.max_queue_size = 512;
    opts.max_export_batch_size = 512;
    opts.schedule_delay = std::chrono::hours(1);
    opts.drop_policy = policy;
    return opts;
}

void EndFatSpan(mt::sdk::BatchSpanProcessor& bsp, const std::string& name)
{
    bsp.OnEnd(MakeFatRecord(name), mti::InstrumentationScope{.name = "test", .version = ""});
}

/// Names of every span the exporter received, in arrival order.
std::vector<std::string> ExportedNames(const mtfk::FakeExporter& exp)
{
    std::vector<std::string> names;
    for (const auto& batch : exp.received_batches)
    {
        for (const auto& span : batch.Spans())
        {
            names.push_back(span.name);
        }
    }
    return names;
}

}  // namespace

TEST(BatchSpanProcessorTest, TotalQueueBytes_OverBudget_DropNewestCountsQueueFull)
{
    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp,
                       ByteBudgetOptions(mt::DropPolicy::DropNewest),
                       &sink,
                       mt::MemoryLimitOptions{}.max_record_bytes,
                       2U * FatRecordBytes());

    EndFatSpan(*bsp, "aaa");
    EndFatSpan(*bsp, "bbb");
    EndFatSpan(*bsp, "ccc");  // a third would put the queue over budget

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RecordTooLarge), 0U)
        << "no single record is over max_record_bytes — the aggregate is what overflowed";

    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(TotalExported(exp), 2U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

TEST(BatchSpanProcessorTest, TotalQueueBytes_OverBudget_DropOldestEvictsUntilItFits)
{
    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp,
                       ByteBudgetOptions(mt::DropPolicy::DropOldest),
                       &sink,
                       mt::MemoryLimitOptions{}.max_record_bytes,
                       2U * FatRecordBytes());

    EndFatSpan(*bsp, "aaa");  // evicted to make room for "ccc"
    EndFatSpan(*bsp, "bbb");
    EndFatSpan(*bsp, "ccc");

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);

    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(ExportedNames(exp), (std::vector<std::string>{"bbb", "ccc"}));
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

TEST(BatchSpanProcessorTest, TotalQueueBytes_ReleasedOnDrain_AdmitsLaterRecords)
{
    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp,
                       ByteBudgetOptions(mt::DropPolicy::DropNewest),
                       &sink,
                       mt::MemoryLimitOptions{}.max_record_bytes,
                       FatRecordBytes());  // room for exactly one at a time

    EndFatSpan(*bsp, "aaa");
    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);

    // The budget is what the queue *holds*, not what it has ever held: a drain
    // gives the bytes back. A counter that only ever grew would wedge the queue
    // shut after the first budget's worth of spans.
    EndFatSpan(*bsp, "bbb");
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 0U);

    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(ExportedNames(exp), (std::vector<std::string>{"aaa", "bbb"}));
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

TEST(BatchSpanProcessorTest, TotalQueueBytes_RecordLargerThanWholeBudget_IsRefused)
{
    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    // Admissible per-record, inadmissible in aggregate: nothing the processor
    // can evict makes room, and an evict-until-it-fits loop must stop rather
    // than spin on an empty queue.
    auto bsp = MakeBsp(exp,
                       ByteBudgetOptions(mt::DropPolicy::DropOldest),
                       &sink,
                       mt::MemoryLimitOptions{}.max_record_bytes,
                       FatRecordBytes() - 1U);

    EndFatSpan(*bsp, "aaa");

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(TotalExported(exp), 0U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

// A zero-capacity queue with `DropOldest` reached the eviction branch with
// nothing queued. `config::Validate` does not reject `max_queue_size = 0` — it
// only requires `max_export_batch_size <= max_queue_size`, which 0 <= 0
// satisfies — so the configuration is reachable, and `pop_front()` on an empty
// `std::deque` is undefined. The same `m_queue.empty()` guard the byte cap
// needs covers it: the record is refused, and nothing is evicted.
TEST(BatchSpanProcessorTest, ZeroCapacityQueue_DropOldest_RefusesWithoutEvicting)
{
    mt::BatchOptions opts;
    opts.max_queue_size = 0;
    opts.max_export_batch_size = 0;
    opts.schedule_delay = std::chrono::hours(1);
    opts.drop_policy = mt::DropPolicy::DropOldest;

    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto bsp = MakeBsp(exp, opts, &sink);

    EndSpan(*bsp, "nowhere-to-go");

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    EXPECT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    EXPECT_EQ(TotalExported(exp), 0U);
    (void)bsp->Shutdown(std::chrono::milliseconds(2000));
}

// ---------------------------------------------------------------------------
// Drop policy — DropOldest
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, DropOldest_EvictsOldest_WhenQueueFull)
{
    mt::BatchOptions opts;
    opts.max_queue_size = 2;
    opts.max_export_batch_size = 512;
    opts.schedule_delay = std::chrono::hours(1);
    opts.drop_policy = mt::DropPolicy::DropOldest;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    EndSpan(*bsp, "evicted");  // evicted when "new3" arrives
    EndSpan(*bsp, "keep1");
    EndSpan(*bsp, "new3");  // evicts "evicted"

    (void)bsp->Shutdown(std::chrono::milliseconds(2000));

    std::size_t total = 0;
    for (const auto& batch : exp.received_batches)
    {
        total += batch.Spans().size();
    }
    EXPECT_EQ(total, 2U);
}

// ---------------------------------------------------------------------------
// Per-scope grouping (issue #167 / ICP 0023)
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, Drain_GroupsSpansByScope)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 512;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    // Interleaved on purpose: grouping must survive a span of another scope
    // arriving between two spans of the first.
    EndSpan(*bsp, "a1", "scope.a", "1.0");
    EndSpan(*bsp, "b1", "scope.b", "2.0");
    EndSpan(*bsp, "a2", "scope.a", "1.0");

    ASSERT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);

    ASSERT_EQ(exp.received_batches.size(), std::size_t{2});

    // First-seen order: scope.a was queued first, so its batch goes out first.
    EXPECT_EQ(exp.received_batches[0].Scope().name, "scope.a");
    EXPECT_EQ(exp.received_batches[0].Scope().version, "1.0");
    ASSERT_EQ(exp.received_batches[0].Spans().size(), std::size_t{2});
    EXPECT_EQ(exp.received_batches[0].Spans()[0].name, "a1");
    EXPECT_EQ(exp.received_batches[0].Spans()[1].name, "a2");

    EXPECT_EQ(exp.received_batches[1].Scope().name, "scope.b");
    EXPECT_EQ(exp.received_batches[1].Scope().version, "2.0");
    ASSERT_EQ(exp.received_batches[1].Spans().size(), std::size_t{1});
    EXPECT_EQ(exp.received_batches[1].Spans()[0].name, "b1");

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, Drain_SeparatesScopesDifferingOnlyInVersion)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 512;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    EndSpan(*bsp, "old", "scope.a", "1.0");
    EndSpan(*bsp, "new", "scope.a", "2.0");

    ASSERT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);

    ASSERT_EQ(exp.received_batches.size(), std::size_t{2});
    EXPECT_EQ(exp.received_batches[0].Scope().version, "1.0");
    EXPECT_EQ(exp.received_batches[1].Scope().version, "2.0");

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

// ---------------------------------------------------------------------------
// Per-record Resource (docs/leaf-concentrator-design.md §3.6)
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, Drain_GroupsByResourceAndScope_NullMeansTheProcessorsResource)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);

    mtfk::FakeExporter exp;
    const auto own = std::make_shared<const mt::Resource>(
        std::vector<mt::KeyValue>{{.key = "service.name", .value = std::string{"gateway"}}});
    const auto leaf_a = std::make_shared<const mt::Resource>(
        std::vector<mt::KeyValue>{{.key = "device.id", .value = std::string{"a"}}});
    const auto leaf_b = std::make_shared<const mt::Resource>(
        std::vector<mt::KeyValue>{{.key = "device.id", .value = std::string{"b"}}});
    mt::sdk::BatchSpanProcessor bsp{&exp,
                                    own,
                                    opts,
                                    mt::MemoryLimitOptions{}.max_record_bytes,
                                    mt::MemoryLimitOptions{}.max_total_queue_bytes,
                                    nullptr};
    const mti::InstrumentationScope scope{.name = "s", .version = "1"};
    const auto end_with =
        [&bsp, &scope](const std::string& name, std::shared_ptr<const mt::Resource> resource)
    {
        auto record = MakeRecord(name);
        record.resource = std::move(resource);
        bsp.OnEnd(std::move(record), scope);
    };

    end_with("in-process-1", nullptr);
    end_with("a1", leaf_a);
    end_with("b1", leaf_b);
    end_with("a2", leaf_a);
    end_with("in-process-2", nullptr);

    ASSERT_EQ(bsp.ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);

    // One BatchHandle per (Resource, scope), in first-seen order; a null
    // resource is grouped with, and exported as, the processor's own.
    ASSERT_EQ(exp.received_batches.size(), std::size_t{3});
    EXPECT_EQ(&exp.received_batches[0].ResourceRef(), own.get());
    ASSERT_EQ(exp.received_batches[0].Spans().size(), std::size_t{2});
    EXPECT_EQ(exp.received_batches[0].Spans()[1].name, "in-process-2");
    EXPECT_EQ(&exp.received_batches[1].ResourceRef(), leaf_a.get());
    ASSERT_EQ(exp.received_batches[1].Spans().size(), std::size_t{2});
    EXPECT_EQ(exp.received_batches[1].Spans()[1].name, "a2");
    EXPECT_EQ(&exp.received_batches[2].ResourceRef(), leaf_b.get());

    (void)bsp.Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, Drain_SameResourceDifferentScopes_AreSeparateHandles)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);
    const auto leaf = std::make_shared<const mt::Resource>();
    for (const char* scope_name : {"x", "y"})
    {
        auto record = MakeRecord(scope_name);
        record.resource = leaf;
        bsp->OnEnd(std::move(record), mti::InstrumentationScope{.name = scope_name, .version = ""});
    }

    ASSERT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    ASSERT_EQ(exp.received_batches.size(), std::size_t{2});
    EXPECT_EQ(&exp.received_batches[0].ResourceRef(), leaf.get());
    EXPECT_EQ(&exp.received_batches[1].ResourceRef(), leaf.get());

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, Drain_ManyGroupsKeepFirstSeenOrderAndEveryRecord)
{
    // A concentrator's drain: more (Resource, scope) groups than a scan
    // handles (phase 2.5), arriving interleaved, in two rounds so the groups
    // first seen before the drain switched to its hash map are found again
    // after it. Each leaf also has a second scope.
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 512;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);
    constexpr int kLeaves = 20;
    constexpr int kGroups = 2 * kLeaves;  // two scopes per leaf
    std::vector<std::shared_ptr<const mt::Resource>> leaves;
    leaves.reserve(kLeaves);
    for (int i = 0; i < kLeaves; ++i)
    {
        leaves.push_back(std::make_shared<const mt::Resource>(
            std::vector<mt::KeyValue>{{.key = "device.id", .value = std::to_string(i)}}));
    }
    const auto end_with = [&bsp, &leaves](int leaf, int round, const char* scope)
    {
        auto record = MakeRecord(std::to_string(leaf) + "/" + scope + "/" + std::to_string(round));
        record.resource = leaves[static_cast<std::size_t>(leaf)];
        bsp->OnEnd(std::move(record), mti::InstrumentationScope{.name = scope, .version = "1"});
    };
    for (int round = 0; round < 2; ++round)
    {
        for (int leaf = 0; leaf < kLeaves; ++leaf)
        {
            end_with(leaf, round, "s");
        }
        for (int leaf = kLeaves - 1; leaf >= 0; --leaf)
        {
            end_with(leaf, round, "t");
        }
    }

    ASSERT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);

    // First-seen order: every leaf's "s" group in leaf order, then the "t"
    // groups in the reverse order they first arrived in; two records each.
    ASSERT_EQ(exp.received_batches.size(), std::size_t{kGroups});
    for (int g = 0; g < kGroups; ++g)
    {
        const auto& batch = exp.received_batches[static_cast<std::size_t>(g)];
        const bool first_scope = g < kLeaves;
        const int leaf = first_scope ? g : kGroups - 1 - g;
        const std::string scope = first_scope ? "s" : "t";
        EXPECT_EQ(&batch.ResourceRef(), leaves[static_cast<std::size_t>(leaf)].get()) << g;
        EXPECT_EQ(batch.Scope().name, scope) << g;
        ASSERT_EQ(batch.Spans().size(), std::size_t{2}) << g;
        const std::string prefix = std::to_string(leaf) + "/" + scope + "/";
        EXPECT_EQ(batch.Spans()[0].name, prefix + "0") << g;
        EXPECT_EQ(batch.Spans()[1].name, prefix + "1") << g;
    }

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

namespace
{

/// An exporter that is also a group exporter, recording which way each drain
/// arrived.
class GroupRecordingExporter : public mti::IExporter, public mti::IBatchGroupExporter
{
public:
    std::vector<std::size_t> group_sizes;
    int single_exports = 0;

    [[nodiscard]] mti::ExportResult Export(mti::BatchHandle&& batch) noexcept override
    {
        const mti::BatchHandle consumed = std::move(batch);
        ++single_exports;
        return mti::ExportResult::Success;
    }

    void ExportGroup(std::vector<mti::BatchHandle>&& batches) noexcept override
    {
        const std::vector<mti::BatchHandle> consumed = std::move(batches);
        group_sizes.push_back(consumed.size());
    }

    [[nodiscard]] mt::Status ForceFlush(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return mt::Status::Completed;
    }

    [[nodiscard]] mt::Status Shutdown(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return mt::Status::Completed;
    }
};

}  // namespace

TEST(BatchSpanProcessorTest, Drain_HandsEveryHandleToTheGroupExporterInOneCall)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    GroupRecordingExporter exp;
    mt::sdk::BatchSpanProcessor bsp{&exp,
                                    std::make_shared<const mt::Resource>(),
                                    opts,
                                    mt::MemoryLimitOptions{}.max_record_bytes,
                                    mt::MemoryLimitOptions{}.max_total_queue_bytes,
                                    nullptr,
                                    &exp};
    for (const char* scope_name : {"a", "b", "c"})
    {
        bsp.OnEnd(MakeRecord(scope_name),
                  mti::InstrumentationScope{.name = scope_name, .version = ""});
    }

    ASSERT_EQ(bsp.ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    (void)bsp.Shutdown(std::chrono::milliseconds(500));

    ASSERT_EQ(exp.group_sizes.size(), 1U) << "one drain, one call";
    EXPECT_EQ(exp.group_sizes[0], 3U) << "three scopes, three handles";
    EXPECT_EQ(exp.single_exports, 0);
}

TEST(BatchSpanProcessorTest, Enqueue_ReportsWhetherTheRecordWasQueued)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_queue_size = 1;
    opts.max_export_batch_size = 2;  // no early drain between the calls

    mtfk::FakeExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    // A record budget no record fits.
    auto refusing = MakeBsp(exp, opts, &sink, 1);
    EXPECT_FALSE(refusing->Enqueue(MakeRecord("big"), mti::InstrumentationScope{}));
    EXPECT_EQ(DropCount(sink, mt::DropReason::RecordTooLarge), 1U);
    (void)refusing->Shutdown(std::chrono::milliseconds(500));
    EXPECT_FALSE(refusing->Enqueue(MakeRecord("late"), mti::InstrumentationScope{}))
        << "a record after Shutdown is refused";

    auto bsp = MakeBsp(exp, opts, &sink);
    EXPECT_TRUE(bsp->Enqueue(MakeRecord("first"), mti::InstrumentationScope{}));
    EXPECT_FALSE(bsp->Enqueue(MakeRecord("second"), mti::InstrumentationScope{}))
        << "DropNewest refuses the incoming record when the queue is full";
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

// ---------------------------------------------------------------------------
// SetOptions — ICP 0026 hot reload
// ---------------------------------------------------------------------------

TEST(BatchSpanProcessorTest, SetOptions_NewBatchSizeCutsTheNextDrain)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);  // only an explicit wake drains
    opts.max_export_batch_size = 512;

    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts);

    EndSpan(*bsp, "a");
    EndSpan(*bsp, "b");
    EndSpan(*bsp, "c");

    opts.max_export_batch_size = 2;
    bsp->SetOptions(opts);

    // WaitAndCollect takes min(queue, max_export_batch_size) per turn, so the
    // three queued spans now leave as 2 + 1 rather than as one batch of 3.
    ASSERT_EQ(bsp->ForceFlush(std::chrono::milliseconds(2000)), mt::Status::Completed);
    ASSERT_EQ(exp.received_batches.size(), std::size_t{2});
    EXPECT_EQ(exp.received_batches[0].Spans().size(), std::size_t{2});
    EXPECT_EQ(exp.received_batches[1].Spans().size(), std::size_t{1});

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, SetOptions_NewQueueSizeBoundsTheQueue)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 512;
    opts.max_queue_size = 100;
    opts.drop_policy = mt::DropPolicy::DropNewest;

    mtfk::FakeDiagnosticsSink sink;
    mtfk::FakeExporter exp;
    auto bsp = MakeBsp(exp, opts, &sink);

    EndSpan(*bsp, "a");
    EndSpan(*bsp, "b");
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), std::uint64_t{0});

    // A queue cap at the current depth: the next record has nowhere to go.
    opts.max_queue_size = 2;
    bsp->SetOptions(opts);
    EndSpan(*bsp, "c");
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), std::uint64_t{1});

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, SetOptions_LeavesTheMemoryLimitsAlone)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 512;

    mtfk::FakeDiagnosticsSink sink;
    mtfk::FakeExporter exp;
    // A record ceiling low enough that any record trips it. It comes from
    // MemoryLimitOptions, not BatchOptions, so SetOptions must leave it alone
    // (ICP 0026, widened invariant 3).
    auto bsp = MakeBsp(exp, opts, &sink, /*max_record_bytes=*/1);

    bsp->SetOptions(opts);
    EndSpan(*bsp, "a");
    EXPECT_EQ(DropCount(sink, mt::DropReason::RecordTooLarge), std::uint64_t{1});

    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

// ---------------------------------------------------------------------------
// Worker wakes — phase 2.3
//
// The enqueue path wakes the worker only when the queue reaches exactly one
// batch, and after releasing m_mu. These pin what that relies on: every other
// change to the worker's predicate wakes it, or is seen when the worker next
// waits. None calls ForceFlush before reading what was exported, because
// ForceFlush wakes the worker itself and would hide a missing wake.
// ---------------------------------------------------------------------------

namespace
{

constexpr auto kWakeTimeout = std::chrono::seconds(5);

std::unique_ptr<mt::sdk::BatchSpanProcessor> MakeCountingBsp(mtfk::FakeCountingExporter& exp,
                                                             mt::BatchOptions opts)
{
    return std::make_unique<mt::sdk::BatchSpanProcessor>(
        &exp,
        std::make_shared<const mt::Resource>(),
        opts,
        mt::MemoryLimitOptions{}.max_record_bytes,
        mt::MemoryLimitOptions{}.max_total_queue_bytes,
        nullptr);
}

/// No timer drain: only a wake moves the worker.
mt::BatchOptions NoTimerOptions(std::uint32_t batch_size)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = batch_size;
    return opts;
}

/// Let the worker reach its wait before the test acts, so that what wakes
/// it is the test's enqueue or SetOptions and not its own start-up check of
/// the queue. A flush on the empty queue runs one turn of the worker; the
/// sleep lets it get back into its wait. A worker that is slower than that
/// only lets a missing wake go unnoticed: it cannot make a test fail.
void SettleWorker(mt::sdk::BatchSpanProcessor& bsp)
{
    constexpr auto kSettle = std::chrono::milliseconds(50);
    ASSERT_EQ(bsp.ForceFlush(kWakeTimeout), mt::Status::Completed);
    std::this_thread::sleep_for(kSettle);
}

/// Park the worker inside the exporter with one exported span, through a
/// flush that the returned future completes once the gate opens.
std::future<mt::Status> ParkWorkerInExport(mt::sdk::BatchSpanProcessor& bsp, mtfk::ExportGate& gate)
{
    EndSpan(bsp, "parked");
    auto flush =
        std::async(std::launch::async, [&bsp] { return bsp.ForceFlush(std::chrono::seconds(10)); });
    EXPECT_TRUE(gate.WaitEntered(kWakeTimeout)) << "the worker never reached the exporter";
    return flush;
}

}  // namespace

TEST(BatchSpanProcessorTest, FullBatch_WakesTheWorkerWithoutAFlush)
{
    mtfk::FakeCountingExporter exp;
    auto bsp = MakeCountingBsp(exp, NoTimerOptions(3));
    SettleWorker(*bsp);

    EndSpan(*bsp, "a");
    EndSpan(*bsp, "b");
    EndSpan(*bsp, "c");

    ASSERT_TRUE(exp.batches.WaitFor(1, kWakeTimeout)) << "a full batch did not wake the worker";
    EXPECT_EQ(exp.batches.Sizes(), (std::vector<std::size_t>{3}));
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, FullBatch_ReachedWhileTheWorkerExports_IsDrainedOnItsNextWait)
{
    mtfk::ExportGate gate;
    mtfk::FakeCountingExporter exp;
    exp.gate = &gate;
    auto bsp = MakeCountingBsp(exp, NoTimerOptions(3));
    auto flush = ParkWorkerInExport(*bsp, gate);

    // The queue reaches a batch, and passes it, while nothing is waiting for
    // the wake; the worker must find the batch when it comes back.
    for (int i = 0; i < 4; ++i)
    {
        EndSpan(*bsp, "s" + std::to_string(i));
    }
    gate.Release();

    EXPECT_EQ(flush.get(), mt::Status::Completed);
    ASSERT_TRUE(exp.batches.WaitFor(2, kWakeTimeout))
        << "the batch queued while the worker exported was not drained";
    EXPECT_EQ(exp.batches.Sizes(), (std::vector<std::size_t>{1, 3}));
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, SetOptions_BatchBelowTheQueue_DrainsWithoutAFlushOrAnotherSpan)
{
    mtfk::FakeCountingExporter exp;
    mt::BatchOptions opts = NoTimerOptions(512);
    auto bsp = MakeCountingBsp(exp, opts);
    SettleWorker(*bsp);

    EndSpan(*bsp, "a");
    EndSpan(*bsp, "b");
    EndSpan(*bsp, "c");

    // No enqueue reaches the new batch size: the queue is already past it
    // (ICP 0026). SetOptions has to wake the worker itself.
    opts.max_export_batch_size = 2;
    bsp->SetOptions(opts);

    ASSERT_TRUE(exp.batches.WaitFor(1, kWakeTimeout)) << "SetOptions did not wake the worker";
    EXPECT_EQ(exp.batches.Sizes(), (std::vector<std::size_t>{2}));
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}

TEST(BatchSpanProcessorTest, SetOptions_WhileTheWorkerExports_IsSeenOnItsNextWait)
{
    mtfk::ExportGate gate;
    mtfk::FakeCountingExporter exp;
    exp.gate = &gate;
    mt::BatchOptions opts = NoTimerOptions(512);
    auto bsp = MakeCountingBsp(exp, opts);
    auto flush = ParkWorkerInExport(*bsp, gate);

    EndSpan(*bsp, "a");
    EndSpan(*bsp, "b");
    EndSpan(*bsp, "c");
    // Its wake finds the worker busy in the exporter.
    opts.max_export_batch_size = 2;
    bsp->SetOptions(opts);
    gate.Release();

    EXPECT_EQ(flush.get(), mt::Status::Completed);
    ASSERT_TRUE(exp.batches.WaitFor(2, kWakeTimeout))
        << "the worker slept on a queue already past the new batch size";
    EXPECT_EQ(exp.batches.Sizes(), (std::vector<std::size_t>{1, 2}));
    (void)bsp->Shutdown(std::chrono::milliseconds(500));
}
