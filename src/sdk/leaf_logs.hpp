// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/otlp_logs_decoder.hpp"

#include "sdk/leaf_time.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

/// @file
/// The leaf receiver's logs rules (`docs/leaf-metrics-logs-design.md` §4.1):
/// the decode arena's cap, which records a leaf and a full node may send, and
/// the rewrite of their times. Pure: no table, no counter.

namespace microtel::sdk
{

/// @brief The logs decode arena's cap (design §4.1).
///
/// The trace decoder's 16 bytes per payload byte plus 16 KiB, and 256 bytes
/// for each record the payload may hold. A record costs upb about 200 bytes
/// however small it is on the wire: a leaf with no clock sends an empty body
/// in six bytes, about 34 times less, so the trace cap alone would refuse
/// valid payloads under a small `max_payload_bytes`. Six bytes also bound the
/// records a payload can hold, so a huge `max_records` does not lift the cap.
/// `otlp_logs_decoder_test` pins it against the densest records.
[[nodiscard]] constexpr std::size_t LogsArenaCap(std::uint32_t max_payload_bytes,
                                                 std::uint32_t max_records) noexcept
{
    constexpr std::size_t kPerByte = 16;
    constexpr std::size_t kFloor = std::size_t{16} * 1024U;
    constexpr std::size_t kPerRecord = 256;
    constexpr std::uint32_t kSmallestRecord = 6;
    return (kPerByte * max_payload_bytes) + kFloor +
           (kPerRecord * std::min(max_records, max_payload_bytes / kSmallestRecord));
}

/// @brief The records of @p rl that were kept, across its scopes.
[[nodiscard]] std::uint64_t DecodedRecords(const internal::DecodedResourceLogs& rl) noexcept;

/// @brief Whether a leaf may send @p rl: every record has a string body, as
///        the leaf API writes one (design §3.1), and none was skipped. Refuses
///        what a request of another signal usually decodes to.
[[nodiscard]] bool LeafLogsValid(const internal::DecodedResourceLogs& rl) noexcept;

/// @brief Whether a full node may send @p rl: every record, one with a body
///        `LogRecord` cannot hold included, has a time or an observed time.
///
/// It is how a trace or metrics request handed over as logs is told apart
/// (ICP 0050 Decision 5): no field of a Span or a Metric can fill either.
[[nodiscard]] bool NodeLogsValid(const internal::DecodedResourceLogs& rl) noexcept;

/// @brief Rewrite the times of a leaf's records: `time` by @p correction, and
///        `observed_time` to @p received, clamped at 0 (design §4.1).
void ApplyLeafLogTimes(internal::DecodedResourceLogs& rl,
                       const TimeCorrection& correction,
                       std::int64_t received) noexcept;

/// @brief A full node's records keep their own times; one with no observed
///        time gets @p received, clamped at 0.
void FillObservedTimes(internal::DecodedResourceLogs& rl, std::int64_t received) noexcept;

}  // namespace microtel::sdk
