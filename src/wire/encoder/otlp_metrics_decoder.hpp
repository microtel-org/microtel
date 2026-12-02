// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/expected.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"

#include "wire/encoder/decode_arena.hpp"

#include <cstddef>
#include <span>
#include <vector>

namespace microtel::wire
{

/// @brief The upb implementation of `IOtlpMetricsDecoder`, behind the leaf
///        receiver's metrics ingest (`docs/leaf-metrics-logs-design.md` §4.1).
///
/// Built as `OtlpTraceDecoder` is (ICP 0031 Decision 5): no upb type appears
/// here; each `Decode` builds one arena over a counting allocator that refuses
/// to grow past `MetricsDecodeLimits::max_arena_bytes`, runs `upb_Decode` with
/// `max_depth`, counts the data points before copying anything, copies what it
/// needs into `MetricRecord`s, and frees the arena before returning
/// (`docs/memory-model.md` §3.1). Strings are copied, never aliased.
///
/// Only compiled with `MICROTEL_WITH_CONCENTRATOR=ON`.
///
/// @threadsafety Thread-safe: stateless, `Decode` is `const` — unless built
///               with an `ArenaStats` observer, which every call writes.
class OtlpMetricsDecoder final : public internal::IOtlpMetricsDecoder
{
public:
    /// @brief What one `Decode` call's arena cost, for tests and the fuzzer.
    using ArenaStats = DecodeArenaStats;

    OtlpMetricsDecoder() noexcept = default;

    /// @brief A decoder that reports each call's arena use.
    /// @param observe borrowed; overwritten at the end of every `Decode`.
    ///                Must outlive the decoder. With it set the decoder is no
    ///                longer safe to call from several threads at once.
    explicit OtlpMetricsDecoder(ArenaStats* observe) noexcept;

    ~OtlpMetricsDecoder() noexcept override = default;

    OtlpMetricsDecoder(const OtlpMetricsDecoder&) = delete;
    OtlpMetricsDecoder& operator=(const OtlpMetricsDecoder&) = delete;
    OtlpMetricsDecoder(OtlpMetricsDecoder&&) = delete;
    OtlpMetricsDecoder& operator=(OtlpMetricsDecoder&&) = delete;

    [[nodiscard]] Expected<std::vector<internal::DecodedResourceMetrics>, internal::DecodeFailure>
    Decode(std::span<const std::byte> payload,
           const internal::MetricsDecodeLimits& limits) const override;

private:
    ArenaStats* m_observe = nullptr;
};

}  // namespace microtel::wire
