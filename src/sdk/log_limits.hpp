// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/log_record.hpp"

#include <cstdint>

namespace microtel::sdk
{

/// @brief Per-record log limits, the Provider's for its own records and its
///        leaves'. SDK-internal, with the design-doc default.
struct LogLimitOptions
{
    /// Maximum attributes retained per record; surplus attributes are dropped
    /// and counted (`docs/logs-design.md` §5).
    std::uint32_t max_attributes = 128;
};

/// @brief `ApplyLogLimits` for a record over the limit.
void DropSurplusLogAttributes(LogRecord& record,
                              const LogLimitOptions& limits,
                              internal::IDiagnosticsSink* diag) noexcept;

/// @brief Drop the attributes of @p record past the limit, adding them to its
///        `dropped_attributes_count`, saturated, and to `log_attribute_limit`.
///
/// Inline, and one comparison for a record within the limit: `Logger::Emit`
/// calls it for every record.
///
/// @param diag borrowed; null to count nothing.
inline void ApplyLogLimits(LogRecord& record,
                           const LogLimitOptions& limits,
                           internal::IDiagnosticsSink* diag) noexcept
{
    if (record.attributes.size() > limits.max_attributes)
    {
        DropSurplusLogAttributes(record, limits, diag);
    }
}

}  // namespace microtel::sdk
