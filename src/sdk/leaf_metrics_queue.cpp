// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/leaf_metrics_queue.hpp"

#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/provider.hpp"

#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_table.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace microtel::sdk
{

LeafMetricsQueue::LeafMetricsQueue(LeafMetricsQueueLimits limits,
                                   internal::IDiagnosticsSink* diagnostics) noexcept
    : m_limits(limits), m_diagnostics(diagnostics)
{
}

bool LeafMetricsQueue::Offer(LeafMetricsBatch&& batch) noexcept
{
    const std::uint64_t points = batch.points;
    Outcome outcome;
    try
    {
        // The node is built before the lock, and what is replaced or refused
        // destroyed after it: `incoming` and `outcome` outlive the lock.
        Held incoming;
        incoming.push_back(std::move(batch));
        const std::scoped_lock lock{m_mu};
        OfferLocked(incoming, outcome);
    }
    // No room in memory is no room (the sink's contract). Nothing was held:
    // every allocation precedes the first change.
    catch (const std::exception&)
    {
        outcome.queue_full = points;
    }
    Count(DropReason::QueueFull, outcome.queue_full);
    Count(DropReason::PostShutdown, outcome.post_shutdown);
    return outcome.taken;
}

void LeafMetricsQueue::OfferLocked(Held& incoming, Outcome& outcome)
{
    if (m_closed)
    {
        outcome.post_shutdown = incoming.front().points;
    }
    else if (incoming.front().points == 0)
    {
        // Nothing to hold, and no sequence to take as seen.
        outcome.taken = true;
    }
    else if (incoming.front().full_node)
    {
        OfferPayload(incoming, outcome);
    }
    else
    {
        OfferSnapshot(incoming, outcome);
    }
}

void LeafMetricsQueue::OfferPayload(Held& incoming, Outcome& outcome) noexcept
{
    const std::uint64_t points = incoming.front().points;
    if (!Fits(points, 0, 0))
    {
        outcome.queue_full = points;
        return;
    }
    Hold(m_held.cend(), incoming);
    outcome.taken = true;
}

void LeafMetricsQueue::OfferSnapshot(Held& incoming, Outcome& outcome)
{
    const LeafMetricsBatch& batch = incoming.front();
    const Boot boot{.incarnation = batch.incarnation, .epoch = batch.boot_epoch};
    Leaf& leaf = LeafFor(batch.leaf_id);
    if ((leaf.evicted_through != 0 && batch.incarnation <= leaf.evicted_through) ||
        batch.incarnation < leaf.newest_incarnation)
    {
        // A payload of an incarnation the leaf table has since evicted, or
        // replaced: held now, it would be exported after the newer one's.
        outcome.queue_full = batch.points;
        return;
    }
    leaf.newest_incarnation = batch.incarnation;
    for (auto* const slot : {&leaf.current, &leaf.previous})
    {
        if (slot->used && slot->boot == boot)
        {
            OfferToBoot(leaf, *slot, incoming, outcome);
            return;
        }
    }
    OfferNewBoot(leaf, incoming, outcome);
    if (!leaf.current.used && leaf.evicted_through == 0)
    {
        // Its first payload was refused: nothing to remember.
        m_leaves.erase(incoming.front().leaf_id);
    }
}

void LeafMetricsQueue::OfferToBoot(const Leaf& leaf,
                                   Slot& slot,
                                   Held& incoming,
                                   Outcome& outcome) noexcept
{
    const std::uint64_t points = incoming.front().points;
    if (incoming.front().seq <= slot.seq)
    {
        // Superseded: a newer payload of the boot carries all of it.
        outcome.taken = true;
        return;
    }
    const bool held = IsHeld(slot);
    if (!Fits(points, HeldPoints(slot), held ? 0 : 1))
    {
        outcome.queue_full = points;
        return;
    }
    // Replaced where it is, so the two boots keep their order.
    auto where = held ? Held::const_iterator{std::next(slot.at)} : m_held.cend();
    if (!held && &slot == &leaf.previous)
    {
        where = BeforeCurrent(leaf);
    }
    (void)Release(slot, outcome.garbage);
    slot = HoldSnapshot(where, incoming);
    outcome.taken = true;
}

void LeafMetricsQueue::OfferNewBoot(Leaf& leaf, Held& incoming, Outcome& outcome) noexcept
{
    const std::uint64_t points = incoming.front().points;
    const Boot boot{.incarnation = incoming.front().incarnation,
                    .epoch = incoming.front().boot_epoch};
    // A third boot takes the place of the oldest of the two.
    const bool too_old = leaf.previous.used && boot < leaf.previous.boot;
    if (too_old || !Fits(points, HeldPoints(leaf.previous), IsHeld(leaf.previous) ? 0 : 1))
    {
        outcome.queue_full = points;
        return;
    }
    outcome.queue_full = Release(leaf.previous, outcome.garbage);
    if (leaf.current.used && boot < leaf.current.boot)
    {
        leaf.previous = HoldSnapshot(BeforeCurrent(leaf), incoming);
    }
    else
    {
        leaf.previous = leaf.current;
        leaf.current = HoldSnapshot(m_held.cend(), incoming);
    }
    outcome.taken = true;
}

LeafMetricsQueue::Leaf& LeafMetricsQueue::LeafFor(std::string_view id)
{
    if (const auto it = m_leaves.find(id); it != m_leaves.end())
    {
        return it->second;
    }
    if (m_leaves.size() >= std::uint64_t{2} * m_limits.max_leaves)
    {
        // A live leaf has a leaf-table entry, so there are at most max_leaves
        // of them; the rest only remember an eviction, for a payload still in
        // flight, and the oldest such payload is long gone by now.
        std::erase_if(m_leaves, [](const auto& entry) { return entry.second.Forgettable(); });
    }
    return m_leaves.try_emplace(std::string{id}).first->second;
}

void LeafMetricsQueue::DropLeaf(const EvictedLeaf& leaf) noexcept
{
    Held garbage;
    std::uint64_t dropped = 0;
    {
        const std::scoped_lock lock{m_mu};
        try
        {
            // Remembered even for a leaf that offered nothing yet: a payload
            // it accepted before the eviction may still be on its way.
            Leaf& entry = LeafFor(leaf.id);
            dropped = Forget(entry.previous, leaf.incarnation, garbage) +
                      Forget(entry.current, leaf.incarnation, garbage);
            entry.evicted_through = std::max(entry.evicted_through, leaf.incarnation);
        }
        catch (const std::exception&)
        {
            // No memory to remember it: a late payload of it may be held.
            dropped = 0;
        }
    }
    Count(DropReason::QueueFull, dropped);
}

void LeafMetricsQueue::DrainInto(std::vector<internal::MetricBatchHandle>& out)
{
    Held drained;
    {
        const std::scoped_lock lock{m_mu};
        // Room first: if it cannot be had, the queue is as it was.
        out.reserve(out.size() + m_scopes);
        drained.swap(m_held);
        m_points = 0;
        m_snapshots = 0;
        m_scopes = 0;
        ++m_round;
    }
    for (LeafMetricsBatch& batch : drained)
    {
        for (LeafScopeMetrics& scope : batch.scopes)
        {
            out.emplace_back(
                std::move(scope.metrics), std::move(scope.resource), std::move(scope.scope));
        }
    }
}

void LeafMetricsQueue::Close() noexcept
{
    const std::scoped_lock lock{m_mu};
    m_closed = true;
}

void LeafMetricsQueue::DiscardRemaining() noexcept
{
    Held garbage;
    std::uint64_t dropped = 0;
    {
        const std::scoped_lock lock{m_mu};
        garbage.swap(m_held);
        dropped = std::exchange(m_points, 0);
        m_snapshots = 0;
        m_scopes = 0;
        ++m_round;
    }
    Count(DropReason::PostShutdown, dropped);
}

std::uint64_t LeafMetricsQueue::Points() const noexcept
{
    const std::scoped_lock lock{m_mu};
    return m_points;
}

bool LeafMetricsQueue::Fits(std::uint64_t points,
                            std::uint64_t freed,
                            std::uint64_t snapshots) const noexcept
{
    const std::uint64_t max_snapshots = std::uint64_t{2} * m_limits.max_leaves;
    return m_points - freed + points <= m_limits.max_points &&
           m_snapshots + snapshots <= max_snapshots;
}

bool LeafMetricsQueue::IsHeld(const Slot& slot) const noexcept
{
    return slot.used && slot.round == m_round;
}

std::uint64_t LeafMetricsQueue::HeldPoints(const Slot& slot) const noexcept
{
    return IsHeld(slot) ? slot.at->points : 0;
}

LeafMetricsQueue::Held::const_iterator LeafMetricsQueue::BeforeCurrent(
    const Leaf& leaf) const noexcept
{
    return IsHeld(leaf.current) ? Held::const_iterator{leaf.current.at} : m_held.cend();
}

LeafMetricsQueue::Slot LeafMetricsQueue::HoldSnapshot(Held::const_iterator where,
                                                      Held& incoming) noexcept
{
    const auto at = incoming.begin();
    ++m_snapshots;
    Hold(where, incoming);
    return Slot{.used = true,
                .boot = {.incarnation = at->incarnation, .epoch = at->boot_epoch},
                .seq = at->seq,
                .round = m_round,
                .at = at};
}

void LeafMetricsQueue::Hold(Held::const_iterator where, Held& incoming) noexcept
{
    m_points += incoming.front().points;
    m_scopes += incoming.front().scopes.size();
    m_held.splice(where, incoming);
}

std::uint64_t LeafMetricsQueue::Forget(Slot& slot,
                                       std::uint64_t incarnation,
                                       Held& garbage) noexcept
{
    if (!slot.used || slot.boot.incarnation > incarnation)
    {
        return 0;
    }
    const std::uint64_t points = Release(slot, garbage);
    slot = Slot{};
    return points;
}

std::uint64_t LeafMetricsQueue::Release(const Slot& slot, Held& garbage) noexcept
{
    if (!IsHeld(slot))
    {
        return 0;
    }
    const std::uint64_t points = slot.at->points;
    m_points -= points;
    m_scopes -= slot.at->scopes.size();
    --m_snapshots;
    garbage.splice(garbage.end(), m_held, slot.at);
    return points;
}

void LeafMetricsQueue::Count(DropReason reason, std::uint64_t points) const noexcept
{
    if (points > 0 && m_diagnostics != nullptr)
    {
        m_diagnostics->RecordDrop(reason, points);
    }
}

}  // namespace microtel::sdk
