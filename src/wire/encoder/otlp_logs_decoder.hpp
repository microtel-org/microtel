// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/expected.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"

#include "wire/encoder/decode_arena.hpp"

#include <cstddef>
#include <span>
#include <vector>

namespace microtel::wire
{

/// @brief The upb implementation of `IOtlpLogsDecoder`, behind the leaf
///        receiver's logs ingest (`docs/leaf-metrics-logs-design.md` §4.1).
///
/// Built as `OtlpTraceDecoder` is (ICP 0031 Decision 5): no upb type appears
/// here; each `Decode` builds one arena over a counting allocator that refuses
/// to grow past `LogsDecodeLimits::max_arena_bytes`, runs `upb_Decode` with
/// `max_depth`, counts the log records before copying anything, copies what it
/// needs into `LogRecord`s, and frees the arena before returning
/// (`docs/memory-model.md` §3.1). Strings are copied, never aliased.
///
/// Only compiled with `MICROTEL_WITH_CONCENTRATOR=ON`.
///
/// @threadsafety Thread-safe: stateless, `Decode` is `const` — unless built
///               with an `ArenaStats` observer, which every call writes.
class OtlpLogsDecoder final : public internal::IOtlpLogsDecoder
{
public:
    /// @brief What one `Decode` call's arena cost, for tests and the fuzzer.
    using ArenaStats = DecodeArenaStats;

    OtlpLogsDecoder() noexcept = default;

    /// @brief A decoder that reports each call's arena use.
    /// @param observe borrowed; overwritten at the end of every `Decode`.
    ///                Must outlive the decoder. With it set the decoder is no
    ///                longer safe to call from several threads at once.
    explicit OtlpLogsDecoder(ArenaStats* observe) noexcept;

    ~OtlpLogsDecoder() noexcept override = default;

    OtlpLogsDecoder(const OtlpLogsDecoder&) = delete;
    OtlpLogsDecoder& operator=(const OtlpLogsDecoder&) = delete;
    OtlpLogsDecoder(OtlpLogsDecoder&&) = delete;
    OtlpLogsDecoder& operator=(OtlpLogsDecoder&&) = delete;

    [[nodiscard]] Expected<std::vector<internal::DecodedResourceLogs>, internal::DecodeFailure>
    Decode(std::span<const std::byte> payload,
           const internal::LogsDecodeLimits& limits) const override;

private:
    ArenaStats* m_observe = nullptr;
};

}  // namespace microtel::wire
