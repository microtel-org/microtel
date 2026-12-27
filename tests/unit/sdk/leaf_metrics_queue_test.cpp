// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LeafMetricsQueue (docs/leaf-metrics-logs-design.md §4.2): one snapshot per
// (leaf, boot) with the pre-reboot one kept, FIFO for full nodes, the point
// and snapshot caps and their counts, eviction drops, the drain, and closing.

#include "sdk/leaf_metrics_queue.hpp"

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"

#include "fakes/fake_diagnostics_sink.hpp"
#include "sdk/diagnostics_counters.hpp"
#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_table.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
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

std::chrono::system_clock::time_point Ns(std::int64_t ns)
{
    return std::chrono::system_clock::time_point{std::chrono::nanoseconds{ns}};
}

/// A Sum metric whose @p points points all carry @p value.
mti::MetricRecord Sum(std::int64_t value, std::size_t points = 1)
{
    mti::SumData data{
        .temporality = mti::AggregationTemporality::Cumulative, .is_monotonic = true, .points = {}};
    for (std::size_t i = 0; i < points; ++i)
    {
        data.points.push_back(mti::NumberPoint{
            .attributes = {}, .start_time = Ns(1), .time = Ns(2), .value = value, .exemplars = {}});
    }
    return mti::MetricRecord{.name = "m", .description = "", .unit = "", .data = std::move(data)};
}

mts::LeafScopeMetrics Scope(
    std::string name,
    std::vector<mti::MetricRecord> metrics,
    std::shared_ptr<const mt::Resource> resource = std::make_shared<const mt::Resource>())
{
    return mts::LeafScopeMetrics{
        .resource = std::move(resource),
        .scope = mti::InstrumentationScope{.name = std::move(name), .version = "1"},
        .metrics = std::move(metrics)};
}

/// What one leaf sends: the boot it is in and its sequence number there.
struct From
{
    std::string id = "a";
    std::uint64_t epoch = 0;
    std::uint64_t seq = 1;
    std::uint64_t incarnation = 1;
};

mts::LeafMetricsBatch Snapshot(const From& from, std::int64_t value, std::uint32_t points = 1)
{
    return mts::LeafMetricsBatch{.leaf_id = from.id,
                                 .full_node = false,
                                 .boot_epoch = from.epoch,
                                 .seq = from.seq,
                                 .incarnation = from.incarnation,
                                 .scopes = {Scope("leaf", {Sum(value, points)})},
                                 .points = points};
}

mts::LeafMetricsBatch NodePayload(std::int64_t value, std::uint32_t points = 1)
{
    return mts::LeafMetricsBatch{.leaf_id = "node",
                                 .full_node = true,
                                 .scopes = {Scope("node", {Sum(value, points)})},
                                 .points = points};
}

/// The first point's value of each handle, in order.
std::vector<std::int64_t> Values(const std::vector<mti::MetricBatchHandle>& handles)
{
    std::vector<std::int64_t> values;
    values.reserve(handles.size());
    for (const auto& handle : handles)
    {
        const std::span<const mti::MetricRecord> metrics = handle.Metrics();
        const auto& sum = std::get<mti::SumData>(metrics.front().data);
        values.push_back(std::get<std::int64_t>(sum.points.front().value));
    }
    return values;
}

using V = std::vector<std::int64_t>;

class LeafMetricsQueueTest : public ::testing::Test
{
public:
    static constexpr std::uint32_t kMaxPoints = 10;
    static constexpr std::uint32_t kMaxLeaves = 4;

    mtm::FakeDiagnosticsSink sink;
    mts::LeafMetricsQueue queue{
        mts::LeafMetricsQueueLimits{.max_points = kMaxPoints, .max_leaves = kMaxLeaves}, &sink};

    /// Offer @p value as @p from's payload.
    bool Offer(const From& from, std::int64_t value, std::uint32_t points = 1)
    {
        return queue.Offer(Snapshot(from, value, points));
    }

    /// What one collection takes.
    V Drain()
    {
        std::vector<mti::MetricBatchHandle> out;
        queue.DrainInto(out);
        return Values(out);
    }

    [[nodiscard]] std::uint64_t QueueFull() const
    {
        return sink.drop_counters.at(static_cast<std::size_t>(mt::DropReason::QueueFull));
    }

    [[nodiscard]] std::uint64_t PostShutdown() const
    {
        return sink.drop_counters.at(static_cast<std::size_t>(mt::DropReason::PostShutdown));
    }
};

// ---------------------------------------------------------------------------
// Snapshots
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsQueueTest, ANewerPayloadOfTheSameBootReplacesTheSnapshot)
{
    EXPECT_TRUE(Offer({.seq = 1}, 10, 2));
    EXPECT_TRUE(Offer({.seq = 2}, 20, 3));
    EXPECT_EQ(queue.Points(), 3U) << "the replaced snapshot's points are freed";
    EXPECT_EQ(Drain(), (V{20}));
    EXPECT_EQ(QueueFull(), 0U) << "a superseded snapshot is not a drop";
}

TEST_F(LeafMetricsQueueTest, EachLeafHasItsOwnSnapshot)
{
    EXPECT_TRUE(Offer({.id = "a"}, 1));
    EXPECT_TRUE(Offer({.id = "b"}, 2));
    EXPECT_EQ(Drain(), (V{1, 2}));
}

TEST_F(LeafMetricsQueueTest, APayloadOfferedAfterANewerOneIsSuperseded)
{
    EXPECT_TRUE(Offer({.seq = 6}, 60));
    EXPECT_TRUE(Offer({.seq = 5}, 50)) << "taken: the newer one carries all of it";
    EXPECT_EQ(Drain(), (V{60}));
    // And after the newer one was drained: exporting it now would take the
    // cumulative value backwards at the collector.
    EXPECT_TRUE(Offer({.seq = 5}, 50));
    EXPECT_EQ(queue.Points(), 0U);
    EXPECT_EQ(Drain(), V{});
    EXPECT_TRUE(Offer({.seq = 7}, 70));
    EXPECT_EQ(Drain(), (V{70}));
    EXPECT_EQ(QueueFull(), 0U);
}

TEST_F(LeafMetricsQueueTest, ThePreRebootSnapshotIsKeptUntilDrainedAheadOfTheNewBoots)
{
    EXPECT_TRUE(Offer({.epoch = 0, .seq = 9}, 90));
    EXPECT_TRUE(Offer({.epoch = 1, .seq = 1}, 1));
    EXPECT_TRUE(Offer({.epoch = 1, .seq = 2}, 2));
    EXPECT_EQ(Drain(), (V{90, 2}));
    EXPECT_EQ(Drain(), V{}) << "drained once";
    EXPECT_EQ(QueueFull(), 0U);
}

TEST_F(LeafMetricsQueueTest, AThirdBootBeforeACollectionDropsTheOldestSnapshot)
{
    EXPECT_TRUE(Offer({.epoch = 0}, 1, 2));
    EXPECT_TRUE(Offer({.epoch = 1}, 2));
    EXPECT_TRUE(Offer({.epoch = 2}, 3));
    EXPECT_EQ(QueueFull(), 2U) << "counted in points";
    EXPECT_EQ(Drain(), (V{2, 3}));
}

TEST_F(LeafMetricsQueueTest, ABootWhoseSnapshotWasDrainedMakesRoomForTheNextUncounted)
{
    EXPECT_TRUE(Offer({.epoch = 0}, 1));
    EXPECT_TRUE(Offer({.epoch = 1}, 2));
    EXPECT_EQ(Drain(), (V{1, 2}));
    EXPECT_TRUE(Offer({.epoch = 2}, 3));
    EXPECT_TRUE(Offer({.epoch = 3}, 4));
    EXPECT_EQ(Drain(), (V{3, 4}));
    EXPECT_EQ(QueueFull(), 0U);
}

TEST_F(LeafMetricsQueueTest, APreviousBootsPayloadOfferedLateIsHeldAheadOfTheNewBoots)
{
    EXPECT_TRUE(Offer({.epoch = 1}, 1));
    EXPECT_TRUE(Offer({.epoch = 0, .seq = 5}, 50));
    EXPECT_TRUE(Offer({.epoch = 0, .seq = 6}, 60)) << "and replaced in its place";
    EXPECT_EQ(Drain(), (V{60, 1}));
    // Once the new boot's was drained it has nothing to go ahead of.
    EXPECT_TRUE(Offer({.epoch = 0, .seq = 7}, 70));
    EXPECT_EQ(Drain(), (V{70}));
}

TEST_F(LeafMetricsQueueTest, AnInBetweenBootOfferedLateTakesThePreviousSlot)
{
    EXPECT_TRUE(Offer({.epoch = 0}, 1));
    EXPECT_TRUE(Offer({.epoch = 2}, 3));
    EXPECT_TRUE(Offer({.epoch = 1}, 2));
    EXPECT_EQ(QueueFull(), 1U) << "the oldest of the three";
    EXPECT_EQ(Drain(), (V{2, 3}));
}

TEST_F(LeafMetricsQueueTest, ABootOlderThanTheTwoHeldIsDroppedAndCounted)
{
    EXPECT_TRUE(Offer({.epoch = 1}, 1));
    EXPECT_TRUE(Offer({.epoch = 2}, 2));
    EXPECT_FALSE(Offer({.epoch = 0}, 0, 3));
    EXPECT_EQ(QueueFull(), 3U);
    EXPECT_EQ(Drain(), (V{1, 2}));
}

// ---------------------------------------------------------------------------
// Full nodes
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsQueueTest, AFullNodesPayloadsAreKeptInOrderAndNeverCoalesced)
{
    EXPECT_TRUE(queue.Offer(NodePayload(1)));
    EXPECT_TRUE(Offer({.seq = 1}, 10));
    EXPECT_TRUE(queue.Offer(NodePayload(2)));
    EXPECT_TRUE(Offer({.seq = 2}, 20));
    EXPECT_TRUE(queue.Offer(NodePayload(3)));
    EXPECT_EQ(queue.Points(), 4U);
    EXPECT_EQ(Drain(), (V{1, 20, 2, 3}));
}

// ---------------------------------------------------------------------------
// The caps
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsQueueTest, APayloadThatDoesNotFitIsDroppedWholeAndCounted)
{
    EXPECT_TRUE(Offer({.id = "a"}, 1, 6));
    EXPECT_FALSE(Offer({.id = "b"}, 2, 5));
    EXPECT_FALSE(queue.Offer(NodePayload(3, 5)));
    EXPECT_EQ(QueueFull(), 10U);
    EXPECT_TRUE(queue.Offer(NodePayload(4, 4))) << "the cap itself is allowed";
    EXPECT_EQ(queue.Points(), kMaxPoints);
    EXPECT_EQ(Drain(), (V{1, 4}));
    EXPECT_TRUE(Offer({.id = "b", .seq = 2}, 5, kMaxPoints)) << "a drain frees every point";
}

TEST_F(LeafMetricsQueueTest, ReplacingASnapshotFreesItsPointsFirst)
{
    EXPECT_TRUE(Offer({.seq = 1}, 1, kMaxPoints));
    EXPECT_TRUE(Offer({.seq = 2}, 2, kMaxPoints));
    EXPECT_EQ(QueueFull(), 0U);
    EXPECT_EQ(Drain(), (V{2}));
}

TEST_F(LeafMetricsQueueTest, AReplacementThatDoesNotFitLeavesTheSnapshotItWouldReplace)
{
    EXPECT_TRUE(Offer({.seq = 1}, 1, 2));
    EXPECT_FALSE(Offer({.seq = 2}, 2, kMaxPoints + 1));
    EXPECT_EQ(QueueFull(), kMaxPoints + 1);
    EXPECT_EQ(queue.Points(), 2U);
    EXPECT_TRUE(Offer({.seq = 3}, 3, 1)) << "the next payload repairs it";
    EXPECT_EQ(Drain(), (V{3}));
}

TEST_F(LeafMetricsQueueTest, AThirdBootThatDoesNotFitDropsOnlyItself)
{
    EXPECT_TRUE(Offer({.epoch = 0}, 1, 2));
    EXPECT_TRUE(Offer({.epoch = 1}, 2, 2));
    EXPECT_FALSE(Offer({.epoch = 2}, 3, kMaxPoints));
    EXPECT_EQ(QueueFull(), kMaxPoints);
    EXPECT_EQ(Drain(), (V{1, 2}));
}

TEST_F(LeafMetricsQueueTest, AtMostTwiceMaxLeavesSnapshotsAreHeld)
{
    constexpr std::uint32_t kRoomy = 1000;
    mts::LeafMetricsQueue roomy{
        mts::LeafMetricsQueueLimits{.max_points = kRoomy, .max_leaves = kMaxLeaves}, &sink};
    // More leaves than the table bound can only be ones evicted meanwhile.
    for (std::uint32_t i = 0; i < 2 * kMaxLeaves; ++i)
    {
        EXPECT_TRUE(roomy.Offer(Snapshot({.id = "leaf" + std::to_string(i)}, i)));
    }
    EXPECT_FALSE(roomy.Offer(Snapshot({.id = "one-too-many"}, 0)));
    EXPECT_EQ(QueueFull(), 1U);
    EXPECT_TRUE(roomy.Offer(Snapshot({.id = "leaf0", .seq = 2}, 0))) << "a replacement adds none";
    EXPECT_TRUE(roomy.Offer(NodePayload(1))) << "nor does a full node's payload";
}

// A leaf's sequence memory outlives a drain, and however many leaves there
// are, a live leaf's is kept: only eviction forgets it.
TEST_F(LeafMetricsQueueTest, ADrainedLeafsSequenceIsKeptPastMaxLeaves)
{
    for (std::uint32_t i = 0; i < 2 * kMaxLeaves; ++i)
    {
        EXPECT_TRUE(Offer({.id = "leaf" + std::to_string(i), .seq = 5}, i));
    }
    (void)Drain();
    EXPECT_TRUE(Offer({.id = "new", .seq = 5}, 99));
    EXPECT_TRUE(Offer({.id = "leaf0", .seq = 4}, 4)) << "taken, and superseded";
    EXPECT_EQ(queue.Points(), 1U) << "leaf0's seq 5 is still known";
    EXPECT_EQ(Drain(), (V{99}));
}

// The leaves an eviction forgot are what make room: past twice max_leaves
// entries, they go first.
TEST_F(LeafMetricsQueueTest, EvictedLeavesAreForgottenWhenTheMapIsFull)
{
    for (std::uint32_t i = 0; i < 2 * kMaxLeaves; ++i)
    {
        queue.DropLeaf(mts::EvictedLeaf{.id = "gone" + std::to_string(i), .incarnation = 1});
    }
    EXPECT_FALSE(Offer({.id = "gone0", .incarnation = 1}, 1)) << "still remembered";
    EXPECT_TRUE(Offer({.id = "live", .seq = 5}, 2)) << "this insert forgets the evicted";
    EXPECT_TRUE(Offer({.id = "gone0", .incarnation = 1}, 3)) << "forgotten";
    EXPECT_EQ(Drain(), (V{2, 3}));
}

// ---------------------------------------------------------------------------
// Eviction
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsQueueTest, EvictingALeafDropsItsSnapshotsAndCountsTheirPoints)
{
    EXPECT_TRUE(Offer({.id = "a", .epoch = 0}, 1, 2));
    EXPECT_TRUE(Offer({.id = "a", .epoch = 1}, 2, 3));
    EXPECT_TRUE(Offer({.id = "b"}, 3));
    EXPECT_TRUE(queue.Offer(NodePayload(4)));
    queue.DropLeaf(mts::EvictedLeaf{.id = "a", .incarnation = 1});
    EXPECT_EQ(QueueFull(), 5U);
    EXPECT_EQ(queue.Points(), 2U);
    EXPECT_EQ(Drain(), (V{3, 4}));
    queue.DropLeaf(mts::EvictedLeaf{.id = "a", .incarnation = 1});
    queue.DropLeaf(mts::EvictedLeaf{.id = "b", .incarnation = 1});
    EXPECT_EQ(QueueFull(), 5U) << "nothing undrained, nothing to drop";
    EXPECT_TRUE(Offer({.id = "b", .seq = 1, .incarnation = 2}, 5)) << "b is met afresh";
    EXPECT_EQ(Drain(), (V{5}));
}

// The notice of an eviction can arrive after the leaf has sent again: its new
// entry's snapshot is not the evicted one's.
TEST_F(LeafMetricsQueueTest, AnEvictionNeverDropsALaterIncarnationsSnapshot)
{
    EXPECT_TRUE(Offer({.epoch = 3, .seq = 9, .incarnation = 1}, 1, 2));
    EXPECT_TRUE(Offer({.epoch = 0, .seq = 1, .incarnation = 2}, 2));
    queue.DropLeaf(mts::EvictedLeaf{.id = "a", .incarnation = 1});
    EXPECT_EQ(QueueFull(), 2U);
    EXPECT_EQ(Drain(), (V{2}));
    EXPECT_TRUE(Offer({.epoch = 0, .seq = 1, .incarnation = 2}, 2));
    EXPECT_EQ(Drain(), V{}) << "its sequence is still known";
}

// The race of design §4.2: a payload accepted by an incarnation of a leaf, then
// the leaf evicted, the eviction notice delivered, and only then the payload
// offered. Held now, it would be exported after the leaf's next incarnation's.
TEST_F(LeafMetricsQueueTest, APayloadOfAnEvictedIncarnationOfferedLateIsRefused)
{
    queue.DropLeaf(mts::EvictedLeaf{.id = "a", .incarnation = 1});
    EXPECT_FALSE(Offer({.id = "a", .seq = 7, .incarnation = 1}, 70, 2));
    EXPECT_EQ(QueueFull(), 2U);
    EXPECT_TRUE(Offer({.id = "a", .seq = 1, .incarnation = 2}, 1));
    EXPECT_EQ(Drain(), (V{1}));
}

TEST_F(LeafMetricsQueueTest, APayloadOfAnOlderIncarnationThanOneSeenIsRefused)
{
    EXPECT_TRUE(Offer({.id = "a", .seq = 1, .incarnation = 3}, 1));
    EXPECT_FALSE(Offer({.id = "a", .seq = 9, .incarnation = 2}, 9));
    EXPECT_EQ(QueueFull(), 1U);
    (void)Drain();
    EXPECT_FALSE(Offer({.id = "a", .seq = 9, .incarnation = 2}, 9)) << "and after a drain";
    EXPECT_EQ(Drain(), V{});
}

// A batch of no point is nothing to hold (the receiver never offers one).
TEST_F(LeafMetricsQueueTest, AnOfferOfNoPointHoldsNothing)
{
    EXPECT_TRUE(Offer({.id = "a", .seq = 1}, 1, 0));
    EXPECT_TRUE(queue.Offer(NodePayload(2, 0)));
    EXPECT_EQ(queue.Points(), 0U);
    std::vector<mti::MetricBatchHandle> out;
    queue.DrainInto(out);
    EXPECT_TRUE(out.empty());
    EXPECT_TRUE(Offer({.id = "a", .seq = 1}, 3)) << "and its seq was not taken as seen";
    EXPECT_EQ(Drain(), (V{3}));
}

// ---------------------------------------------------------------------------
// The drain
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsQueueTest, ADrainHandsOverEachScopeWithItsResourceAndPointsAsOffered)
{
    auto batch = Snapshot({.id = "a"}, 7);
    const auto resource = std::make_shared<const mt::Resource>(
        std::vector<mt::KeyValue>{{.key = "device.id", .value = std::string{"a"}}});
    const auto other = std::make_shared<const mt::Resource>();
    batch.scopes.front().resource = resource;
    batch.scopes.push_back(Scope("second", {Sum(8), Sum(9)}, other));
    batch.points = 3;
    EXPECT_TRUE(queue.Offer(std::move(batch)));

    std::vector<mti::MetricBatchHandle> out;
    out.emplace_back();
    queue.DrainInto(out);
    ASSERT_EQ(out.size(), 3U) << "appended to what was there";
    EXPECT_EQ(&out[1].ResourceRef(), resource.get());
    EXPECT_EQ(&out[2].ResourceRef(), other.get());
    EXPECT_EQ(out[1].Scope().name, "leaf");
    EXPECT_EQ(out[2].Scope().name, "second");
    EXPECT_EQ(out[2].Scope().version, "1");
    ASSERT_EQ(out[2].Metrics().size(), 2U);
    const std::span<const mti::MetricRecord> metrics = out[1].Metrics();
    const auto& sum = std::get<mti::SumData>(metrics.front().data);
    EXPECT_EQ(sum.temporality, mti::AggregationTemporality::Cumulative);
    EXPECT_TRUE(sum.is_monotonic);
    EXPECT_EQ(sum.points.front().start_time, Ns(1));
    EXPECT_EQ(sum.points.front().time, Ns(2));
    EXPECT_EQ(queue.Points(), 0U);
}

// ---------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsQueueTest, AClosedQueueRefusesAndCountsButKeepsWhatItHolds)
{
    EXPECT_TRUE(Offer({.id = "a"}, 1));
    queue.Close();
    EXPECT_FALSE(Offer({.id = "a", .seq = 2}, 2, 3));
    EXPECT_FALSE(queue.Offer(NodePayload(3, 4)));
    EXPECT_EQ(PostShutdown(), 7U);
    EXPECT_EQ(QueueFull(), 0U);
    EXPECT_EQ(Drain(), (V{1}));
}

TEST_F(LeafMetricsQueueTest, DiscardingWhatRemainsCountsItsPoints)
{
    EXPECT_TRUE(Offer({.id = "a"}, 1, 2));
    EXPECT_TRUE(queue.Offer(NodePayload(2, 3)));
    queue.Close();
    queue.DiscardRemaining();
    EXPECT_EQ(PostShutdown(), 5U);
    EXPECT_EQ(queue.Points(), 0U);
    EXPECT_EQ(Drain(), V{});
    queue.DiscardRemaining();
    EXPECT_EQ(PostShutdown(), 5U);
}

TEST_F(LeafMetricsQueueTest, WithNoDiagnosticsSinkNothingIsCounted)
{
    mts::LeafMetricsQueue uncounted{mts::LeafMetricsQueueLimits{.max_points = 1, .max_leaves = 1},
                                    nullptr};
    EXPECT_FALSE(uncounted.Offer(NodePayload(1, 2)));
}

// ---------------------------------------------------------------------------
// Concurrency (TSAN)
// ---------------------------------------------------------------------------

constexpr int kOffersPerThread = 2000;

/// Offer `kOffersPerThread` one-point node payloads; how many were taken.
void OfferNodePayloads(mts::LeafMetricsQueue& queue, std::atomic<std::uint64_t>& taken)
{
    for (int i = 0; i < kOffersPerThread; ++i)
    {
        taken.fetch_add(queue.Offer(NodePayload(i)) ? 1U : 0U);
    }
}

/// Offer a leaf's snapshots, with evictions of another entry of it between
/// them and of its own at the end.
void OfferAndEvictLeaf(mts::LeafMetricsQueue& queue)
{
    for (int i = 1; i <= kOffersPerThread; ++i)
    {
        (void)queue.Offer(Snapshot({.id = "leaf", .seq = static_cast<std::uint64_t>(i)}, i));
        queue.DropLeaf(mts::EvictedLeaf{.id = "leaf", .incarnation = 0});
    }
    queue.DropLeaf(mts::EvictedLeaf{.id = "leaf", .incarnation = 1});
}

/// Drain until @p done; how many node payloads came out.
std::uint64_t DrainUntil(mts::LeafMetricsQueue& queue, const std::atomic<bool>& done)
{
    std::uint64_t nodes = 0;
    while (!done.load())
    {
        std::vector<mti::MetricBatchHandle> out;
        queue.DrainInto(out);
        nodes += static_cast<std::uint64_t>(std::ranges::count_if(
            out, [](const auto& handle) { return handle.Scope().name == "node"; }));
    }
    return nodes;
}

// Every full node's point taken is drained, or discarded once the queue is
// closed, whatever the interleaving with a leaf's offers and evictions.
TEST(LeafMetricsQueueConcurrencyTest, OffersEvictionsAndDrainsBalance)
{
    constexpr std::size_t kOfferers = 4;
    mts::DiagnosticsCounters counters;
    mts::LeafMetricsQueue queue{mts::LeafMetricsQueueLimits{.max_points = 64, .max_leaves = 4},
                                &counters};
    std::atomic<std::uint64_t> taken{0};
    std::atomic<bool> done{false};
    std::uint64_t drained = 0;

    std::thread drainer{[&] { drained = DrainUntil(queue, done); }};
    std::vector<std::thread> threads;
    threads.reserve(kOfferers + 1);
    for (std::size_t t = 0; t < kOfferers; ++t)
    {
        threads.emplace_back([&] { OfferNodePayloads(queue, taken); });
    }
    threads.emplace_back([&] { OfferAndEvictLeaf(queue); });
    for (auto& t : threads)
    {
        t.join();
    }
    queue.Close();
    done.store(true);
    drainer.join();
    queue.DiscardRemaining();

    EXPECT_EQ(queue.Points(), 0U);
    const auto drops = counters.Snapshot().drop_counters;
    // The leaf's snapshots were dropped with its last eviction, so what was
    // discarded is full nodes' points alone.
    EXPECT_EQ(drained + drops.at(static_cast<std::size_t>(mt::DropReason::PostShutdown)),
              taken.load());
    EXPECT_GE(drops.at(static_cast<std::size_t>(mt::DropReason::QueueFull)),
              (kOfferers * kOffersPerThread) - taken.load());
}

}  // namespace
