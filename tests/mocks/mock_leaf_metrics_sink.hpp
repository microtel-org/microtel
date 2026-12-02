// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "sdk/leaf_metrics_sink.hpp"

#include <utility>
#include <vector>

namespace microtel::testing
{

/// @brief Dumb mock for `microtel::sdk::ILeafMetricsSink`.
///
/// Answers every `Offer` with `accept`, and keeps every batch it was offered,
/// taken or not. Single-threaded use only.
class MockLeafMetricsSink : public sdk::ILeafMetricsSink
{
public:
    // --- Configurable returns ---
    bool accept = true;

    // --- Recording ---
    std::vector<sdk::LeafMetricsBatch> offered;

    // --- ILeafMetricsSink ---

    [[nodiscard]] bool Offer(sdk::LeafMetricsBatch&& batch) noexcept override
    {
        offered.push_back(std::move(batch));
        return accept;
    }
};

}  // namespace microtel::testing
