// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LeafBootState: a leaf's boot epoch, sequence numbers and cached metrics
// start (docs/leaf-metrics-logs-design.md §4.3; ICP 0050 Decisions 2-3).

#include "sdk/leaf_boot.hpp"

#include "microtel/leaf_receiver.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

namespace mt = microtel;
namespace mts = microtel::sdk;

namespace
{

constexpr std::int64_t kSecond = 1'000'000'000;

mts::BootObservation Metrics(std::uint64_t seq,
                             std::optional<std::int64_t> boot_id = std::nullopt,
                             std::optional<std::int64_t> encode_time = std::nullopt)
{
    return mts::BootObservation{.signal = mt::LeafSignal::Metrics,
                                .boot_id = boot_id,
                                .seq = seq,
                                .encode_time = encode_time,
                                .uptime = std::nullopt};
}

mts::BootObservation Logs(std::uint64_t seq,
                          std::optional<std::int64_t> boot_id = std::nullopt,
                          std::optional<std::int64_t> encode_time = std::nullopt)
{
    auto o = Metrics(seq, boot_id, encode_time);
    o.signal = mt::LeafSignal::Logs;
    return o;
}

mts::BootObservation Uptime(std::uint64_t seq, std::int64_t uptime)
{
    return mts::BootObservation{.signal = mt::LeafSignal::Metrics,
                                .boot_id = std::nullopt,
                                .seq = seq,
                                .encode_time = uptime,
                                .uptime = uptime};
}

mts::BootObservation Trace(std::optional<std::int64_t> boot_id)
{
    return mts::BootObservation{.signal = mt::LeafSignal::Traces,
                                .boot_id = boot_id,
                                .seq = 0,
                                .encode_time = std::nullopt,
                                .uptime = std::nullopt};
}

mts::BootDecision See(mts::LeafBootState& state,
                      const mts::BootObservation& o,
                      std::optional<std::int64_t> start = std::nullopt)
{
    return state.Observe(o, start);
}

// ---------------------------------------------------------------------------
// Sequence numbers within one boot
// ---------------------------------------------------------------------------

TEST(LeafBootStateTest, TheFirstPayloadOfALeafIsAcceptedWithNothingLost)
{
    mts::LeafBootState state;
    const auto d = See(state, Metrics(42));
    EXPECT_EQ(d.verdict, mts::BootVerdict::Accept);
    EXPECT_FALSE(d.rebooted);
    EXPECT_EQ(d.lost, 0U) << "the concentrator may simply have met the leaf late";
    EXPECT_EQ(d.epoch, 0U);
}

TEST(LeafBootStateTest, OneLostPayloadCountsOne)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1));
    const auto d = See(state, Metrics(3));
    EXPECT_EQ(d.verdict, mts::BootVerdict::Accept);
    EXPECT_EQ(d.lost, 1U);
    EXPECT_EQ(See(state, Metrics(4)).lost, 0U);
}

TEST(LeafBootStateTest, TheSameSeqAgainIsADuplicate)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1));
    (void)See(state, Metrics(2));
    const auto d = See(state, Metrics(2));
    EXPECT_EQ(d.verdict, mts::BootVerdict::Duplicate);
    EXPECT_FALSE(d.rebooted);
}

TEST(LeafBootStateTest, ALatePayloadWithinTheWindowIsLateAndNeverReanchors)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(10));
    (void)See(state, Metrics(12));
    const auto late = See(state, Metrics(11));
    EXPECT_EQ(late.verdict, mts::BootVerdict::Late);
    EXPECT_FALSE(late.rebooted);
    // The highest is still 12: 13 loses nothing.
    const auto next = See(state, Metrics(13));
    EXPECT_EQ(next.verdict, mts::BootVerdict::Accept);
    EXPECT_EQ(next.lost, 0U);
    // The edge of the window: exactly W below the highest is still late.
    (void)See(state, Metrics(100));
    EXPECT_EQ(See(state, Metrics(100 - mts::kLeafReorderWindow)).verdict, mts::BootVerdict::Late);
}

// ---------------------------------------------------------------------------
// Reboot triggers without a boot_id
// ---------------------------------------------------------------------------

TEST(LeafBootStateTest, ASecondSeqOneIsAReboot)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1, std::nullopt, 100));
    (void)See(state, Metrics(2, std::nullopt, 200));
    const auto d = See(state, Metrics(1, std::nullopt, 50));
    EXPECT_EQ(d.verdict, mts::BootVerdict::Accept);
    EXPECT_TRUE(d.rebooted);
    EXPECT_EQ(d.epoch, 1U);
    EXPECT_EQ(d.lost, 0U);
}

TEST(LeafBootStateTest, AnExactDuplicateOfSeqOneIsNotAReboot)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1, std::nullopt, 100));
    const auto dup = See(state, Metrics(1, std::nullopt, 100));
    EXPECT_EQ(dup.verdict, mts::BootVerdict::Duplicate);
    EXPECT_FALSE(dup.rebooted);
    (void)See(state, Metrics(2, std::nullopt, 200));
    const auto late = See(state, Metrics(1, std::nullopt, 100));
    EXPECT_EQ(late.verdict, mts::BootVerdict::Late);
    EXPECT_FALSE(late.rebooted);
}

TEST(LeafBootStateTest, ASeqOneWithNoEncodeTimeIsNeverAnExactDuplicate)
{
    // Without an encode time nothing tells a duplicate datagram from a second
    // boot, and a missed reboot would misplace every later payload.
    mts::LeafBootState state;
    (void)See(state, Metrics(1));
    EXPECT_TRUE(See(state, Metrics(1)).rebooted);
}

TEST(LeafBootStateTest, ASeqFarBelowTheHighestIsAReboot)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(100));
    const auto d = See(state, Metrics(100 - mts::kLeafReorderWindow - 1));
    EXPECT_EQ(d.verdict, mts::BootVerdict::Accept);
    EXPECT_TRUE(d.rebooted);
    EXPECT_EQ(d.lost, 100 - mts::kLeafReorderWindow - 2)
        << "the new boot's payloads before this one were lost";
}

TEST(LeafBootStateTest, AnUptimeMoreThanAMinuteBelowTheHighestIsAReboot)
{
    mts::LeafBootState state;
    (void)See(state, Uptime(5, 600 * kSecond));
    const auto within = See(state, Uptime(6, 540 * kSecond));
    EXPECT_FALSE(within.rebooted) << "60 s below is not more than 60 s below";
    const auto beyond = See(state, Uptime(7, 539 * kSecond));
    EXPECT_TRUE(beyond.rebooted);
    EXPECT_EQ(beyond.lost, 6U);
    // The reboot reset the highest uptime to the new boot's.
    EXPECT_FALSE(See(state, Uptime(8, 540 * kSecond)).rebooted);
}

TEST(LeafBootStateTest, ADuplicateOrLatePayloadsUptimeNeverRaisesTheHighest)
{
    mts::LeafBootState state;
    (void)See(state, Uptime(5, 600 * kSecond));
    // Neither is accepted, so neither may move what later payloads are
    // measured against (§4.3: late payloads never re-anchor anything).
    EXPECT_EQ(See(state, Uptime(5, 1000 * kSecond)).verdict, mts::BootVerdict::Duplicate);
    EXPECT_EQ(See(state, Uptime(4, 1000 * kSecond)).verdict, mts::BootVerdict::Late);
    const auto next = See(state, Uptime(6, 620 * kSecond));
    EXPECT_FALSE(next.rebooted);
    EXPECT_EQ(next.verdict, mts::BootVerdict::Accept);
}

// ---------------------------------------------------------------------------
// boot_id
// ---------------------------------------------------------------------------

TEST(LeafBootStateTest, TheFirstBootIdIsAdoptedNotAReboot)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1));
    const auto d = See(state, Metrics(2, 7));
    EXPECT_FALSE(d.rebooted);
    EXPECT_EQ(d.epoch, 0U);
}

TEST(LeafBootStateTest, ANewBootIdIsARebootAndTheOnlyTrigger)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1, 7, 100));
    (void)See(state, Metrics(500, 7));
    // With a boot_id, seq triggers do not apply: a low seq of the same boot is late.
    EXPECT_EQ(See(state, Metrics(1, 7, 50)).verdict, mts::BootVerdict::Late);
    EXPECT_EQ(See(state, Metrics(2, 7)).verdict, mts::BootVerdict::Late);
    const auto d = See(state, Metrics(3, 8));
    EXPECT_TRUE(d.rebooted);
    EXPECT_EQ(d.epoch, 1U);
    EXPECT_EQ(d.lost, 2U);
}

TEST(LeafBootStateTest, APreviousBootPayloadIsStaleAndChangesNothing)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1, 7), 1000);
    const auto reboot = See(state, Metrics(1, 8), 2000);
    ASSERT_TRUE(reboot.rebooted);
    ASSERT_EQ(reboot.metric_start, 2000);

    for (const auto& o : {Metrics(2, 7), Trace(7)})
    {
        const auto d = See(state, o, 3000);
        EXPECT_EQ(d.verdict, mts::BootVerdict::Stale);
        EXPECT_FALSE(d.rebooted);
        EXPECT_EQ(d.epoch, 1U);
    }
    const auto next = See(state, Metrics(2, 8), 4000);
    EXPECT_EQ(next.verdict, mts::BootVerdict::Accept);
    EXPECT_EQ(next.epoch, 1U);
    EXPECT_EQ(next.lost, 0U) << "the stale payloads did not touch the sequence";
    EXPECT_EQ(next.metric_start, 2000) << "nor the cached start";
}

TEST(LeafBootStateTest, ATracePayloadWithANewBootIdIsAReboot)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(10, 7), 1000);
    const auto d = See(state, Trace(8));
    EXPECT_EQ(d.verdict, mts::BootVerdict::Accept);
    EXPECT_TRUE(d.rebooted);
    // Every signal's state was reset: the new boot counts from 0.
    const auto next = See(state, Metrics(2, 8), 2000);
    EXPECT_EQ(next.lost, 1U);
    EXPECT_EQ(next.metric_start, 2000);
}

TEST(LeafBootStateTest, ATracePayloadWithoutABootIdChangesNothing)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(10), 1000);
    const auto d = See(state, Trace(std::nullopt));
    EXPECT_EQ(d.verdict, mts::BootVerdict::Accept);
    EXPECT_FALSE(d.rebooted);
    EXPECT_EQ(See(state, Metrics(11)).lost, 0U);
}

TEST(LeafBootStateTest, ARebootWithoutABootIdRetiresTheOldOne)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1, 7, 100));
    (void)See(state, Metrics(2, 7, 200));
    // The leaf comes back without a boot_id: its second seq 1 is the reboot.
    const auto reboot = See(state, Metrics(1, std::nullopt, 50));
    ASSERT_TRUE(reboot.rebooted);
    // A delayed payload of the boot it left is stale, not the current boot.
    const auto delayed = See(state, Metrics(3, 7, 300));
    EXPECT_EQ(delayed.verdict, mts::BootVerdict::Stale);
    EXPECT_EQ(delayed.epoch, reboot.epoch);
}

TEST(LeafBootStateTest, APayloadFromTwoBootsBackLooksLikeANewBoot)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1, 7));
    (void)See(state, Metrics(1, 8));
    (void)See(state, Metrics(1, 9));
    EXPECT_TRUE(See(state, Metrics(5, 7)).rebooted);
}

// ---------------------------------------------------------------------------
// Logs: a late payload is accepted once within the window (§4.3)
// ---------------------------------------------------------------------------

constexpr std::int64_t kBoot = 7;

TEST(LeafBootStateTest, ALateLogsPayloadIsAcceptedOnceAndNoLongerLost)
{
    mts::LeafBootState state;
    (void)See(state, Logs(1));
    EXPECT_EQ(See(state, Logs(4)).lost, 2U);
    const auto late = See(state, Logs(2));
    EXPECT_EQ(late.verdict, mts::BootVerdict::Accept);
    EXPECT_TRUE(late.late);
    EXPECT_TRUE(late.recovered);
    EXPECT_EQ(late.lost, 0U);
    EXPECT_EQ(See(state, Logs(2)).verdict, mts::BootVerdict::Duplicate);
    EXPECT_EQ(See(state, Logs(4)).verdict, mts::BootVerdict::Duplicate);
    const auto next = See(state, Logs(5));
    EXPECT_EQ(next.lost, 0U) << "the highest is still 4";
    EXPECT_FALSE(next.late);
    EXPECT_TRUE(See(state, Logs(3)).recovered) << "still tracked after the window moved";
}

// The leaf's first payload seen counts no gap, so an older one that follows
// was never counted lost and has nothing to take back.
TEST(LeafBootStateTest, APayloadOlderThanTheFirstSeenRecoversNothing)
{
    mts::LeafBootState state;
    (void)See(state, Logs(10));
    const auto older = See(state, Logs(9));
    EXPECT_EQ(older.verdict, mts::BootVerdict::Accept);
    EXPECT_TRUE(older.late);
    EXPECT_FALSE(older.recovered);
    EXPECT_EQ(See(state, Logs(12)).lost, 1U);
    EXPECT_TRUE(See(state, Logs(11)).recovered);
    EXPECT_FALSE(See(state, Logs(8)).recovered);
}

// After a reboot the count starts at 0, so what comes before the first
// payload was counted.
TEST(LeafBootStateTest, AfterARebootAnOlderPayloadIsRecovered)
{
    mts::LeafBootState state;
    (void)See(state, Logs(5, 1));
    const auto reboot = See(state, Logs(3, 2));
    ASSERT_TRUE(reboot.rebooted);
    EXPECT_EQ(reboot.lost, 2U);
    EXPECT_TRUE(See(state, Logs(1, 2)).recovered);
    EXPECT_TRUE(See(state, Logs(2, 2)).recovered);
    EXPECT_EQ(See(state, Logs(1, 2)).verdict, mts::BootVerdict::Duplicate);
}

// The old highest lands on bit `step - 1`: 62, 63, then off the end.
TEST(LeafBootStateTest, TheWindowIsExactAtItsEdge)
{
    for (const std::uint64_t step : {63U, 64U, 65U, 66U, 1000U})
    {
        mts::LeafBootState state;
        (void)See(state, Logs(1, kBoot));
        (void)See(state, Logs(2, kBoot));
        (void)See(state, Logs(2 + step, kBoot));
        const bool two_in_window = step <= mts::kLeafReorderWindow;
        const bool one_in_window = step + 1 <= mts::kLeafReorderWindow;
        EXPECT_EQ(See(state, Logs(2, kBoot)).verdict,
                  two_in_window ? mts::BootVerdict::Duplicate : mts::BootVerdict::Late)
            << step;
        EXPECT_EQ(See(state, Logs(1, kBoot)).verdict,
                  one_in_window ? mts::BootVerdict::Duplicate : mts::BootVerdict::Late)
            << step;
        // One the leaf never had accepted, at the window's last place and past
        // it.
        const std::uint64_t highest = 2 + step;
        if (highest - mts::kLeafReorderWindow > 2)
        {
            EXPECT_EQ(See(state, Logs(highest - mts::kLeafReorderWindow, kBoot)).verdict,
                      mts::BootVerdict::Accept)
                << step;
        }
    }
}

// Seq 0 is not a payload: neither the first one of a leaf nor the first after
// a reboot marks it as accepted.
TEST(LeafBootStateTest, TheFirstPayloadMarksNothingBelowItAsAccepted)
{
    mts::LeafBootState fresh;
    (void)See(fresh, Logs(64, kBoot));
    mts::LeafBootState rebooted;
    (void)See(rebooted, Logs(1, 1));
    (void)See(rebooted, Logs(64, kBoot));
    for (std::uint64_t seq = 1; seq < 64; ++seq)
    {
        EXPECT_EQ(See(fresh, Logs(seq, kBoot)).verdict, mts::BootVerdict::Accept) << seq;
        EXPECT_EQ(See(rebooted, Logs(seq, kBoot)).verdict, mts::BootVerdict::Accept) << seq;
    }
}

// Without a boot_id, a second seq 1 is the reboot. A first seq 1 that came
// late has to be remembered for it.
TEST(LeafBootStateTest, ALateSeqOneIsRememberedForTheRebootThatFollows)
{
    mts::LeafBootState state;
    (void)See(state, Logs(2, std::nullopt, 200));
    EXPECT_TRUE(See(state, Logs(1, std::nullopt, 100)).late);
    const auto duplicate = See(state, Logs(1, std::nullopt, 100));
    EXPECT_EQ(duplicate.verdict, mts::BootVerdict::Duplicate);
    EXPECT_FALSE(duplicate.rebooted);
    const auto reboot = See(state, Logs(1, std::nullopt, 50));
    EXPECT_EQ(reboot.verdict, mts::BootVerdict::Accept);
    EXPECT_TRUE(reboot.rebooted);
    EXPECT_FALSE(reboot.late);
}

TEST(LeafBootStateTest, LogsAndMetricsCountApartAndRebootTogether)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(10, 1), 1000);
    EXPECT_EQ(See(state, Logs(3, 1), 2000).metric_start, 1000) << "logs set no start";
    EXPECT_EQ(See(state, Metrics(11, 1)).lost, 0U);
    EXPECT_EQ(See(state, Logs(4, 1)).lost, 0U);
    EXPECT_TRUE(See(state, Logs(1, 2)).rebooted);
    const auto metrics = See(state, Metrics(1, 2));
    EXPECT_EQ(metrics.verdict, mts::BootVerdict::Accept);
    EXPECT_FALSE(metrics.rebooted);
    EXPECT_EQ(See(state, Logs(5, 1)).verdict, mts::BootVerdict::Stale);
}

TEST(LeafBootStateTest, ALogsSeqFarBelowTheHighestIsARebootWithoutABootId)
{
    mts::LeafBootState state;
    (void)See(state, Logs(100));
    EXPECT_FALSE(See(state, Logs(36)).rebooted);
    EXPECT_TRUE(See(state, Logs(35)).rebooted);
}

// ---------------------------------------------------------------------------
// The cached metrics start
// ---------------------------------------------------------------------------

TEST(LeafBootStateTest, TheFirstAcceptedPayloadSetsTheStartAndLaterOnesKeepIt)
{
    mts::LeafBootState state;
    EXPECT_FALSE(state.HasMetricStart());
    EXPECT_EQ(See(state, Metrics(1), std::nullopt).metric_start, std::nullopt)
        << "a payload with no start to offer (no points) sets none";
    EXPECT_EQ(See(state, Metrics(2), 1000).metric_start, 1000);
    EXPECT_TRUE(state.HasMetricStart());
    EXPECT_EQ(See(state, Metrics(3), 1007).metric_start, 1000);
    EXPECT_EQ(See(state, Metrics(3), 999).metric_start, 1000) << "a duplicate sets nothing";
}

TEST(LeafBootStateTest, ADuplicateOrLatePayloadDoesNotSetTheStart)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(5));
    (void)See(state, Metrics(5), 1000);
    (void)See(state, Metrics(4), 1000);
    EXPECT_FALSE(state.HasMetricStart());
}

TEST(LeafBootStateTest, ARebootResetsTheStart)
{
    mts::LeafBootState state;
    (void)See(state, Metrics(1, std::nullopt, 10), 1000);
    const auto d = See(state, Metrics(1, std::nullopt, 5), 5000);
    EXPECT_TRUE(d.rebooted);
    EXPECT_EQ(d.metric_start, 5000);
}

TEST(LeafBootStateTest, ATraceSetsNoStart)
{
    mts::LeafBootState state;
    (void)See(state, Trace(std::nullopt), 1000);
    EXPECT_FALSE(state.HasMetricStart());
}

}  // namespace
