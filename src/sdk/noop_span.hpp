// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/span.hpp"
#include "microtel/trace.hpp"

#include <cstddef>

namespace microtel::sdk
{

/// @brief How many unsampled spans can be alive at once, process-wide, before
///        one is allocated.
inline constexpr std::size_t kUnsampledSpanCapacity = 65536;

/// @brief Returns a `SpanHandle` to a span that records nothing and reports
///        @p context, with its own ids, from `GetContext()`.
///
/// The span lives in a slot of a static pool (`docs/memory-model.md` §8.1,
/// ICP 0058). The slot follows the handle: it is released when the handle is
/// destroyed, on whichever thread that happens. When no slot is found the span
/// is allocated; if that fails too, the handle refers to a shared span whose
/// context is invalid.
///
/// @threadsafety Thread-safe and lock-free.
[[nodiscard]] SpanHandle MakeUnsampledHandle(const SpanContext& context) noexcept;

}  // namespace microtel::sdk
