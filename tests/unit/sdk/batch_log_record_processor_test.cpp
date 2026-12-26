// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for BatchLogRecordProcessor — M14 L4.2 (docs/logs-design.md §2).
// Queue + worker + batch, ForceFlush / Shutdown, drop policy, per-scope
// grouping into LogBatchHandles, and concurrent OnEmit (TSAN target). A leaf
// record's own Resource: docs/leaf-metrics-logs-design.md §4.1.

#include "sdk/batch_log_record_processor.hpp"

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/log_record_processor.hpp"
#include "microtel/log_record.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "fakes/fake_blocking_exporter.hpp"
#include "fakes/fake_counting_exporter.hpp"
#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_log_exporter.hpp"
#include "fakes/fake_log_record_processor.hpp"
#include "sdk/diagnostics_counters.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <variant>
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

// ---------------------------------------------------------------------------
// A record's own Resource — leaf logs (ICP 0050 Decision 6)
// ---------------------------------------------------------------------------

using ResourcePtr = std::shared_ptr<const mt::Resource>;

ResourcePtr MakeResource(const std::string& id)
{
    return std::make_shared<const mt::Resource>(
        std::vector<mt::KeyValue>{{.key = "device.id", .value = id}});
}

mt::LogRecord MakeLog(std::string body)
{
    mt::LogRecord record;
    record.body = std::move(body);
    return record;
}

std::vector<std::string> Bodies(const mti::LogBatchHandle& handle)
{
    std::vector<std::string> bodies;
    for (const auto& record : handle.Records())
    {
        bodies.push_back(std::get<std::string>(record.body));
    }
    return bodies;
}

mti::InstrumentationScope Scope(std::string name, std::string version = "")
{
    return {.name = std::move(name), .version = std::move(version)};
}

// The interface's default ignores the Resource, and passes on the rest.
TEST(LogRecordProcessorInterfaceTest, OnEmitWithResourceForwardsToTheTwoArgumentForm)
{
    mtfk::FakeLogRecordProcessor fake;
    mti::ILogRecordProcessor& processor = fake;
    const ResourcePtr leaf = MakeResource("leaf");

    processor.OnEmit(MakeLog("body"), Scope("s", "1"), leaf);

    ASSERT_EQ(fake.emitted.size(), std::size_t{1});
    EXPECT_EQ(std::get<std::string>(fake.emitted[0].record.body), "body");
    EXPECT_EQ(fake.emitted[0].scope.name, "s");
    EXPECT_EQ(fake.emitted[0].scope.version, "1");
    EXPECT_EQ(leaf.use_count(), 1);
}

TEST(BatchLogRecordProcessorTest, DrainGroupsByResourceAndScopeNullMeansTheProcessorsResource)
{
    mtfk::FakeLogExporter exp;
    const ResourcePtr own = MakeResource("gateway");
    const ResourcePtr leaf_a = MakeResource("a");
    const ResourcePtr leaf_b = MakeResource("b");
    mts::BatchLogRecordProcessor blp{&exp, own, ManualDrainOpts()};
    mti::ILogRecordProcessor& processor = blp;

    processor.OnEmit(MakeLog("sdk"), Scope("s"));
    processor.OnEmit(MakeLog("a1"), Scope("s"), leaf_a);
    processor.OnEmit(MakeLog("b1"), Scope("s"), leaf_b);
    processor.OnEmit(MakeLog("a2"), Scope("s"), leaf_a);
    processor.OnEmit(MakeLog("null"), Scope("s"), nullptr);
    processor.OnEmit(MakeLog("own"), Scope("s"), own);
    ASSERT_EQ(blp.ForceFlush(kTimeout), mt::Status::Completed);

    ASSERT_EQ(exp.exported.size(), std::size_t{3});
    EXPECT_EQ(&exp.exported[0].ResourceRef(), own.get());
    EXPECT_EQ(Bodies(exp.exported[0]), (std::vector<std::string>{"sdk", "null", "own"}));
    EXPECT_EQ(&exp.exported[1].ResourceRef(), leaf_a.get());
    EXPECT_EQ(Bodies(exp.exported[1]), (std::vector<std::string>{"a1", "a2"}));
    EXPECT_EQ(&exp.exported[2].ResourceRef(), leaf_b.get());
    EXPECT_EQ(Bodies(exp.exported[2]), (std::vector<std::string>{"b1"}));
    (void)blp.Shutdown(kShort);
}

// Pointer identity, not value: the leaf table shares one object per leaf, and
// two objects that happen to be equal are only two groups, never a wrong one.
TEST(BatchLogRecordProcessorTest, DrainKeepsDistinctResourcesScopesAndVersionsApart)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, ManualDrainOpts());
    const ResourcePtr leaf = MakeResource("same");
    const ResourcePtr equal = MakeResource("same");

    blp->OnEmit(MakeLog("leaf"), Scope("s", "1"), leaf);
    blp->OnEmit(MakeLog("equal"), Scope("s", "1"), equal);
    blp->OnEmit(MakeLog("version"), Scope("s", "2"), leaf);
    blp->OnEmit(MakeLog("name"), Scope("t", "1"), leaf);
    ASSERT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);

    ASSERT_EQ(exp.exported.size(), std::size_t{4});
    EXPECT_EQ(&exp.exported[0].ResourceRef(), leaf.get());
    EXPECT_EQ(&exp.exported[1].ResourceRef(), equal.get());
    EXPECT_EQ(&exp.exported[2].ResourceRef(), leaf.get());
    EXPECT_EQ(exp.exported[2].Scope().version, "2");
    EXPECT_EQ(&exp.exported[3].ResourceRef(), leaf.get());
    EXPECT_EQ(exp.exported[3].Scope().name, "t");
    (void)blp->Shutdown(kShort);
}

std::string LogLabel(const std::string& drain, std::size_t group, int round)
{
    std::string label = drain;
    label += std::to_string(group);
    label += '/';
    label += std::to_string(round);
    return label;
}

/// One record for each (leaf, scope) group: group `g` is leaf `g / 2` under
/// scope "s" or "t".
void EmitOnePerGroup(mts::BatchLogRecordProcessor& blp,
                     const std::vector<ResourcePtr>& leaves,
                     const std::string& drain,
                     int round)
{
    for (std::size_t g = 0; g < 2 * leaves.size(); ++g)
    {
        blp.OnEmit(
            MakeLog(LogLabel(drain, g, round)), Scope(g % 2 == 0 ? "s" : "t"), leaves[g / 2]);
    }
}

// More groups than the index scans, so it switches to its hash map, over two
// drains, which share the worker's index.
TEST(BatchLogRecordProcessorTest, ConsecutiveDrainsOfManyGroupsKeepFirstSeenOrderAndEveryRecord)
{
    constexpr std::size_t kLeaves = 20;
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, ManualDrainOpts());
    std::vector<ResourcePtr> leaves(kLeaves);
    std::ranges::generate(leaves, [] { return MakeResource("leaf"); });

    for (const std::string drain : {"x", "y"})
    {
        exp.exported.clear();
        EmitOnePerGroup(*blp, leaves, drain, 0);
        EmitOnePerGroup(*blp, leaves, drain, 1);
        ASSERT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);

        ASSERT_EQ(exp.exported.size(), 2 * kLeaves) << drain;
        for (std::size_t g = 0; g < 2 * kLeaves; ++g)
        {
            EXPECT_EQ(&exp.exported[g].ResourceRef(), leaves[g / 2].get()) << g;
            EXPECT_EQ(Bodies(exp.exported[g]),
                      (std::vector<std::string>{LogLabel(drain, g, 0), LogLabel(drain, g, 1)}));
        }
    }
    (void)blp->Shutdown(kShort);
}

// A slot a leaf record used holds nothing of it once drained.
TEST(BatchLogRecordProcessorTest, SdkRecordInASlotALeafRecordUsedExportsUnderTheProcessorsResource)
{
    mtfk::FakeLogExporter exp;
    const ResourcePtr own = MakeResource("gateway");
    const ResourcePtr leaf = MakeResource("leaf");
    mts::BatchLogRecordProcessor blp{&exp, own, ManualDrainOpts()};
    constexpr int kRing = 16;  // the ring's first capacity, so each slot is reused

    for (int i = 0; i < kRing; ++i)
    {
        blp.OnEmit(mt::LogRecord{}, Scope("s"), leaf);
    }
    ASSERT_EQ(blp.ForceFlush(kTimeout), mt::Status::Completed);
    exp.exported.clear();
    EXPECT_EQ(leaf.use_count(), 1);

    EmitN(blp, kRing);
    ASSERT_EQ(blp.ForceFlush(kTimeout), mt::Status::Completed);
    ASSERT_EQ(exp.exported.size(), std::size_t{1});
    EXPECT_EQ(&exp.exported[0].ResourceRef(), own.get());
    (void)blp.Shutdown(kShort);
}

// The SDK's records hold no reference to the Provider's Resource while they
// are queued; a leaf's record holds one, and a group's records share one once
// they are grouped.
TEST(BatchLogRecordProcessorTest, OnlyLeafRecordsAndGroupsHoldAResourceReference)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 6;
    mtfk::FakeLogExporter exp;
    const ResourcePtr own = MakeResource("gateway");
    const ResourcePtr leaf = MakeResource("leaf");
    mts::BatchLogRecordProcessor blp{&exp, own, opts};
    const auto own_before = own.use_count();

    EmitN(blp, 2);
    blp.OnEmit(mt::LogRecord{}, Scope("logger"), nullptr);
    EXPECT_EQ(own.use_count(), own_before);
    for (int i = 0; i < 3; ++i)
    {
        blp.OnEmit(mt::LogRecord{}, Scope("logger"), leaf);
    }
    EXPECT_EQ(leaf.use_count(), 1 + 3);
    EmitN(blp, 2);  // refused: the queue is full
    EXPECT_EQ(own.use_count(), own_before);

    ASSERT_EQ(blp.ForceFlush(kTimeout), mt::Status::Completed);
    ASSERT_EQ(exp.exported.size(), std::size_t{2});
    EXPECT_EQ(own.use_count(), own_before + 1);
    EXPECT_EQ(leaf.use_count(), 1 + 1);
    (void)blp.Shutdown(kShort);
}

// The leaf table may evict a leaf whose records are still queued.
TEST(BatchLogRecordProcessorTest, AQueuedRecordKeepsItsResourceAliveUntilItIsExported)
{
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, ManualDrainOpts());
    ResourcePtr leaf = MakeResource("leaf");
    const std::weak_ptr<const mt::Resource> watch = leaf;

    ASSERT_TRUE(blp->Enqueue(mt::LogRecord{}, Scope("s"), std::move(leaf)));
    leaf.reset();
    EXPECT_FALSE(watch.expired());
    ASSERT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    ASSERT_EQ(exp.exported.size(), std::size_t{1});
    EXPECT_EQ(&exp.exported[0].ResourceRef(), watch.lock().get());

    exp.exported.clear();
    EXPECT_TRUE(watch.expired());
    (void)blp->Shutdown(kShort);
}

// Enqueue says whether the incoming record was queued, and a record that was
// not has let its Resource go by the time it returns.
TEST(BatchLogRecordProcessorTest, EnqueueUnderDropNewestRefusesTheIncomingRecord)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 1;
    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, opts, &sink);
    const ResourcePtr queued = MakeResource("queued");
    const ResourcePtr refused = MakeResource("refused");

    EXPECT_TRUE(blp->Enqueue(MakeLog("queued"), Scope("s"), queued));
    EXPECT_FALSE(blp->Enqueue(MakeLog("refused"), Scope("s"), refused));

    EXPECT_EQ(queued.use_count(), 2);
    EXPECT_EQ(refused.use_count(), 1);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    ASSERT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    ASSERT_EQ(exp.exported.size(), std::size_t{1});
    EXPECT_EQ(Bodies(exp.exported[0]), (std::vector<std::string>{"queued"}));
    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, EnqueueUnderDropOldestTakesTheIncomingRecord)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 1;
    opts.drop_policy = mt::DropPolicy::DropOldest;
    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, opts, &sink);
    const ResourcePtr evicted = MakeResource("evicted");
    const ResourcePtr queued = MakeResource("queued");

    EXPECT_TRUE(blp->Enqueue(MakeLog("evicted"), Scope("s"), evicted));
    EXPECT_TRUE(blp->Enqueue(MakeLog("queued"), Scope("s"), queued));

    EXPECT_EQ(evicted.use_count(), 1);
    EXPECT_EQ(queued.use_count(), 2);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    ASSERT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    ASSERT_EQ(exp.exported.size(), std::size_t{1});
    EXPECT_EQ(Bodies(exp.exported[0]), (std::vector<std::string>{"queued"}));
    (void)blp->Shutdown(kShort);
}

TEST(BatchLogRecordProcessorTest, EnqueueAfterShutdownRefusesAndReleasesTheResource)
{
    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, ManualDrainOpts(), &sink);
    ASSERT_EQ(blp->Shutdown(kTimeout), mt::Status::Completed);
    const ResourcePtr leaf = MakeResource("leaf");

    EXPECT_FALSE(blp->Enqueue(mt::LogRecord{}, Scope("s"), leaf));

    EXPECT_EQ(leaf.use_count(), 1);
    EXPECT_EQ(DropCount(sink, mt::DropReason::PostShutdown), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 0U);
}

// ---------------------------------------------------------------------------
// DropOldest eviction
// ---------------------------------------------------------------------------

/// A Resource deleter's body: has another thread take the processor's lock,
/// and notes whether it could while the deleter ran.
struct LockProbe
{
    mt::BatchOptions opts;
    /// Null when the processor may be gone: the probe then does nothing.
    mts::BatchLogRecordProcessor* target = nullptr;
    std::future<void> locker;
    bool lock_was_free = false;

    void Run()
    {
        if (target == nullptr)
        {
            return;
        }
        locker = std::async(std::launch::async, [this] { target->SetOptions(opts); });
        lock_was_free = locker.wait_for(kTimeout) == std::future_status::ready;
    }

    /// Wait for the other thread, which is done with the processor after it.
    void Finish()
    {
        if (locker.valid())
        {
            locker.wait();
        }
        target = nullptr;
    }
};

// The evicted record may hold the last reference to its Resource, so its
// destruction can be any amount of work: not work every other caller should
// wait for behind m_mu.
TEST(BatchLogRecordProcessorTest, DropOldestDestroysTheEvictedRecordOffTheLock)
{
    // Before the exporter and the processor, either of which still holds the
    // Resource when it goes if the eviction did not happen.
    LockProbe probe{.opts = ManualDrainOpts()};
    probe.opts.max_queue_size = 1;
    probe.opts.drop_policy = mt::DropPolicy::DropOldest;
    const auto run_probe = [&probe](const mt::Resource* resource)
    {
        const std::unique_ptr<const mt::Resource> owned{resource};
        probe.Run();
    };
    mtfk::FakeLogExporter exp;
    auto blp = MakeBlp(exp, probe.opts);
    probe.target = blp.get();
    ResourcePtr last{std::make_unique<const mt::Resource>().release(), run_probe};
    const std::weak_ptr<const mt::Resource> watch = last;
    ASSERT_TRUE(blp->Enqueue(mt::LogRecord{}, Scope("s"), std::move(last)));
    EXPECT_FALSE(watch.expired());

    Emit(*blp);
    probe.Finish();

    EXPECT_TRUE(watch.expired());
    EXPECT_TRUE(probe.lock_was_free) << "the evicted record was destroyed under m_mu";
    (void)blp->Shutdown(kShort);
}

// SetOptions can lower max_queue_size below what is queued: the next record
// evicts down to the new bound, one count per record evicted.
TEST(BatchLogRecordProcessorTest, DropOldestEvictsDownToALoweredQueueSize)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 5;
    opts.drop_policy = mt::DropPolicy::DropOldest;
    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, opts, &sink);
    const ResourcePtr leaf = MakeResource("leaf");
    for (int i = 0; i < 5; ++i)
    {
        ASSERT_TRUE(blp->Enqueue(MakeLog(std::to_string(i)), Scope("s"), leaf));
    }

    opts.max_queue_size = 2;
    blp->SetOptions(opts);
    EXPECT_TRUE(blp->Enqueue(MakeLog("5"), Scope("s"), leaf));

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 4U);
    EXPECT_EQ(leaf.use_count(), 1 + 2);
    ASSERT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    ASSERT_EQ(exp.exported.size(), std::size_t{1});
    EXPECT_EQ(Bodies(exp.exported[0]), (std::vector<std::string>{"4", "5"}));
    (void)blp->Shutdown(kShort);
}

// A queue that may hold nothing has nothing to evict: the incoming record is
// the one lost, and counted once.
TEST(BatchLogRecordProcessorTest, DropOldestWithNoRoomAtAllRefusesTheIncomingRecord)
{
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 0;
    opts.drop_policy = mt::DropPolicy::DropOldest;
    mtfk::FakeLogExporter exp;
    mtfk::FakeDiagnosticsSink sink;
    auto blp = MakeBlp(exp, opts, &sink);

    EXPECT_FALSE(blp->Enqueue(mt::LogRecord{}, Scope("s"), nullptr));

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    EXPECT_EQ(blp->ForceFlush(kTimeout), mt::Status::Completed);
    EXPECT_TRUE(exp.exported.empty());
    (void)blp->Shutdown(kShort);
}

constexpr std::uint32_t kSmallQueue = 8;

/// Switch `max_queue_size` between one and two batches, and flush, until told
/// to stop.
void RetuneAndFlush(mts::BatchLogRecordProcessor& blp,
                    mt::BatchOptions opts,
                    const std::atomic<bool>& stop)
{
    while (!stop.load())
    {
        opts.max_queue_size = 3 * kSmallQueue - opts.max_queue_size;
        blp.SetOptions(opts);
        (void)blp.ForceFlush(kTimeout);
    }
}

/// Emit as a leaf whose Resource nothing but the queue keeps once this
/// returns.
void EmitAsLeaf(mts::BatchLogRecordProcessor& blp,
                int count,
                std::weak_ptr<const mt::Resource>& watch)
{
    const ResourcePtr leaf = MakeResource("leaf");
    watch = leaf;
    for (int i = 0; i < count; ++i)
    {
        blp.OnEmit(mt::LogRecord{}, Scope("logger"), leaf);
    }
}

// The TSAN target for leaf logs: SDK emitters evict leaf records, and the
// other way round, while the queue is retuned and flushed. DiagnosticsCounters
// is atomic, where FakeDiagnosticsSink is not.
TEST(BatchLogRecordProcessorTest, ConcurrentSdkAndLeafEmittersAccountForEveryRecord)
{
    constexpr std::size_t kEmitters = 3;
    constexpr int kPerThread = 2000;
    constexpr std::uint64_t kEmitted = std::uint64_t{2} * kEmitters * kPerThread;
    mt::BatchOptions opts = ManualDrainOpts();
    opts.max_queue_size = 2 * kSmallQueue;
    opts.max_export_batch_size = kSmallQueue;
    opts.drop_policy = mt::DropPolicy::DropOldest;
    mtfk::FakeLogExporter exp;
    mts::DiagnosticsCounters counters;
    std::vector<std::weak_ptr<const mt::Resource>> leaves(kEmitters);
    mts::BatchLogRecordProcessor blp{&exp, MakeResource("gateway"), opts, &counters};

    std::atomic<bool> stop{false};
    std::thread tuner{[&] { RetuneAndFlush(blp, opts, stop); }};
    std::vector<std::thread> emitters;
    for (auto& leaf : leaves)
    {
        emitters.emplace_back([&blp] { EmitN(blp, kPerThread); });
        emitters.emplace_back([&blp, &leaf] { EmitAsLeaf(blp, kPerThread, leaf); });
    }
    std::ranges::for_each(emitters, [](std::thread& emitter) { emitter.join(); });
    stop.store(true);
    tuner.join();
    ASSERT_EQ(blp.Shutdown(kWakeTimeout), mt::Status::Completed);

    const std::uint64_t dropped =
        counters.Snapshot().drop_counters.at(static_cast<std::size_t>(mt::DropReason::QueueFull));
    EXPECT_EQ(TotalRecords(exp) + dropped, kEmitted);
    exp.exported.clear();
    EXPECT_TRUE(std::ranges::all_of(leaves, [](const auto& leaf) { return leaf.expired(); }));
}

}  // namespace
