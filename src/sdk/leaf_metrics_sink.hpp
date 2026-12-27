// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/resource.hpp"

#include "sdk/leaf_table.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace microtel::sdk
{

/// @brief One scope's metrics, with the resolved Resource of the
///        ResourceMetrics they arrived in: a full node's payload may hold
///        several (#640).
struct LeafScopeMetrics
{
    std::shared_ptr<const Resource> resource;
    internal::InstrumentationScope scope;
    std::vector<internal::MetricRecord> metrics;
};

/// @brief One accepted metrics payload, as the leaf receiver hands it on:
///        validated, its timestamps corrected and, from a leaf, its start
///        times taken from the per-boot cache
///        (`docs/leaf-metrics-logs-design.md` §4.1, §4.3).
struct LeafMetricsBatch
{
    std::string leaf_id;
    /// A full node's payload (a sender configured `unix`, ICP 0036): its
    /// points may be delta, so it is kept in order, never coalesced (§4.2).
    bool full_node = false;
    /// The leaf's boot epoch, and the payload's `microtel.leaf.seq` in it:
    /// a later payload of the same epoch supersedes an earlier one (§4.2).
    /// Both 0 for a full node.
    std::uint64_t boot_epoch = 0;
    std::uint64_t seq = 0;
    /// Which of the leaf's table entries the epoch belongs to
    /// (`BootUpdate::incarnation`): an evicted leaf's epochs start afresh in
    /// its next entry. 0 for a full node.
    std::uint64_t incarnation = 0;
    /// The metrics of every ResourceMetrics in the payload, in its order,
    /// `Summary` ones already dropped.
    std::vector<LeafScopeMetrics> scopes;
    /// Data points across `scopes`.
    std::uint32_t points = 0;
};

/// @brief Where the leaf receiver hands accepted metrics payloads: the leaf
///        metrics queue a composite metric producer drains (design §4.2).
///
/// A narrow seam: the receiver validates, sequences and time-corrects a
/// payload, and the sink — `LeafMetricsQueue` in production — holds it until
/// the next collection. With none the receiver has no metrics pipeline and
/// answers metrics payloads `IngestStatus::Disabled`.
///
/// @threadsafety Implementations must allow `Offer` from any `Ingest` caller,
///               concurrently, and `DropLeaf` too.
class ILeafMetricsSink
{
public:
    ILeafMetricsSink() noexcept = default;
    virtual ~ILeafMetricsSink() noexcept = default;

    ILeafMetricsSink(const ILeafMetricsSink&) = delete;
    ILeafMetricsSink& operator=(const ILeafMetricsSink&) = delete;
    ILeafMetricsSink(ILeafMetricsSink&&) = delete;
    ILeafMetricsSink& operator=(ILeafMetricsSink&&) = delete;

    /// @brief Take all of @p batch, or none of it.
    /// @return false when it was not taken, for want of room or memory; the
    ///         sink counts that itself, and the receiver reports the points
    ///         as dropped.
    [[nodiscard]] virtual bool Offer(LeafMetricsBatch&& batch) noexcept = 0;

    /// @brief @p leaf was evicted from the leaf table: drop its snapshots not
    ///        collected yet (design §4.2), up to and including that entry's
    ///        incarnation. The sink counts what it drops.
    virtual void DropLeaf(const EvictedLeaf& leaf) noexcept = 0;
};

}  // namespace microtel::sdk
