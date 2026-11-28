// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for BatchLogRecordProcessor — M14 L4.2 (docs/logs-design.md §2).
// Queue + worker + batch, ForceFlush / Shutdown, drop policy, per-scope
// grouping into LogBatchHandles, and concurrent OnEmit (TSAN target).

#include "sdk/batch_log_record_processor.hpp"

#include "microtel/internal/batch.hpp"
#include "microtel/log_record.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "fakes/fake_blocking_exporter.hpp"
#include "fakes/fake_counting_exporter.hpp"
#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_log_exporter.hpp"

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
namespace mts = microtel::sdk;
namespace mti = microtel::internal;
namespace mtfk = microtel::testing;

namespace
{

std::unique_ptr<mts::BatchLogRecordProcessor> MakeBlp(mtfk::FakeLogExporter& exp,
                                                      mt::BatchOptions opts = mt::BatchOptions{},
                                                      mtfk::FakeDiagnosticsSink* sink = nullptr)
{
    auto resource = std::make_shared<const mt::Resource>();
    return std::make_unique<mts::BatchLogRecordProcessor>(&exp, std::move(resource), opts, sink);
}

std::uint64_t DropCount(const mtfk::FakeDiagnosticsSink& sink, mt::DropReason reason)
{
    return sink.drop_counters.at(static_cast<std::size_t>(reason));
}

void Emit(mts::BatchLogRecordProcessor& blp, std::string scope_name = "logger")
{
    blp.OnEmit(mt::LogRecord{},
               mti::InstrumentationScope{.name = std::move(scope_name), .version = ""});
}

void EmitN(mts::BatchLogRecordProcessor& blp, int count)
{
    for (int i = 0; i < count; ++i)
    {
        Emit(blp);
    }
}

std::size_t TotalRecords(const mtfk::FakeLogExporter& exp)
{
    std::size_t total = 0;
    for (const auto& handle : exp.exported)
    {
        total += handle.Records().size();
    }
    return total;
}

mt::BatchOptions ManualDrainOpts()
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);  // never fires by timer
    opts.max_export_batch_size = 512;
    return opts;
}

constexpr auto kTimeout = std::chrono::milliseconds(2000);
constexpr auto kShort = std::chrono::milliseconds(500);

TEST(BatchLogRecordProcessorTest, CreateDoesNotCrash)
{
    mtfk::FakeLogExporter exp;
    const auto blp = MakeBlp(exp);
    EXPECT_NE(blp, nullptr);
}

TEST(BatchLogRecordProcessorTest, ShutdownReturnsCompleted)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp);
    EXPECT_EQ(blp->Shutdown(kShort), mt::Status::Completed);
}

TEST(BatchLogRecordProcessorTest, ShutdownTwiceReturnsAlreadyShutDown)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp);
    (void)blp->Shutdown(kShort);
    EXPECT_EQ(blp->Shutdown(kShort), mt::Status::AlreadyShutDown);
}

// The Shutdown timeout a stalled worker must not overrun, and how long the
// test waits for Shutdown to return before calling it blocked.
constexpr auto kStallTimeout = std::chrono::milliseconds(50);
constexpr auto kReturnBound = std::chrono::seconds(5);

// The log-side twin of BatchSpanProcessorTest's stalled-worker test: a worker
// stuck in Export must not make Shutdown wait past its timeout, nor report
// Completed. Shutdown runs on another thread so a regression fails, not hangs.
TEST(BatchLogRecordProcessorTest, ShutdownWithWorkerStalledInExportReturnsTimedOutWithinTimeout)
{
    mtfk::FakeBlockingLogExporter exp;
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_export_batch_size = 1;  // one record drains at once
    auto blp = std::make_unique<mts::BatchLogRecordProcessor>(
        &exp, std::make_shared<const mt::Resource>(), opts);
    Emit(*blp);
    ASSERT_TRUE(exp.gate.WaitEntered(kReturnBound));

    auto shutdown = std::async(std::launch::async, [&blp] { return blp->Shutdown(kStallTimeout); });
    const bool returned = shutdown.wait_for(kReturnBound) == std::future_status::ready;
    exp.gate.Release();

    EXPECT_TRUE(returned) << "Shutdown(50ms) was still blocked after 5s";
    EXPECT_EQ(shutdown.get(), mt::Status::TimedOut);
    // The worker is released and exits; the join Shutdown skipped happens here.
    blp->JoinWorker();
}

// The log-side twin of BatchSpanProcessorTest.Shutdown_ZeroTimeout_IsAlwaysTimedOut:
// a zero budget cannot observe the worker's exit, so it is always TimedOut.
TEST(BatchLogRecordProcessorTest, ShutdownWithZeroTimeoutIsAlwaysTimedOut)
{
    constexpr int kRounds = 200;
    int completed = 0;
    for (int i = 0; i < kRounds; ++i)
    {
        mtfk::FakeLogExporter exp;
        auto blp = MakeBlp(exp);
        if (blp->Shutdown(std::chrono::milliseconds{0}) != mt::Status::TimedOut)
        {
            ++completed;
        }
    }
    EXPECT_EQ(completed, 0) << "Shutdown(0ms) reported the worker finished";
}

TEST(BatchLogRecordProcessorTest, ForceFlushEmptyReturnsCompleted)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp);
    EXPECT_EQ(blp->ForceFlush(kShort), mt::Status::Completed);
    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, ForceFlushExportsQueuedRecords)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, ManualDrainOpts());

    Emit(*blp);
    Emit(*blp);

    EXPECT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(TotalRecords(exp), 2U);

    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, ForceFlushAfterShutdownReturnsAlreadyShutDown)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp);
    (void)blp->Shutdown(kShort);
    EXPECT_EQ(blp->ForceFlush(kShort), mt::Status::AlreadyShutDown);
}

TEST(BatchLogRecordProcessorTest, ShutdownExportsAllPendingRecords)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, ManualDrainOpts());

    constexpr int kN = 5;
    for (int i = 0; i < kN; ++i)
    {
        Emit(*blp);
    }

    (void)blp->Shutdown(kTimeout);
    EXPECT_EQ(TotalRecords(exp), static_cast<std::size_t>(kN));
}

TEST(BatchLogRecordProcessorTest, BatchSizeTriggersExportMidSchedule)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_export_batch_size = 3;

    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, opts);

    Emit(*blp);
    Emit(*blp);
    Emit(*blp);  // reaching the batch size wakes the worker

    EXPECT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_EQ(TotalRecords(exp), 3U);
    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, GroupsRecordsByScope)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, ManualDrainOpts());

    Emit(*blp, "scope.a");
    Emit(*blp, "scope.a");
    Emit(*blp, "scope.b");

    EXPECT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);

    std::size_t a_records = 0;
    std::size_t b_records = 0;
    for (const auto& handle : exp.exported)
    {
        if (handle.Scope().name == "scope.a")
        {
            a_records += handle.Records().size();
        }
        else if (handle.Scope().name == "scope.b")
        {
            b_records += handle.Records().size();
        }
    }
    EXPECT_EQ(a_records, 2U);
    EXPECT_EQ(b_records, 1U);

    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, DropNewestDropsIncomingWhenQueueFull)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 2;
    opts.drop_policy = mt::DropPolicy::DropNewest;

    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, opts);

    Emit(*blp);
    Emit(*blp);
    Emit(*blp);  // dropped — queue full

    (void)blp->Shutdown(kTimeout);
    EXPECT_EQ(TotalRecords(exp), 2U);
}

TEST(BatchLogRecordProcessorTest, DropOldestEvictsOldestWhenQueueFull)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 2;
    opts.drop_policy = mt::DropPolicy::DropOldest;

    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, opts);

    Emit(*blp);
    Emit(*blp);
    Emit(*blp);  // evicts the oldest — queue stays at 2

    (void)blp->Shutdown(kTimeout);
    EXPECT_EQ(TotalRecords(exp), 2U);
}

// ---------------------------------------------------------------------------
// Drop accounting — issue #169. OnEmit runs on the caller's thread, which is
// this test's thread, so the non-atomic FakeDiagnosticsSink is safe to read.
// ---------------------------------------------------------------------------

TEST(BatchLogRecordProcessorTest, DiagnosticsDropNewestCountsQueueFull)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 2;
    opts.drop_policy = mt::DropPolicy::DropNewest;

    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, opts, &sink);

    Emit(*blp);
    Emit(*blp);
    Emit(*blp);

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::PostShutdown), 0U);
    (void)blp->Shutdown(kTimeout);
}

TEST(BatchLogRecordProcessorTest, DiagnosticsDropOldestCountsQueueFull)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 2;
    opts.drop_policy = mt::DropPolicy::DropOldest;

    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, opts, &sink);

    Emit(*blp);
    Emit(*blp);
    Emit(*blp);

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    (void)blp->Shutdown(kTimeout);
}

TEST(BatchLogRecordProcessorTest, DiagnosticsOnEmitAfterShutdownCountsPostShutdown)
{
    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, mt::BatchOptions{}, &sink);

    ASSERT_EQ(blp->Shutdown(kTimeout), mt::Status::Completed);
    Emit(*blp);

    EXPECT_EQ(DropCount(sink, mt::DropReason::PostShutdown), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 0U);
}

TEST(BatchLogRecordProcessorTest, DiagnosticsNullSinkIsNotDereferenced)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 1;

    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, opts);  // no sink

    Emit(*blp);
    Emit(*blp);
    (void)blp->Shutdown(kTimeout);
    Emit(*blp);
}

TEST(BatchLogRecordProcessorTest, ConcurrentOnEmitExportsEveryRecord)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 100000;  // headroom so nothing is dropped

    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, opts);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 250;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&blp] { EmitN(*blp, kPerThread); });
    }
    for (auto& thread : threads)
    {
        thread.join();
    }

    (void)blp->Shutdown(std::chrono::milliseconds(5000));
    EXPECT_EQ(TotalRecords(exp), static_cast<std::size_t>(kThreads * kPerThread));
}

// ---------------------------------------------------------------------------
// SetOptions — ICP 0026 hot reload
// ---------------------------------------------------------------------------

TEST(BatchLogRecordProcessorTest, SetOptionsNewBatchSizeCutsTheNextDrain)
{
    mt::BatchOptions opts = ManualDrainOpts();
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, opts);

    EmitN(*blp, 3);

    opts.max_export_batch_size = 2;
    blp->SetOptions(opts);

    ASSERT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    ASSERT_EQ(exp.exported.size(), std::size_t{2});
    EXPECT_EQ(exp.exported[0].Records().size(), std::size_t{2});
    EXPECT_EQ(exp.exported[1].Records().size(), std::size_t{1});

    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, SetOptionsNewQueueSizeBoundsTheQueue)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 100;
    opts.drop_policy = mt::DropPolicy::DropNewest;

    mtfk::FakeDiagnosticsSink sink;
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, opts, &sink);

    EmitN(*blp, 2);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), std::uint64_t{0});

    opts.max_queue_size = 2;
    blp->SetOptions(opts);
    Emit(*blp);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), std::uint64_t{1});

    (void)blp->Shutdown(kShort);
}

// ---------------------------------------------------------------------------
// Worker wakes — phase 2.3
//
// OnEmit wakes the worker only when the queue reaches exactly one batch, and
// after releasing m_mu. As in batch_span_processor_test, these read what was
// exported without a ForceFlush, which would wake the worker itself.
// ---------------------------------------------------------------------------

constexpr auto kWakeTimeout = std::chrono::seconds(5);

std::unique_ptr<mts::BatchLogRecordProcessor> MakeCountingBlp(mtfk::FakeCountingLogExporter& exp,
                                                              mt::BatchOptions opts)
{
    return std::make_unique<mts::BatchLogRecordProcessor>(
        &exp, std::make_shared<const mt::Resource>(), opts, nullptr);
}

/// Let the worker reach its wait before the test acts, as SettleWorker in
/// batch_span_processor_test does: a slow worker only lets a missing wake go
/// unnoticed, it cannot make a test fail.
void SettleWorker(mts::BatchLogRecordProcessor& blp)
{
    constexpr auto kSettle = std::chrono::milliseconds(50);
    ASSERT_EQ(blp.ForceFlush(kWakeTimeout), mt::Status::Completed);
    std::this_thread::sleep_for(kSettle);
}

TEST(BatchLogRecordProcessorTest, FullBatchWakesTheWorkerWithoutAFlush)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_export_batch_size = 3;
    mtfk::FakeCountingLogExporter exp;
    auto blp = MakeCountingBlp(exp, opts);
    SettleWorker(*blp);

    EmitN(*blp, 3);

    ASSERT_TRUE(exp.batches.WaitFor(1, kWakeTimeout)) << "a full batch did not wake the worker";
    EXPECT_EQ(exp.batches.Sizes(), (std::vector<std::size_t>{3}));
    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, FullBatchReachedWhileTheWorkerExportsIsDrainedOnItsNextWait)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_export_batch_size = 3;
    mtfk::ExportGate gate;
    mtfk::FakeCountingLogExporter exp;
    exp.gate = &gate;
    auto blp = MakeCountingBlp(exp, opts);

    Emit(*blp);
    auto flush = std::async(std::launch::async,
                            [&blp] { return blp->ForceFlush(std::chrono::seconds(10)); });
    ASSERT_TRUE(gate.WaitEntered(kWakeTimeout)) << "the worker never reached the exporter";

    // The queue reaches a batch, and passes it, while nothing is waiting for
    // the wake; the worker must find the batch when it comes back.
    EmitN(*blp, 4);
    gate.Release();

    EXPECT_EQ(flush.get(), mt::Status::Completed);
    ASSERT_TRUE(exp.batches.WaitFor(2, kWakeTimeout))
        << "the batch queued while the worker exported was not drained";
    EXPECT_EQ(exp.batches.Sizes(), (std::vector<std::size_t>{1, 3}));
    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, SetOptionsBatchBelowTheQueueDrainsWithoutAFlushOrAnotherRecord)
{
    mt::BatchOptions opts = ManualDrainOpts();
    mtfk::FakeCountingLogExporter exp;
    auto blp = MakeCountingBlp(exp, opts);
    SettleWorker(*blp);

    EmitN(*blp, 3);

    // No emit reaches the new batch size: the queue is already past it
    // (ICP 0026). SetOptions has to wake the worker itself.
    opts.max_export_batch_size = 2;
    blp->SetOptions(opts);

    ASSERT_TRUE(exp.batches.WaitFor(1, kWakeTimeout)) << "SetOptions did not wake the worker";
    EXPECT_EQ(exp.batches.Sizes(), (std::vector<std::size_t>{2}));
    (void)blp->Shutdown(kShort);
}

}  // namespace
