// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/provider.hpp"

#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_table.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace microtel::sdk
{

/// @brief The bounds of a `LeafMetricsQueue`.
struct LeafMetricsQueueLimits
{
    /// Most points held, across every snapshot and full-node payload
    /// (`LeafReceiverOptions::max_queued_leaf_metric_points`).
    std::uint32_t max_points = 0;
    /// The leaf table's bound (`LeafReceiverOptions::max_leaves`): at most
    /// twice as many snapshots are held.
    std::uint32_t max_leaves = 0;
};

/// @brief The leaf metric points accepted and not yet collected
///        (`docs/leaf-metrics-logs-design.md` §4.2; ICP 0050 Decision 6).
///
/// `SdkLeafReceiver` offers each accepted payload; `CompositeMetricProducer`
/// drains the whole queue on every collection. Points leave exactly as they
/// were offered: nothing is aggregated and no temporality is converted.
///
/// - **A leaf's payloads** are cumulative and carry every series of the boot,
///   so one snapshot is held per (leaf, boot): a newer payload replaces it.
///   A reboot starts a second one, and the pre-reboot snapshot is kept until
///   it is drained, ahead of the new boot's. A third boot before the next
///   collection drops the oldest. A payload offered after a newer one of its
///   boot was held, or already drained (two `Ingest` calls racing), is taken
///   and superseded at once: its values are the older ones.
/// - **A full node's payloads** (ICP 0036) may be delta: they are kept in
///   order, one entry each, never coalesced.
///
/// A payload that does not fit is dropped whole, and a snapshot it would have
/// replaced stays. Every dropped point is counted `DropReason::QueueFull`, or
/// `PostShutdown` once the queue is closed.
///
/// @threadsafety Thread-safe. One mutex, a leaf lock: nothing is called with
///               it held, and no batch is destroyed under it. Recording on an
///               SDK instrument never takes it.
class LeafMetricsQueue final : public ILeafMetricsSink
{
public:
    /// @param limits      the bounds; each at least 1.
    /// @param diagnostics borrowed, or null to count nothing.
    LeafMetricsQueue(LeafMetricsQueueLimits limits,
                     internal::IDiagnosticsSink* diagnostics) noexcept;

    ~LeafMetricsQueue() noexcept override = default;

    LeafMetricsQueue(const LeafMetricsQueue&) = delete;
    LeafMetricsQueue& operator=(const LeafMetricsQueue&) = delete;
    LeafMetricsQueue(LeafMetricsQueue&&) = delete;
    LeafMetricsQueue& operator=(LeafMetricsQueue&&) = delete;

    [[nodiscard]] bool Offer(LeafMetricsBatch&& batch) noexcept override;

    void DropLeaf(const EvictedLeaf& leaf) noexcept override;

    /// @brief Move everything held to the end of @p out: one handle per
    ///        instrumentation scope of each snapshot and full-node payload,
    ///        so one per leaf, whose payload has one scope.
    /// @throws std::bad_alloc before anything is taken: the queue is then
    ///         as it was, and the next collection drains it.
    void DrainInto(std::vector<internal::MetricBatchHandle>& out);

    /// @brief Refuse every later `Offer`, counted `PostShutdown`. What is
    ///        held stays, for the final collection: when this returns, no
    ///        `Offer` that was taken can come after that collection's drain.
    void Close() noexcept;

    /// @brief Drop what is held, counted `PostShutdown`: what a final
    ///        collection that failed left behind.
    void DiscardRemaining() noexcept;

    /// @brief How many points are held now.
    [[nodiscard]] std::uint64_t Points() const noexcept;

private:
    using Held = std::list<LeafMetricsBatch>;

    /// One boot of a leaf; a later one compares greater.
    struct Boot
    {
        std::uint64_t incarnation = 0;
        std::uint64_t epoch = 0;
        [[nodiscard]] friend auto operator<=>(const Boot&, const Boot&) noexcept = default;
    };

    /// A boot and its newest payload, held or already drained; a slot not
    /// `used` stands for no boot.
    struct Slot
    {
        bool used = false;
        Boot boot;
        std::uint64_t seq = 0;
        /// The drain round `at` was held in: `at` is valid only while the
        /// queue is still in it.
        std::uint64_t round = 0;
        Held::iterator at{};
    };

    /// What is known of one leaf: its two latest boots, `previous` unused or
    /// older, and its incarnations.
    struct Leaf
    {
        Slot current;
        Slot previous;
        /// The newest incarnation offered: an older one is refused.
        std::uint64_t newest_incarnation = 0;
        /// Every incarnation up to this one was evicted: refused too.
        std::uint64_t evicted_through = 0;

        /// Only an eviction is remembered: nothing held or tracked of a live
        /// incarnation.
        [[nodiscard]] bool Forgettable() const noexcept
        {
            return !current.used && !previous.used && evicted_through > 0;
        }
    };
    using Leaves = std::unordered_map<std::string, Leaf, TransparentStringHash, std::equal_to<>>;

    /// What one `Offer` came to. Counted, and `garbage` destroyed, once the
    /// lock is released.
    struct Outcome
    {
        bool taken = false;
        std::uint64_t queue_full = 0;     ///< points to count
        std::uint64_t post_shutdown = 0;  ///< points to count
        Held garbage;
    };

    /// Hold @p incoming's one batch, or not. Lock held, as for every private
    /// method below but `Count`.
    void OfferLocked(Held& incoming, Outcome& outcome);
    /// The same for a full node's payload.
    void OfferPayload(Held& incoming, Outcome& outcome) noexcept;
    /// The same for a leaf's snapshot.
    void OfferSnapshot(Held& incoming, Outcome& outcome);
    /// The same for a snapshot of @p slot's boot, one of @p leaf's two.
    void OfferToBoot(const Leaf& leaf, Slot& slot, Held& incoming, Outcome& outcome) noexcept;
    /// The same for a snapshot of a boot @p leaf has no slot for.
    void OfferNewBoot(Leaf& leaf, Held& incoming, Outcome& outcome) noexcept;
    /// The entry for @p id, inserted if absent. When there are already twice
    /// `max_leaves` entries, the ones that remember only an eviction are
    /// forgotten first; a live leaf's sequence is never forgotten.
    [[nodiscard]] Leaf& LeafFor(std::string_view id);
    /// Whether @p points more fit once @p freed are gone, with @p snapshots
    /// more snapshots.
    [[nodiscard]] bool Fits(std::uint64_t points,
                            std::uint64_t freed,
                            std::uint64_t snapshots) const noexcept;
    [[nodiscard]] bool IsHeld(const Slot& slot) const noexcept;
    /// The points of @p slot's held snapshot; 0 when there is none.
    [[nodiscard]] std::uint64_t HeldPoints(const Slot& slot) const noexcept;
    /// Where a snapshot of a boot older than @p leaf's current one goes.
    [[nodiscard]] Held::const_iterator BeforeCurrent(const Leaf& leaf) const noexcept;
    /// Hold @p incoming's batch at @p where as a snapshot; @return its slot.
    [[nodiscard]] Slot HoldSnapshot(Held::const_iterator where, Held& incoming) noexcept;
    /// Move @p incoming's batch to @p where, adding it to the totals.
    void Hold(Held::const_iterator where, Held& incoming) noexcept;
    /// `Release` @p slot and unuse it, if its boot is not later than
    /// @p incarnation. @return the points released.
    std::uint64_t Forget(Slot& slot, std::uint64_t incarnation, Held& garbage) noexcept;
    /// Move @p slot's held snapshot, if there is one, to @p garbage, taking
    /// it off the totals. @return its points.
    std::uint64_t Release(const Slot& slot, Held& garbage) noexcept;
    void Count(DropReason reason, std::uint64_t points) const noexcept;

    LeafMetricsQueueLimits m_limits;
    internal::IDiagnosticsSink* m_diagnostics;
    mutable std::mutex m_mu;
    Held m_held;  ///< in the order it drains
    Leaves m_leaves;
    std::uint64_t m_points = 0;     ///< across `m_held`
    std::uint64_t m_snapshots = 0;  ///< leaf snapshots in `m_held`
    std::size_t m_scopes = 0;       ///< across `m_held`: the handles a drain makes
    std::uint64_t m_round = 1;      ///< one more than the drains so far
    bool m_closed = false;
};

}  // namespace microtel::sdk
