// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/span.hpp"
#include "microtel/trace.hpp"

#include <cstddef>

namespace microtel::sdk
{

/// @brief How many unsampled spans can have a context at once, process-wide.
inline constexpr std::size_t kUnsampledSpanCapacity = 65536;

/// @brief Returns a `SpanHandle` to a span that records nothing and reports
///        @p context, with its own ids, from `GetContext()`.
///
/// The span lives in a slot of a static pool, never on the heap
/// (`docs/memory-model.md` §8.1, ICP 0058). The slot follows the handle: it is
/// released when the handle is destroyed, on whichever thread that happens.
/// When all `kUnsampledSpanCapacity` slots are taken the handle refers to a
/// shared span instead, whose context is invalid.
///
/// @threadsafety Thread-safe and lock-free.
[[nodiscard]] SpanHandle MakeUnsampledHandle(const SpanContext& context) noexcept;

}  // namespace microtel::sdk
