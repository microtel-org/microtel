// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/attribute.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"  // DecodeFailure (reused)
#include "microtel/log_record.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace microtel::internal
{

/// @brief Bounds one `IOtlpLogsDecoder::Decode` call enforces
///        (`docs/leaf-metrics-logs-design.md` §4.1; the trace decoder's
///        `DecodeLimits`, with log records in place of spans).
struct LogsDecodeLimits
{
    /// Most log records the whole request may carry, skipped ones included.
    /// Also the most ResourceLogs it may hold, with records or without.
    std::uint32_t max_records = 0;
    /// Most nested submessages the wire decoder follows. 0 means the wire
    /// decoder's own default, which is far deeper than any legal OTLP path.
    std::uint16_t max_depth = 0;
    /// Most bytes the per-call decode arena may request from the allocator.
    std::size_t max_arena_bytes = 0;
};

/// @brief One decoded ScopeLogs. Plain C++ values; nothing upb-derived
///        survives the call.
struct DecodedScopeLogs
{
    InstrumentationScope scope;
    /// Every record whose body `LogRecord` can hold, in payload order.
    std::vector<LogRecord> records;
};

/// @brief One decoded ResourceLogs.
struct DecodedResourceLogs
{
    /// The Resource attributes exactly as the payload carried them, reserved
    /// `microtel.leaf.*` keys included.
    std::vector<KeyValue> resource;
    /// The scopes with at least one record kept.
    std::vector<DecodedScopeLogs> scopes;
    /// Records skipped because `LogRecord::body` cannot hold their body: a
    /// `kvlist_value`, or an array that is nested, mixed or of bytes. The
    /// caller refuses them from a leaf and counts them as dropped from a full
    /// node (design §4.1).
    std::uint64_t unrepresentable_bodies = 0;
    /// Records whose body is anything but a `string_value`: absent, empty and
    /// `bytes_value` ones included, and the skipped ones. A leaf sends none.
    std::uint64_t non_string_bodies = 0;
    /// Records with neither a time nor an observed time, the skipped ones
    /// included.
    std::uint64_t timeless_records = 0;
    /// Attributes of the kept records lost because `AttributeValue` cannot
    /// hold them, already added to each record's `dropped_attributes_count`.
    /// The caller counts them as `log_attribute_limit`.
    std::uint64_t dropped_log_attributes = 0;
    /// Resource attributes lost for the same reason.
    std::uint64_t dropped_resource_attributes = 0;
};

/// @brief Decodes an OTLP `ExportLogsServiceRequest` into plain C++ values:
///        `LogRecord`s, the same values `Logger::Emit` takes.
///
/// The one production implementation, `wire::OtlpLogsDecoder`, uses upb and
/// lives in `src/wire/encoder/` with the encoder and the other decoders
/// (ICP 0031 Decision 5, ICP 0050). It follows the encoder's arena rule
/// (`docs/memory-model.md` §3.1): one arena per `Decode` call, destroyed
/// before the call returns.
///
/// Beyond parsing, the decoder rejects as `Malformed` a record, skipped ones
/// included, with
/// - a time or observed time past the range of `system_clock`;
/// - a severity number outside 0 to 24;
/// - a trace id that is neither empty nor 16 bytes, or a span id that is
///   neither empty nor 8. An all-zero id is the invalid one, so absent.
///
/// A body with no value set, OTLP's "empty" AnyValue, is no body, as is an
/// absent one: the record is kept with a default `LogRecord::body`. A
/// `bytes_value` body becomes a lowercase hex string, as an attribute does.
/// Of `flags`, the low eight bits are kept, which is all `TraceFlags` has.
/// Semantic checks (which bodies a leaf may send, timeless records, the
/// reserved leaf attributes) belong to the caller.
///
/// Stateless across calls.
///
/// @threadsafety Thread-safe: `Decode` is `const` and keeps all state local.
/// @see docs/interfaces.md §4.16
class IOtlpLogsDecoder
{
public:
    IOtlpLogsDecoder() noexcept = default;
    virtual ~IOtlpLogsDecoder() noexcept = default;

    IOtlpLogsDecoder(const IOtlpLogsDecoder&) = delete;
    IOtlpLogsDecoder& operator=(const IOtlpLogsDecoder&) = delete;
    IOtlpLogsDecoder(IOtlpLogsDecoder&&) = delete;
    IOtlpLogsDecoder& operator=(IOtlpLogsDecoder&&) = delete;

    /// @brief Decode @p payload, enforcing @p limits.
    ///
    /// @param payload the request bytes. Borrowed for the call only.
    /// @param limits  the bounds that turn a hostile payload into `TooLarge`.
    /// @return the decoded ResourceLogs in payload order, or why there are
    ///         none.
    /// @throws std::bad_alloc if building the C++ values fails. The arena's
    ///         own exhaustion is `TooLarge`, not an exception.
    [[nodiscard]] virtual Expected<std::vector<DecodedResourceLogs>, DecodeFailure> Decode(
        std::span<const std::byte> payload, const LogsDecodeLimits& limits) const = 0;
};

}  // namespace microtel::internal
