// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LeafTable: the receiver's bounded cache of resolved leaf Resources
// (docs/leaf-concentrator-design.md §4.5). LRU eviction, re-resolution when a
// leaf's declared Resource changes, and the "second insert is discarded" race
// rule of §3.5; the per-leaf settings and boot anchor, and idle-timeout
// eviction.

#include "sdk/leaf_table.hpp"

#include "microtel/leaf_receiver.hpp"
#include "microtel/resource.hpp"

#include "sdk/leaf_boot.hpp"
#include "sdk/leaf_time.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace mt = microtel;
namespace mts = microtel::sdk;

namespace
{

std::shared_ptr<const mt::Resource> NewResource()
{
    return std::make_shared<const mt::Resource>();
}

}  // namespace

TEST(LeafTableTest, FindMissesAnUnknownLeaf)
{
    mts::LeafTable table{4};
    EXPECT_EQ(table.Find("a", 1), nullptr);
    EXPECT_EQ(table.Size(), 0U);
}

TEST(LeafTableTest, FindHitsWithTheSameDeclaredHashOnly)
{
    mts::LeafTable table{4};
    const auto r = NewResource();
    EXPECT_EQ(table.Insert("a", 1, r), r);

    EXPECT_EQ(table.Find("a", 1), r);
    EXPECT_EQ(table.Find("a", 2), nullptr) << "a changed declared Resource is resolved again";
}

TEST(LeafTableTest, InsertWithANewHashReplacesTheEntry)
{
    mts::LeafTable table{4};
    const auto old_r = NewResource();
    const auto new_r = NewResource();
    (void)table.Insert("a", 1, old_r);

    EXPECT_EQ(table.Insert("a", 2, new_r), new_r);
    EXPECT_EQ(table.Find("a", 2), new_r);
    EXPECT_EQ(table.Size(), 1U);
    EXPECT_EQ(table.Evicted(), 0U) << "a replacement is not an eviction";
}

TEST(LeafTableTest, ASecondInsertOfTheSameLeafAndHashIsDiscarded)
{
    mts::LeafTable table{4};
    const auto first = NewResource();
    const auto second = NewResource();
    (void)table.Insert("a", 1, first);

    EXPECT_EQ(table.Insert("a", 1, second), first)
        << "two threads that raced on a new leaf end up sharing the first Resource";
}

TEST(LeafTableTest, EvictsTheLeastRecentlySeenWhenFull)
{
    mts::LeafTable table{2};
    const auto a = NewResource();
    const auto b = NewResource();
    const auto c = NewResource();
    (void)table.Insert("a", 1, a);
    (void)table.Insert("b", 1, b);
    ASSERT_EQ(table.Find("a", 1), a);  // a is now the most recent

    (void)table.Insert("c", 1, c);

    EXPECT_EQ(table.Size(), 2U);
    EXPECT_EQ(table.Evicted(), 1U);
    EXPECT_EQ(table.Find("b", 1), nullptr);
    EXPECT_EQ(table.Find("a", 1), a);
    EXPECT_EQ(table.Find("c", 1), c);
}

TEST(LeafTableTest, AnEvictedResourceStaysAliveForWhoeverHoldsIt)
{
    mts::LeafTable table{1};
    auto held = table.Insert("a", 1, NewResource());
    (void)table.Insert("b", 1, NewResource());

    EXPECT_EQ(table.Find("a", 1), nullptr);
    ASSERT_NE(held, nullptr);
    EXPECT_TRUE(held->Attributes().empty()) << "a queued record keeps its Resource after eviction";
}

namespace
{

using Clock = mts::LeafTable::TimePoint;

Clock At(int seconds)
{
    return Clock{std::chrono::seconds{seconds}};
}

/// A boot-relative trace payload's sample for @p id's anchor: no boot_id, so
/// it changes no boot state, only adds the sample.
std::int64_t Sample(mts::LeafTable& table, std::string_view id, std::int64_t offset)
{
    constexpr std::int64_t kWindow = 10;
    return table
        .ObserveBoot(id,
                     mts::BootObservation{.signal = mt::LeafSignal::Traces,
                                          .boot_id = std::nullopt,
                                          .seq = 0,
                                          .encode_time = std::nullopt,
                                          .uptime = std::nullopt},
                     std::nullopt,
                     mts::AnchorSample{.offset = offset, .at = 0, .window = kWindow},
                     At(0))
        .anchor.value_or(-1);
}

std::shared_ptr<const mts::LeafSettings> NewSettings()
{
    return std::make_shared<const mts::LeafSettings>(
        mts::LeafSettings{.configured = true, .time_mode = std::nullopt, .resource = {}});
}

}  // namespace

TEST(LeafTableTest, SettingsMissUntilAdoptedAndTheFirstAdoptionWins)
{
    mts::LeafTable table{4};
    EXPECT_EQ(table.Settings("a", At(0)), nullptr);
    const auto first = NewSettings();
    const auto second = NewSettings();

    EXPECT_EQ(table.AdoptSettings("a", first, At(0)), first);
    EXPECT_EQ(table.AdoptSettings("a", second, At(0)), first)
        << "two threads that raced on a new leaf share the first answer";
    EXPECT_EQ(table.Settings("a", At(0)), first);
    EXPECT_EQ(table.Size(), 1U);
}

TEST(LeafTableTest, AnEntryHoldsSettingsResourceAndAnchorTogether)
{
    mts::LeafTable table{4};
    const auto settings = NewSettings();
    const auto resource = NewResource();
    (void)table.AdoptSettings("a", settings, At(0));
    (void)table.Insert("a", 1, resource, At(0));
    (void)Sample(table, "a", 5);

    EXPECT_EQ(table.Size(), 1U);
    EXPECT_EQ(table.Settings("a", At(0)), settings);
    EXPECT_EQ(table.Find("a", 1, At(0)), resource);
}

// Lookup: a payload's settings and its first Resource under one acquisition
// of the table's lock (phase 2.5), with what Settings and Find each return.

TEST(LeafTableTest, LookupMissesAnUnknownLeafAndInsertsNothing)
{
    mts::LeafTable table{4};
    const mts::LeafHit hit = table.Lookup("a", 1, At(0));
    EXPECT_EQ(hit.settings, nullptr);
    EXPECT_EQ(hit.resource, nullptr);
    EXPECT_EQ(table.Size(), 0U);
}

TEST(LeafTableTest, LookupReturnsSettingsAndTheResourceForTheSameDeclaredHash)
{
    mts::LeafTable table{4};
    const auto settings = NewSettings();
    const auto resource = NewResource();
    (void)table.AdoptSettings("a", settings, At(0));
    (void)table.Insert("a", 1, resource, At(0));

    const mts::LeafHit same = table.Lookup("a", 1, At(0));
    EXPECT_EQ(same.settings, settings);
    EXPECT_EQ(same.resource, resource);

    const mts::LeafHit changed = table.Lookup("a", 2, At(0));
    EXPECT_EQ(changed.settings, settings) << "the settings do not depend on the declaration";
    EXPECT_EQ(changed.resource, nullptr) << "a changed declared Resource is resolved again";
}

TEST(LeafTableTest, LookupReturnsAResourceCachedWithoutSettings)
{
    // An entry inserted for its Resource after its settings were evicted.
    mts::LeafTable table{4};
    const auto resource = NewResource();
    (void)table.Insert("a", 1, resource, At(0));

    const mts::LeafHit hit = table.Lookup("a", 1, At(0));
    EXPECT_EQ(hit.settings, nullptr);
    EXPECT_EQ(hit.resource, resource) << "as Find would return it";
}

TEST(LeafTableTest, LookupMarksTheEntryMostRecentlySeen)
{
    mts::LeafTable table{2};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    (void)table.AdoptSettings("b", NewSettings(), At(10));
    ASSERT_NE(table.Lookup("a", 0, At(20)).settings, nullptr);  // a is now the most recent

    (void)table.AdoptSettings("c", NewSettings(), At(30));
    EXPECT_EQ(table.Evicted(), 1U);
    EXPECT_EQ(table.Settings("b", At(30)), nullptr) << "b was the least recently seen";
    EXPECT_NE(table.Settings("a", At(30)), nullptr);
}

TEST(LeafTableTest, LookupResetsTheIdleClock)
{
    mts::LeafTable table{8, std::chrono::seconds{60}};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    ASSERT_NE(table.Lookup("a", 0, At(50)).settings, nullptr);

    (void)table.AdoptSettings("b", NewSettings(), At(100));
    EXPECT_EQ(table.Evicted(), 0U) << "a was seen at 50 s, so it is 50 s idle, not 100 s";
    EXPECT_EQ(table.Size(), 2U);
}

TEST(LeafTableTest, AResourceInsertIntoAnEntryWithNoResourceIsKeptWhateverTheHash)
{
    mts::LeafTable table{4};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    const auto r = NewResource();

    EXPECT_EQ(table.Insert("a", 0, r, At(0)), r)
        << "an entry created for settings has no Resource yet, even though its hash is 0";
}

TEST(LeafTableTest, TheBootAnchorLivesInTheEntryAndGoesWithIt)
{
    mts::LeafTable table{1};
    EXPECT_EQ(Sample(table, "a", 100), 100);
    EXPECT_EQ(Sample(table, "a", 100), 100);
    EXPECT_EQ(Sample(table, "a", 50), 100) << "one low sample is not enough";
    (void)Sample(table, "b", 1);  // evicts a

    EXPECT_EQ(Sample(table, "a", 70), 70) << "a new entry anchors on its own first sample";
    EXPECT_EQ(table.Evicted(), 2U);
}

// The boot and sequence state of design §4.3 (leaf-metrics-logs-design.md)
// lives in the entry too, and eviction loses it: an entry that held a cached
// metrics start counts metric_starts_remapped when it goes.
namespace
{

mts::BootObservation MetricsSeq(std::uint64_t seq)
{
    return mts::BootObservation{.signal = mt::LeafSignal::Metrics,
                                .boot_id = std::nullopt,
                                .seq = seq,
                                .encode_time = std::nullopt,
                                .uptime = std::nullopt};
}

}  // namespace

TEST(LeafTableTest, TheBootStateLivesInTheEntryAndInsertsOne)
{
    mts::LeafTable table{4};
    const auto first = table.ObserveBoot("a", MetricsSeq(1), 1000, std::nullopt, At(0)).decision;
    EXPECT_EQ(table.Size(), 1U) << "a leaf the table did not hold gets an entry";
    EXPECT_EQ(first.metric_start, 1000);
    const auto second = table.ObserveBoot("a", MetricsSeq(3), 2000, std::nullopt, At(1)).decision;
    EXPECT_EQ(second.lost, 1U);
    EXPECT_EQ(second.metric_start, 1000);
    EXPECT_EQ(table.ObserveBoot("a", MetricsSeq(3), 2000, std::nullopt, At(2)).decision.verdict,
              mts::BootVerdict::Duplicate);
}

TEST(LeafTableTest, EvictingAnEntryWithACachedStartCountsARemap)
{
    mts::LeafTable table{1};
    (void)table.ObserveBoot("a", MetricsSeq(1), 1000, std::nullopt, At(0)).decision;
    EXPECT_EQ(table.StartsRemapped(), 0U);

    (void)table.ObserveBoot("b", MetricsSeq(1), std::nullopt, std::nullopt, At(1));  // evicts a
    EXPECT_EQ(table.StartsRemapped(), 1U);

    (void)table.AdoptSettings("c", NewSettings(), At(2));  // evicts b, which had no start
    EXPECT_EQ(table.StartsRemapped(), 1U);

    const auto again = table.ObserveBoot("a", MetricsSeq(9), 5000, std::nullopt, At(3)).decision;
    EXPECT_FALSE(again.rebooted) << "a new entry starts its first epoch";
    EXPECT_EQ(again.lost, 0U);
    EXPECT_EQ(again.metric_start, 5000) << "and its own start";
}

TEST(LeafTableTest, IdleEvictionOfAnEntryWithACachedStartCountsARemap)
{
    mts::LeafTable table{8, std::chrono::seconds{60}};
    (void)table.ObserveBoot("a", MetricsSeq(1), 1000, std::nullopt, At(0)).decision;
    (void)table.AdoptSettings("b", NewSettings(), At(100));
    EXPECT_EQ(table.StartsRemapped(), 1U);
}

// What the metrics queue needs to drop an evicted leaf's snapshots (design
// §4.2): which leaf went, and which of its entries, so one that comes back
// meanwhile keeps the snapshots of its new entry.
TEST(LeafTableTest, AnEvictionForRoomIsReportedWithTheEntrysIncarnation)
{
    mts::LeafTable table{1};
    const auto first = table.ObserveBoot("a", MetricsSeq(1), std::nullopt, std::nullopt, At(0));
    EXPECT_NE(first.incarnation, 0U);

    std::vector<mts::EvictedLeaf> evicted;
    (void)table.AdoptSettings("b", NewSettings(), At(1), &evicted);
    ASSERT_EQ(evicted.size(), 1U);
    EXPECT_EQ(evicted.front().id, "a");
    EXPECT_EQ(evicted.front().incarnation, first.incarnation);

    evicted.clear();
    const auto again =
        table.ObserveBoot("a", MetricsSeq(2), std::nullopt, std::nullopt, At(2), &evicted);
    ASSERT_EQ(evicted.size(), 1U);
    EXPECT_EQ(evicted.front().id, "b");
    EXPECT_GT(again.incarnation, first.incarnation) << "a new entry is a later incarnation";
    const auto same = table.ObserveBoot("a", MetricsSeq(3), std::nullopt, std::nullopt, At(3));
    EXPECT_EQ(same.incarnation, again.incarnation) << "and keeps it while it lives";
}

TEST(LeafTableTest, EveryIdleEvictionIsReported)
{
    mts::LeafTable table{8, std::chrono::seconds{60}};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    (void)table.AdoptSettings("b", NewSettings(), At(1));
    std::vector<mts::EvictedLeaf> evicted;
    (void)table.Insert("c", 1, NewResource(), At(100), &evicted);
    ASSERT_EQ(evicted.size(), 2U);
    EXPECT_EQ(evicted[0].id, "a");
    EXPECT_EQ(evicted[1].id, "b");
}

// The anchor follows the boot epoch, not the wire boot_id: a reboot decided
// from the sequence alone discards the old boot's samples, and a payload that
// is not accepted adds none.
TEST(LeafTableTest, TheAnchorStartsAfreshOnEveryRebootAndTakesOnlyAcceptedSamples)
{
    mts::LeafTable table{4};
    const mts::AnchorSample old_boot{.offset = 100, .at = 0, .window = 10};
    (void)table.ObserveBoot("a", MetricsSeq(1), std::nullopt, old_boot, At(0));
    (void)table.ObserveBoot("a", MetricsSeq(2), std::nullopt, old_boot, At(0));

    const auto duplicate = table.ObserveBoot("a",
                                             MetricsSeq(2),
                                             std::nullopt,
                                             mts::AnchorSample{.offset = 1, .at = 0, .window = 10},
                                             At(0));
    EXPECT_EQ(duplicate.decision.verdict, mts::BootVerdict::Duplicate);
    EXPECT_FALSE(duplicate.anchor.has_value());

    // A second seq 1 with no encode time: a reboot without any boot_id.
    const auto reboot = table.ObserveBoot("a",
                                          MetricsSeq(1),
                                          std::nullopt,
                                          mts::AnchorSample{.offset = 7, .at = 0, .window = 10},
                                          At(0));
    ASSERT_TRUE(reboot.decision.rebooted);
    EXPECT_EQ(reboot.anchor, 7) << "the new boot's own first sample, none of the old boot's";
}

mts::BootObservation LogsSeq(std::uint64_t seq)
{
    auto o = MetricsSeq(seq);
    o.signal = mt::LeafSignal::Logs;
    return o;
}

TEST(LeafTableTest, ALateLogsPayloadUsesTheAnchorAndAddsNoSample)
{
    mts::LeafTable table{4};
    const auto sample = [](std::int64_t offset)
    { return mts::AnchorSample{.offset = offset, .at = 0, .window = 10}; };
    (void)table.ObserveBoot("a", LogsSeq(1), std::nullopt, sample(100), At(0));
    EXPECT_EQ(table.ObserveBoot("a", LogsSeq(4), std::nullopt, sample(101), At(0)).anchor, 101);
    const auto late = table.ObserveBoot("a", LogsSeq(2), std::nullopt, sample(1), At(0));
    ASSERT_TRUE(late.decision.late);
    EXPECT_EQ(late.anchor, 101) << "the anchor as it stands";
    // With 1 among the samples the second-smallest would now be 100.
    EXPECT_EQ(table.ObserveBoot("a", LogsSeq(5), std::nullopt, sample(200), At(0)).anchor, 101);
}

TEST(LeafTableTest, ALateLogsPayloadWithNoAnchorToUseHasNone)
{
    mts::LeafTable table{4};
    (void)table.ObserveBoot("a", LogsSeq(3), std::nullopt, std::nullopt, At(0));
    const auto late = table.ObserveBoot("a",
                                        LogsSeq(2),
                                        std::nullopt,
                                        mts::AnchorSample{.offset = 1, .at = 0, .window = 10},
                                        At(0));
    ASSERT_TRUE(late.decision.late);
    EXPECT_FALSE(late.anchor.has_value());
}

// An offered Resource is cached as Insert would, but only with its payload.
TEST(LeafTableTest, AnOfferedResourceIsCachedOnlyWhenThePayloadIsAccepted)
{
    mts::LeafTable table{4};
    const mts::ResourceOffer first{.declared_hash = 1, .resource = NewResource()};
    const mts::ResourceOffer second{.declared_hash = 2, .resource = NewResource()};
    const auto accepted =
        table.ObserveBoot("a", MetricsSeq(1), std::nullopt, std::nullopt, At(0), nullptr, &first);
    EXPECT_EQ(accepted.resource, first.resource);
    EXPECT_EQ(
        table.ObserveBoot("a", MetricsSeq(2), std::nullopt, std::nullopt, At(0), nullptr, &second)
            .resource,
        second.resource)
        << "a changed declaration replaces it";
    const auto repeat =
        table.ObserveBoot("a", MetricsSeq(2), std::nullopt, std::nullopt, At(0), nullptr, &first);
    EXPECT_EQ(repeat.decision.verdict, mts::BootVerdict::Duplicate);
    EXPECT_EQ(repeat.resource, nullptr);
    EXPECT_EQ(table.Find("a", 2, At(0)), second.resource) << "the cached one stays";

    const mts::ResourceOffer same{.declared_hash = 2, .resource = NewResource()};
    EXPECT_EQ(
        table.ObserveBoot("a", MetricsSeq(3), std::nullopt, std::nullopt, At(0), nullptr, &same)
            .resource,
        second.resource)
        << "the first of one declaration is kept";
}

TEST(LeafTableTest, CacheKeepsAResourceOnlyForALeafStillInTheTable)
{
    mts::LeafTable table{1};
    const mts::ResourceOffer first{.declared_hash = 1, .resource = NewResource()};
    EXPECT_EQ(table.Cache("a", first, At(0)), first.resource);
    EXPECT_EQ(table.Size(), 0U) << "no entry is made, so none is evicted";

    (void)table.Insert("a", 1, first.resource, At(0));
    const mts::ResourceOffer again{.declared_hash = 1, .resource = NewResource()};
    EXPECT_EQ(table.Cache("a", again, At(0)), first.resource) << "as Insert: the first is kept";
    const mts::ResourceOffer changed{.declared_hash = 2, .resource = NewResource()};
    EXPECT_EQ(table.Cache("a", changed, At(0)), changed.resource);
    EXPECT_EQ(table.Find("a", 2, At(0)), changed.resource);
}

TEST(LeafTableTest, IdleEntriesAreEvictedOnInsertOnly)
{
    mts::LeafTable table{8, std::chrono::seconds{60}};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    (void)table.AdoptSettings("b", NewSettings(), At(30));

    EXPECT_NE(table.Settings("b", At(100)), nullptr) << "a lookup does not evict";
    EXPECT_EQ(table.Size(), 2U);

    (void)table.AdoptSettings("c", NewSettings(), At(100));

    EXPECT_EQ(table.Size(), 2U) << "a (idle 100 s) went; b was seen at 100 s";
    EXPECT_EQ(table.Evicted(), 1U);
    EXPECT_EQ(table.Settings("a", At(100)), nullptr);
}

TEST(LeafTableTest, AnEntryIdleForExactlyTheTimeoutIsKept)
{
    mts::LeafTable table{8, std::chrono::seconds{60}};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    (void)table.AdoptSettings("b", NewSettings(), At(60));
    EXPECT_EQ(table.Size(), 2U);
    (void)table.AdoptSettings("c", NewSettings(), At(61));
    EXPECT_EQ(table.Size(), 2U);
    EXPECT_EQ(table.Settings("a", At(61)), nullptr);
}

TEST(LeafTableTest, AZeroIdleTimeoutNeverEvictsForIdleness)
{
    mts::LeafTable table{8};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    (void)table.AdoptSettings("b", NewSettings(), At(1'000'000));
    EXPECT_EQ(table.Size(), 2U);
    EXPECT_EQ(table.Evicted(), 0U);
}

TEST(LeafTableTest, IdleEvictionRunsBeforeTheCapacityCheck)
{
    mts::LeafTable table{2, std::chrono::seconds{60}};
    (void)table.AdoptSettings("a", NewSettings(), At(0));
    (void)table.AdoptSettings("b", NewSettings(), At(50));

    (void)table.AdoptSettings("c", NewSettings(), At(100));

    EXPECT_EQ(table.Evicted(), 1U) << "only the idle a went, so b is not evicted for room";
    EXPECT_NE(table.Settings("b", At(100)), nullptr);
}

// ---------------------------------------------------------------------------
// UnknownLeafCache: negative settings answers, kept apart from the table so
// they can never evict a leaf the receiver accepts (issue #343)
// ---------------------------------------------------------------------------

TEST(UnknownLeafCacheTest, MissesUntilInsertedAndHitsWithinTheTtl)
{
    mts::UnknownLeafCache cache{4, std::chrono::seconds{60}};
    EXPECT_FALSE(cache.Contains("a", At(0)));

    cache.Insert("a", At(0));

    EXPECT_TRUE(cache.Contains("a", At(60))) << "an answer exactly the TTL old is still used";
    EXPECT_EQ(cache.Size(), 1U);
}

TEST(UnknownLeafCacheTest, AnAnswerOlderThanTheTtlIsForgotten)
{
    mts::UnknownLeafCache cache{4, std::chrono::seconds{60}};
    cache.Insert("a", At(0));

    EXPECT_FALSE(cache.Contains("a", At(61)));
    EXPECT_EQ(cache.Size(), 0U) << "the expired answer is dropped, not just skipped";
}

TEST(UnknownLeafCacheTest, AHitDoesNotExtendTheTtl)
{
    mts::UnknownLeafCache cache{4, std::chrono::seconds{60}};
    cache.Insert("a", At(0));
    ASSERT_TRUE(cache.Contains("a", At(50)));

    EXPECT_FALSE(cache.Contains("a", At(61)))
        << "a leaf that keeps sending is still asked about again once per TTL";
}

TEST(UnknownLeafCacheTest, WhenFullTheOldestAnswerGoes)
{
    mts::UnknownLeafCache cache{2, std::chrono::seconds{60}};
    cache.Insert("a", At(0));
    cache.Insert("b", At(1));
    ASSERT_TRUE(cache.Contains("a", At(2)));

    cache.Insert("c", At(2));

    EXPECT_EQ(cache.Size(), 2U);
    EXPECT_FALSE(cache.Contains("a", At(2)));
    EXPECT_TRUE(cache.Contains("b", At(2)));
    EXPECT_TRUE(cache.Contains("c", At(2)));
}

TEST(UnknownLeafCacheTest, ExpiredAnswersMakeRoomBeforeALiveOneIsEvicted)
{
    mts::UnknownLeafCache cache{2, std::chrono::seconds{60}};
    cache.Insert("a", At(0));
    cache.Insert("b", At(50));

    cache.Insert("c", At(100));

    EXPECT_TRUE(cache.Contains("b", At(100)));
    EXPECT_TRUE(cache.Contains("c", At(100)));
}

TEST(UnknownLeafCacheTest, ASecondInsertOfTheSameIdKeepsOneAnswer)
{
    mts::UnknownLeafCache cache{4, std::chrono::seconds{60}};
    cache.Insert("a", At(0));
    cache.Insert("a", At(10));

    EXPECT_EQ(cache.Size(), 1U);
    EXPECT_FALSE(cache.Contains("a", At(61))) << "the first answer's age governs";
}

TEST(UnknownLeafCacheTest, AZeroCapacityIsRaisedToOne)
{
    mts::UnknownLeafCache cache{0, std::chrono::seconds{60}};
    cache.Insert("a", At(0));
    EXPECT_TRUE(cache.Contains("a", At(0)));
}
