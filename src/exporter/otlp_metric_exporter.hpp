// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/clock.hpp"
#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/metric_encoder.hpp"
#include "microtel/internal/metric_exporter.hpp"
#include "microtel/internal/wire_codec.hpp"
#include "microtel/internal/wire_result.hpp"
#include "microtel/provider.hpp"

#include "exporter/otlp_exporter_base.hpp"
#include "exporter/retry_policy.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <vector>

namespace microtel::exporter
{

/// @brief Configuration for `OtlpMetricExporter`.
struct OtlpMetricExporterConfig
{
    /// @brief Maximum number of metric batches held in the worker queue.
    /// `Export` returns `Dropped` when the queue is at capacity.
    std::size_t max_queue_size = 256;
    /// @brief Per-export deadline passed to `IWireCodec::Send`.
    std::chrono::milliseconds export_deadline{std::chrono::seconds(10)};
    /// @brief Retry / backoff policy — the same engine and defaults as traces.
    RetryPolicyConfig retry_policy{};
    /// @brief Called once from `Shutdown`, on the thread running it, when the
    /// drain wait expires, before the worker is joined; empty for none. The
    /// SDK sets it for an application `ExportTransport`, to call its `Cancel`
    /// and wake a `Send` the worker would otherwise be joined inside
    /// (ICP 0036 Decision 2). Must not block.
    std::function<void()> on_shutdown_timeout{};
};

/// @brief Metrics export pipeline — the metrics analogue of `OtlpExporter`.
///
/// Owns a worker thread. `Export` is non-blocking: it enqueues the batch and
/// returns immediately. The worker drains the queue, encodes each batch via
/// `IMetricEncoder`, and submits the encoded bytes to `IWireCodec::Send`.
///
/// The `IWireCodec` must be pointed at the OTLP metrics endpoint
/// (`/v1/metrics` for HTTP, metrics gRPC path for gRPC-over-HTTP/2).
///
/// A retryable failure is retried by `RetryEngine`, the engine the trace
/// exporter uses: same classification, backoff, budget and drop accounting.
///
/// **Dependencies (all non-owning):**
/// - `IMetricEncoder` — required.
/// - `IWireCodec` — required; must be connected before first `Export` call.
///
/// The queue, worker, flush and shutdown machinery is `OtlpExporterBase`'s,
/// shared with the other two signals' exporters.
///
/// @threadsafety `Export` is thread-safe. `ForceFlush` and `Shutdown` are
///   caller-thread-safe and idempotent.
class OtlpMetricExporter final : public OtlpExporterBase<OtlpMetricExporter,
                                                         internal::IMetricExporter,
                                                         internal::MetricBatchHandle>
{
public:
    /// @param diag non-owning diagnostics sink, or `nullptr` to disable drop
    ///        and batch accounting. Borrowed for the exporter's lifetime.
    /// @param clock non-owning steady clock for the retry budget, or `nullptr`
    ///        for `std::chrono::steady_clock`. Borrowed, as `diag` is.
    explicit OtlpMetricExporter(internal::IMetricEncoder* encoder,
                                internal::IWireCodec* codec,
                                OtlpMetricExporterConfig config = {},
                                internal::IDiagnosticsSink* diag = nullptr,
                                internal::ISteadyClock* clock = nullptr) noexcept;

    ~OtlpMetricExporter() noexcept override;

    OtlpMetricExporter(const OtlpMetricExporter&) = delete;
    OtlpMetricExporter& operator=(const OtlpMetricExporter&) = delete;
    OtlpMetricExporter(OtlpMetricExporter&&) = delete;
    OtlpMetricExporter& operator=(OtlpMetricExporter&&) = delete;

private:
    using Base = OtlpExporterBase<OtlpMetricExporter,
                                  internal::IMetricExporter,
                                  internal::MetricBatchHandle>;
    friend Base;

    /// @brief `OtlpExporterBase` hook: encode and send one drain's batches.
    /// @param delivered appended to, one entry per batch in order: whether it
    ///        was exported. Kept by the caller if this throws part-way.
    void ProcessBatches(std::vector<internal::MetricBatchHandle>& batches,
                        std::vector<bool>& delivered);

    /// @brief `SendAll`, a round at a time, no round larger than the transport
    ///        takes at once. One result per payload, in order.
    [[nodiscard]] std::vector<internal::WireResult> SendInRounds(
        std::vector<internal::EncodedPayload> payloads);

    /// @name `OtlpExporterBase` hooks.
    /// @{
    [[nodiscard]] static std::size_t ItemCount(const internal::MetricBatchHandle& batch) noexcept
    {
        return batch.Metrics().size();
    }
    [[nodiscard]] std::size_t MaxQueueSize() const noexcept
    {
        return m_config.max_queue_size;
    }
    [[nodiscard]] const std::function<void()>& OnShutdownTimeout() const noexcept
    {
        return m_config.on_shutdown_timeout;
    }
    /// @}

    internal::IMetricEncoder* m_encoder;
    internal::IWireCodec* m_codec;
    OtlpMetricExporterConfig m_config;
};

}  // namespace microtel::exporter
