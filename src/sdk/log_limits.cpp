// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/log_limits.hpp"

#include "microtel/provider.hpp"  // DropReason

#include "common/saturating.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace microtel::sdk
{

void DropSurplusLogAttributes(LogRecord& record,
                              const LogLimitOptions& limits,
                              internal::IDiagnosticsSink* diag) noexcept
{
    const std::size_t surplus = record.attributes.size() - limits.max_attributes;
    record.attributes.resize(limits.max_attributes);
    constexpr std::size_t kMaxCount = std::numeric_limits<std::uint32_t>::max();
    record.dropped_attributes_count = common::SaturatingAdd(
        record.dropped_attributes_count, static_cast<std::uint32_t>(std::min(surplus, kMaxCount)));
    if (diag != nullptr)
    {
        diag->RecordDrop(DropReason::LogAttributeLimit, surplus);
    }
}

}  // namespace microtel::sdk
