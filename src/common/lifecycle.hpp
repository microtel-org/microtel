// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/status.hpp"

#include <algorithm>
#include <chrono>

namespace microtel::common
{

/// @brief Combine two lifecycle statuses, worst-outcome-wins: `Shutdown`
///        and, since ICP 0041, `ForceFlush`.
///
/// `Provider::Shutdown` promises a structured status (CLAUDE.md rule 17), but
/// it drove six components and reported only the span processor's, discarding
/// the rest with `(void)`. A transport or exporter that timed out was
/// invisible to the caller — which made `Close`'s timeout unobservable even
/// once it was honoured.
[[nodiscard]] inline Status WorseOf(Status a, Status b) noexcept
{
    // Failed is the strongest signal, then TimedOut. AlreadyShutDown only
    // survives if nothing else had anything to report.
    if (a == Status::Failed || b == Status::Failed)
    {
        return Status::Failed;
    }
    if (a == Status::TimedOut || b == Status::TimedOut)
    {
        return Status::TimedOut;
    }
    if (a == Status::Completed || b == Status::Completed)
    {
        return Status::Completed;
    }
    return a;
}

/// @brief The time left until @p deadline, never negative.
///
/// `ForceFlush` and `Shutdown` hand each stage this rather than the caller's
/// whole timeout, so the call as a whole is bounded by that one timeout
/// (ICP 0041). A stage reached after the deadline gets 0 ms: it is still
/// signalled, just not waited for.
[[nodiscard]] inline std::chrono::milliseconds Remaining(
    std::chrono::steady_clock::time_point deadline) noexcept
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    return std::max(left, std::chrono::milliseconds{0});
}

}  // namespace microtel::common
