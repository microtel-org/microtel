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
    if (observation.signal != LeafSignal::Metrics)
    {
        // Traces carry no sequence number; logs are not ingested yet.
        decision.metric_start = m_metric_start;
        return decision;
    }
    decision.verdict = Sequenced(observation, decision.lost);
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
    return observation.signal == LeafSignal::Metrics && SequenceReboots(observation);
}

bool LeafBootState::SequenceReboots(const BootObservation& observation) const noexcept
{
    const Sequence& seq = m_metrics;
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
    m_metrics =
        Sequence{.anchored = true, .highest = 0, .seen_first = false, .first_encode_time = {}};
    m_metric_start.reset();
}

BootVerdict LeafBootState::Sequenced(const BootObservation& observation,
                                     std::uint64_t& lost) noexcept
{
    Sequence& seq = m_metrics;
    if (seq.anchored && observation.seq == seq.highest)
    {
        return BootVerdict::Duplicate;
    }
    if (seq.anchored && observation.seq < seq.highest)
    {
        return BootVerdict::Late;
    }
    lost = seq.anchored ? observation.seq - seq.highest - 1 : 0;
    seq.anchored = true;
    seq.highest = observation.seq;
    if (observation.seq == 1)
    {
        seq.seen_first = true;
        seq.first_encode_time = observation.encode_time;
    }
    return BootVerdict::Accept;
}

}  // namespace microtel::sdk
