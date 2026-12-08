// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/clock.hpp"
#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/metric_encoder.hpp"
#include "microtel/internal/metric_exporter.hpp"
#include "microtel/internal/wire_codec.hpp"
#include "microtel/provider.hpp"

#include "exporter/otlp_exporter_base.hpp"
#include "exporter/retry_policy.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace microtel::exporter
{

/// @brief Default most data points in one joined metrics request: the trace
///        exporter's default request size, in points.
inline constexpr std::size_t kDefaultMaxPointsPerRequest = 512;

/// @brief Default points budget of the metric exporter's queue: 256 requests'
///        worth at the default request size, as the trace exporter's span
///        budget is 256 batches' (issue #345).
inline constexpr std::size_t kDefaultMaxQueuedPoints = 256 * kDefaultMaxPointsPerRequest;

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
    /// @brief Most data points summed over the queued batches. A batch that
    ///        would take the queue past it is refused like one that finds the
    ///        queue full (`Dropped`, `queue_full` per point); the limit is a
    ///        ceiling the queue may reach. `max_queue_size` still bounds the
    ///        batches, those of no point included.
    std::size_t max_queued_points = kDefaultMaxQueuedPoints;
    /// @brief Most data points one export request may carry when the worker
    ///        joins a drain's batches into one request (`trace` exporter:
    ///        `max_spans_per_request`). A batch is never split: one larger
    ///        than this goes as a request of its own.
    std::size_t max_points_per_request = kDefaultMaxPointsPerRequest;
    /// @brief Most encoded bytes one joined request may carry; 0 for no cap.
    ///        A join stops before the batch that would take the request past
    ///        it; a batch over it alone still goes alone and whole.
    std::size_t max_request_bytes = 0;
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
/// **One drain, joined.** The batches the worker drains together are joined
/// into one `ExportMetricsServiceRequest`, up to `max_points_per_request`
/// points and `max_request_bytes` bytes, by concatenating their encodings
/// (`wire::ConcatenateMetricsRequests`), as the trace exporter does
/// (`docs/leaf-concentrator-design.md` §3.6.1). A concentrator's collection
/// is one batch per leaf, so this is what keeps it to a few requests. When a
/// drain needs more than one request they go one after another, in queue
/// order, each resolved, retries included, before the next is sent, so the
/// order of one stream's points on the wire is the queue's. They share one
/// deadline, `export_deadline` from the drain's start, restarted by each
/// request delivered: once it has passed, or once `Shutdown` has stopped
/// waiting, the rest are not sent, and each of their batches is counted as
/// failed (`retry_budget_exhausted`). So a collector that has gone quiet costs
/// the drain one `export_deadline` and its retries, while one that answers,
/// if only on a retry after a restart, gets the whole drain.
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

    /// @brief The batches `[first, first + count)` of one drain, as one
    ///        request.
    struct RequestRange
    {
        std::size_t first = 0;
        std::size_t count = 0;
    };

    /// @brief Split one drain into requests by points and, when set, encoded
    ///        size. @p parts are the batches' encodings, index for index.
    [[nodiscard]] std::vector<RequestRange> GroupIntoRequests(
        const std::vector<internal::MetricBatchHandle>& batches,
        const std::vector<internal::EncodedPayload>& parts) const;
    /// @brief Encode the batches of @p request and join them, for a retry.
    [[nodiscard]] internal::EncodedPayload EncodeRequest(
        const std::vector<internal::MetricBatchHandle>& batches, const RequestRange& request);
    /// @brief The data points of @p batch.
    [[nodiscard]] static std::size_t PointCount(const internal::MetricBatchHandle& batch) noexcept;

    /// @name `OtlpExporterBase` hooks.
    /// @{
    /// @brief A batch's items are its data points: what `queue_full` and
    ///        `post_shutdown` count, and what the budget holds.
    [[nodiscard]] static std::size_t ItemCount(const internal::MetricBatchHandle& batch) noexcept
    {
        return PointCount(batch);
    }
    [[nodiscard]] bool AdmitsLocked(std::uint64_t points) const noexcept
    {
        return m_queued_points + points <= m_config.max_queued_points;
    }
    void OnQueuedLocked(std::uint64_t points) noexcept
    {
        m_queued_points += points;
    }
    /// @brief The whole queue was taken, so the whole budget is free again.
    void OnDrainedLocked() noexcept
    {
        m_queued_points = 0;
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
    /// Summed points of the queued batches, held against `max_queued_points`.
    /// Guarded by the base's queue mutex.
    std::uint64_t m_queued_points = 0;
};

}  // namespace microtel::exporter
