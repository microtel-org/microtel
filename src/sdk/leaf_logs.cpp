// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/leaf_logs.hpp"

#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/log_record.hpp"

#include "sdk/leaf_time.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace microtel::sdk
{
namespace
{

/// @p f on every record of @p rl.
template <typename F>
void ForEachRecord(internal::DecodedResourceLogs& rl, F f) noexcept
{
    for (auto& scope : rl.scopes)
    {
        std::ranges::for_each(scope.records, f);
    }
}

}  // namespace

std::uint64_t DecodedRecords(const internal::DecodedResourceLogs& rl) noexcept
{
    std::uint64_t n = 0;
    for (const auto& scope : rl.scopes)
    {
        n += scope.records.size();
    }
    return n;
}

bool LeafLogsValid(const internal::DecodedResourceLogs& rl) noexcept
{
    return rl.non_string_bodies == 0 && rl.unrepresentable_bodies == 0;
}

bool NodeLogsValid(const internal::DecodedResourceLogs& rl) noexcept
{
    return rl.timeless_records == 0;
}

void ApplyLeafLogTimes(internal::DecodedResourceLogs& rl,
                       const TimeCorrection& correction,
                       std::int64_t received) noexcept
{
    const TimeCorrection arrival = ConcentratorStamped(received, std::nullopt);
    ForEachRecord(rl,
                  [&correction, &arrival](LogRecord& record)
                  {
                      CorrectTime(record.time, correction);
                      CorrectTime(record.observed_time, arrival);
                  });
}

void FillObservedTimes(internal::DecodedResourceLogs& rl, std::int64_t received) noexcept
{
    const TimeCorrection arrival = ConcentratorStamped(received, std::nullopt);
    ForEachRecord(rl,
                  [&arrival](LogRecord& record)
                  {
                      if (record.observed_time == std::chrono::system_clock::time_point{})
                      {
                          CorrectTime(record.observed_time, arrival);
                      }
                  });
}

}  // namespace microtel::sdk
