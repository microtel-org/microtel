// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/leaf_boot.hpp"

#include "microtel/leaf_receiver.hpp"

#include "sdk/leaf_time.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace microtel::sdk
{

BootDecision LeafBootState::Observe(const BootObservation& observation,
                                    std::optional<std::int64_t> start_candidate) noexcept
{
    BootDecision decision{.verdict = BootVerdict::Accept,
                          .rebooted = false,
                          .lost = 0,
                          .late = false,
                          .recovered = false,
                          .epoch = m_epoch,
                          .metric_start = m_metric_start};
    // A payload of the boot the leaf has left changes nothing (§4.3).
    if (observation.boot_id.has_value() && observation.boot_id == m_prev_boot_id)
    {
        decision.verdict = BootVerdict::Stale;
        return decision;
    }
    if (Reboots(observation))
    {
        Reboot(observation.boot_id);
        decision.rebooted = true;
    }
    else if (observation.boot_id.has_value() && !m_boot_id.has_value())
    {
        m_boot_id = observation.boot_id;
    }
    decision.epoch = m_epoch;
    if (observation.signal == LeafSignal::Traces)
    {
        // Traces carry no sequence number.
        decision.metric_start = m_metric_start;
        return decision;
    }
    decision.verdict = Sequenced(observation, decision);
    if (decision.verdict == BootVerdict::Accept)
    {
        // Only an accepted payload moves anything (§4.3).
        Accept(observation, start_candidate);
    }
    decision.metric_start = m_metric_start;
    return decision;
}

void LeafBootState::Accept(const BootObservation& observation,
                           std::optional<std::int64_t> start_candidate) noexcept
{
    if (observation.uptime.has_value())
    {
        m_highest_uptime =
            std::max(m_highest_uptime.value_or(*observation.uptime), *observation.uptime);
    }
    if (!m_metric_start.has_value())
    {
        m_metric_start = start_candidate;
    }
}

bool LeafBootState::HasMetricStart() const noexcept
{
    return m_metric_start.has_value();
}

bool LeafBootState::Reboots(const BootObservation& observation) const noexcept
{
    if (observation.boot_id.has_value())
    {
        // When the leaf sends a boot_id it is the only trigger; the first one
        // the leaf is seen with is adopted, not a reboot.
        return m_boot_id.has_value() && observation.boot_id != m_boot_id;
    }
    return observation.signal != LeafSignal::Traces && SequenceReboots(observation);
}

bool LeafBootState::SequenceReboots(const BootObservation& observation) const noexcept
{
    const Sequence& seq = SequenceOf(observation.signal);
    const bool second_first =
        observation.seq == 1 && seq.seen_first &&
        !(observation.encode_time.has_value() && observation.encode_time == seq.first_encode_time);
    const bool far_below = seq.anchored && seq.highest > kLeafReorderWindow &&
                           observation.seq < seq.highest - kLeafReorderWindow;
    const bool uptime_fell =
        observation.uptime.has_value() && m_highest_uptime.has_value() &&
        SaturatingSub(*m_highest_uptime, *observation.uptime) > kLeafRebootUptimeDropNs;
    return second_first || far_below || uptime_fell;
}

void LeafBootState::Reboot(std::optional<std::int64_t> boot_id) noexcept
{
    ++m_epoch;
    // The boot the leaf left becomes the previous one, so its delayed
    // payloads are stale; with no boot_id, the new boot has none yet.
    if (m_boot_id.has_value())
    {
        m_prev_boot_id = m_boot_id;
    }
    m_boot_id = boot_id;
    m_highest_uptime.reset();
    // The new boot counts from its first payload, so every seq before the
    // one that arrives first was lost.
    m_metrics = Sequence{.anchored = true,
                         .highest = 0,
                         .seen_first = false,
                         .first_encode_time = {},
                         .window = 0,
                         .counted_above = 0};
    m_logs = m_metrics;
    m_metric_start.reset();
}

LeafBootState::Sequence& LeafBootState::SequenceOf(LeafSignal signal) noexcept
{
    return signal == LeafSignal::Logs ? m_logs : m_metrics;
}

const LeafBootState::Sequence& LeafBootState::SequenceOf(LeafSignal signal) const noexcept
{
    return signal == LeafSignal::Logs ? m_logs : m_metrics;
}

BootVerdict LeafBootState::Sequenced(const BootObservation& observation,
                                     BootDecision& decision) noexcept
{
    Sequence& seq = SequenceOf(observation.signal);
    BootVerdict verdict = BootVerdict::Accept;
    if (seq.anchored && observation.seq == seq.highest)
    {
        verdict = BootVerdict::Duplicate;
    }
    else if (seq.anchored && observation.seq < seq.highest)
    {
        verdict = observation.signal == LeafSignal::Logs
                      ? AcceptLate(seq, observation.seq, decision)
                      : BootVerdict::Late;
    }
    else
    {
        decision.lost = Advance(seq, observation.seq);
    }
    // Late or not: without it, the next boot's seq 1 would pass for a
    // duplicate of this one.
    if (verdict == BootVerdict::Accept && observation.seq == 1)
    {
        seq.seen_first = true;
        seq.first_encode_time = observation.encode_time;
    }
    return verdict;
}

std::uint64_t LeafBootState::Advance(Sequence& s, std::uint64_t seq) noexcept
{
    const std::uint64_t step = seq - s.highest;
    const std::uint64_t old_window = s.window;
    s.window = 0;
    // The old highest is `step - 1` bits below the new one. With highest 0,
    // nothing has been accepted: `seq` counts from 1.
    if (s.highest > 0 && step <= kLeafReorderWindow)
    {
        s.window = std::uint64_t{1} << (step - 1);
        s.window |= step < kLeafReorderWindow ? old_window << step : 0;
    }
    const std::uint64_t lost = s.anchored ? step - 1 : 0;
    if (!s.anchored)
    {
        s.counted_above = seq;
    }
    s.anchored = true;
    s.highest = seq;
    return lost;
}

BootVerdict LeafBootState::AcceptLate(Sequence& s,
                                      std::uint64_t seq,
                                      BootDecision& decision) noexcept
{
    const std::uint64_t below = s.highest - 1 - seq;
    if (below >= kLeafReorderWindow)
    {
        return BootVerdict::Late;
    }
    const std::uint64_t bit = std::uint64_t{1} << below;
    if ((s.window & bit) != 0)
    {
        return BootVerdict::Duplicate;
    }
    s.window |= bit;
    decision.late = true;
    decision.recovered = seq > s.counted_above;
    return BootVerdict::Accept;
}

}  // namespace microtel::sdk
