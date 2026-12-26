// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/clock.hpp"
#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_encoder.hpp"
#include "microtel/internal/log_exporter.hpp"
#include "microtel/internal/wire_codec.hpp"
#include "microtel/provider.hpp"

#include "exporter/otlp_exporter_base.hpp"
#include "exporter/retry_policy.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <vector>

namespace microtel::exporter
{

/// @brief Configuration for `OtlpLogExporter`.
struct OtlpLogExporterConfig
{
    /// @brief Maximum number of log batches held in the worker queue.
    /// `Export` returns `Dropped` when the queue is at capacity.
    std::size_t max_queue_size = 256;
    /// @brief Per-export deadline passed to `IWireCodec::SendAll`.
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

/// @brief Logs export pipeline — the logs analogue of `OtlpExporter`.
///
/// Owns a worker thread. `Export` is non-blocking: it enqueues the batch and
/// returns immediately. The worker drains the queue, encodes each batch via
/// `ILogEncoder`, and submits the encoded bytes to `IWireCodec::SendAll`.
///
/// The `IWireCodec` must be pointed at the OTLP logs endpoint (`/v1/logs` for
/// HTTP, the logs gRPC path for gRPC-over-HTTP/2).
///
/// A retryable failure is retried by `RetryEngine`, the engine the trace
/// exporter uses: same classification, backoff, budget and drop accounting.
///
/// **Dependencies (all non-owning):**
/// - `ILogEncoder` — required.
/// - `IWireCodec` — required; must be connected before the first `Export` call.
///
/// The queue, worker, flush and shutdown machinery is `OtlpExporterBase`'s,
/// shared with the other two signals' exporters.
///
/// @threadsafety `Export` is thread-safe. `ForceFlush` and `Shutdown` are
///   caller-thread-safe and idempotent.
/// @see docs/logs-design.md §3
class OtlpLogExporter final
    : public OtlpExporterBase<OtlpLogExporter, internal::ILogExporter, internal::LogBatchHandle>
{
public:
    /// @param diag non-owning diagnostics sink, or `nullptr` to disable drop
    ///        and batch accounting. Borrowed for the exporter's lifetime.
    /// @param clock non-owning steady clock for the retry budget, or `nullptr`
    ///        for `std::chrono::steady_clock`. Borrowed, as `diag` is.
    explicit OtlpLogExporter(internal::ILogEncoder* encoder,
                             internal::IWireCodec* codec,
                             OtlpLogExporterConfig config = {},
                             internal::IDiagnosticsSink* diag = nullptr,
                             internal::ISteadyClock* clock = nullptr) noexcept;

    ~OtlpLogExporter() noexcept override;

    OtlpLogExporter(const OtlpLogExporter&) = delete;
    OtlpLogExporter& operator=(const OtlpLogExporter&) = delete;
    OtlpLogExporter(OtlpLogExporter&&) = delete;
    OtlpLogExporter& operator=(OtlpLogExporter&&) = delete;

private:
    using Base =
        OtlpExporterBase<OtlpLogExporter, internal::ILogExporter, internal::LogBatchHandle>;
    friend Base;

    /// @brief `OtlpExporterBase` hook: encode and send one drain's batches.
    /// @param delivered appended to, one entry per batch in order: whether it
    ///        was exported. Kept by the caller if this throws part-way.
    void ProcessBatches(std::vector<internal::LogBatchHandle>& batches,
                        std::vector<bool>& delivered);

    /// @name `OtlpExporterBase` hooks.
    /// @{
    [[nodiscard]] static std::size_t ItemCount(const internal::LogBatchHandle& batch) noexcept
    {
        return batch.Records().size();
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

    internal::ILogEncoder* m_encoder;
    internal::IWireCodec* m_codec;
    OtlpLogExporterConfig m_config;
};

}  // namespace microtel::exporter
