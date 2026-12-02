// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/leaf_receiver.hpp"

#include <cstdint>
#include <optional>

/// @file
/// A leaf's boot and sequence state (`docs/leaf-metrics-logs-design.md`
/// §4.3): the boot epoch, the current and previous `boot_id`, the highest
/// uptime seen, each sequenced signal's highest accepted `seq`, and the
/// metrics start time cached per boot. Pure; `LeafTable` keeps one per leaf
/// and calls it under its lock.

namespace microtel::sdk
{

/// The reorder window `W`: a `seq` at most this far below the highest
/// accepted is a late payload, never a reboot (§4.3).
inline constexpr std::uint64_t kLeafReorderWindow = 64;

/// An uptime more than this below the highest seen means the leaf rebooted
/// (§4.3), in nanoseconds: 60 s.
inline constexpr std::int64_t kLeafRebootUptimeDropNs = 60'000'000'000;

/// @brief What one payload says about its leaf's boot.
struct BootObservation
{
    LeafSignal signal = LeafSignal::Traces;
    /// `microtel.leaf.boot_id`, when present and non-zero.
    std::optional<std::int64_t> boot_id;
    /// `microtel.leaf.seq`, from 1; ignored for traces, which carry none.
    std::uint64_t seq = 0;
    /// `microtel.leaf.encode_time`: tells an exact duplicate of `seq = 1`
    /// from a second boot's `seq = 1`.
    std::optional<std::int64_t> encode_time;
    /// The leaf's uptime, when its time mode makes `encode_time` one:
    /// boot-relative, or concentrator-stamped with a clock.
    std::optional<std::int64_t> uptime;
};

/// @brief What a payload is, against its leaf's boot and sequence state.
enum class BootVerdict : std::uint8_t
{
    Accept = 0,
    /// Its `seq` equals the highest accepted: `payloads_duplicate`.
    Duplicate = 1,
    /// Its `seq` is below the highest accepted, within the window: a metrics
    /// payload's values are older than ones already accepted, so it is
    /// dropped as `payloads_stale`.
    Late = 2,
    /// It carries the previous boot's `boot_id`: it arrived after the leaf
    /// rebooted. Metrics and logs are dropped as `payloads_stale`; traces are
    /// forwarded. It changes no state.
    Stale = 3,
};

/// @brief The decision on one payload.
struct BootDecision
{
    BootVerdict verdict = BootVerdict::Accept;
    /// The payload started a new boot epoch: counted in `leaf_restarts`.
    bool rebooted = false;
    /// Sequence numbers it skipped: counted in `payloads_lost`.
    std::uint64_t lost = 0;
    /// The leaf's boot epoch after this payload.
    std::uint64_t epoch = 0;
    /// The epoch's cached metrics start, once one is set; Unix nanoseconds.
    std::optional<std::int64_t> metric_start;
};

/// @brief One leaf's boot and sequence state (§4.3).
///
/// A reboot is decided before anything else, and is a property of the leaf,
/// not of one signal: it increments the epoch and resets every signal's
/// sequence state, the highest uptime and the cached metrics start. Its
/// triggers:
/// - a `boot_id` that differs from both the current one and the previous
///   one; when a payload carries a `boot_id`, the only trigger. A payload of
///   any signal carrying a new `boot_id` counts, traces included;
/// - without a `boot_id`, for a sequenced signal: a second `seq = 1` this
///   epoch that is not an exact duplicate (same `encode_time`); a `seq` more
///   than `W` below the highest; an uptime more than 60 s below the highest.
///
/// The first `boot_id` a leaf is seen with is adopted, not a reboot. So is
/// the first payload of a leaf the table has no state for, whose `seq` is
/// taken as it comes: a concentrator that restarted, or evicted the leaf,
/// does not count the leaf's earlier payloads as lost. After a reboot the
/// count starts at 0, so the new boot's first payload counts the ones before
/// it that did not arrive.
///
/// Only one previous `boot_id` is remembered: a payload from two boots back
/// looks like a new boot.
///
/// @threadsafety Not thread-safe; `LeafTable` holds its lock around it.
class LeafBootState
{
public:
    /// @brief Decide what @p observation is, and update the state.
    ///
    /// @param start_candidate the metrics start this payload sets if it is
    ///        the epoch's first accepted metrics payload to offer one; ignored
    ///        for every other payload.
    [[nodiscard]] BootDecision Observe(const BootObservation& observation,
                                       std::optional<std::int64_t> start_candidate) noexcept;

    /// @brief Whether a metrics start is cached: an eviction then loses it,
    ///        counted `metric_starts_remapped`.
    [[nodiscard]] bool HasMetricStart() const noexcept;

private:
    /// One sequenced signal's state.
    struct Sequence
    {
        /// `highest` holds a `seq` to count from: false until the signal's
        /// first payload on a leaf the table has just met.
        bool anchored = false;
        std::uint64_t highest = 0;
        /// `seq = 1` was accepted this epoch, with this `encode_time`.
        bool seen_first = false;
        std::optional<std::int64_t> first_encode_time;
    };

    /// Whether @p observation starts a new boot.
    [[nodiscard]] bool Reboots(const BootObservation& observation) const noexcept;
    /// The `seq` triggers, for a payload with no `boot_id`.
    [[nodiscard]] bool SequenceReboots(const BootObservation& observation) const noexcept;
    /// A new epoch, under @p boot_id when the payload carries one.
    void Reboot(std::optional<std::int64_t> boot_id) noexcept;
    /// What an accepted metrics payload moves: the highest uptime and, the
    /// first time in the epoch, the cached start.
    void Accept(const BootObservation& observation,
                std::optional<std::int64_t> start_candidate) noexcept;
    /// The sequence verdict of an accepted-boot payload of a sequenced signal.
    [[nodiscard]] BootVerdict Sequenced(const BootObservation& observation,
                                        std::uint64_t& lost) noexcept;

    std::uint64_t m_epoch = 0;
    std::optional<std::int64_t> m_boot_id;
    std::optional<std::int64_t> m_prev_boot_id;
    std::optional<std::int64_t> m_highest_uptime;
    Sequence m_metrics;
    std::optional<std::int64_t> m_metric_start;
};

}  // namespace microtel::sdk
