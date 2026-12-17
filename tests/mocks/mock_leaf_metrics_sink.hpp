// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_table.hpp"

#include <utility>
#include <vector>

namespace microtel::testing
{

/// @brief Dumb mock for `microtel::sdk::ILeafMetricsSink`.
///
/// Answers every `Offer` with `accept`, and keeps every batch it was offered,
/// taken or not, and every leaf it was told to drop. Single-threaded use only.
class MockLeafMetricsSink : public sdk::ILeafMetricsSink
{
public:
    // --- Configurable returns ---
    bool accept = true;

    // --- Recording ---
    std::vector<sdk::LeafMetricsBatch> offered;
    std::vector<sdk::EvictedLeaf> dropped_leaves;

    // --- ILeafMetricsSink ---

    [[nodiscard]] bool Offer(sdk::LeafMetricsBatch&& batch) noexcept override
    {
        offered.push_back(std::move(batch));
        return accept;
    }

    void DropLeaf(const sdk::EvictedLeaf& leaf) noexcept override
    {
        dropped_leaves.push_back(leaf);
    }
};

}  // namespace microtel::testing
