// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "sdk/leaf_metrics_queue.hpp"
#include "sdk/trace_pipeline.hpp"

#include <memory>
#include <utility>

namespace microtel::sdk
{

/// @brief What a leaf receiver that takes metrics borrows from its provider.
///
/// `Provider::GetLeafReceiver` promises that the receiver stays valid past its
/// provider, as a tracer does (ICP 0034), so the leaf metrics queue it offers
/// to lives here, shared with it, beside the trace pipeline a receiver without
/// metrics shares directly. The provider keeps the other reference: its
/// `CompositeMetricProducer` drains the queue.
///
/// A receiver that outlives its provider meets a closed queue:
/// `SdkProvider::Shutdown` closes it, and refuses payloads before that.
///
/// @threadsafety Immutable after construction; the queue is thread-safe.
struct LeafPipeline
{
    LeafPipeline(std::shared_ptr<TracePipeline> pipeline, LeafMetricsQueueLimits limits) noexcept
        : trace(std::move(pipeline)), metrics(limits, trace->diagnostics.get())
    {
    }

    std::shared_ptr<TracePipeline> trace;
    /// Borrows `trace`'s diagnostics sink, so declared after it.
    LeafMetricsQueue metrics;
};

}  // namespace microtel::sdk
