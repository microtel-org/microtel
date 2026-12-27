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

#include "common/saturating.hpp"
#include "exporter/otlp_exporter_base.hpp"
#include "exporter/retry_policy.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace microtel::exporter
{

/// @brief How many full processor batches the leaf log queue holds, as the
///        trace exporter's does.
inline constexpr std::size_t kQueuedFullLeafLogBatches = 256;

/// @brief Default most log records in one joined request: the default
///        `BatchOptions::max_export_batch_size`.
inline constexpr std::size_t kDefaultMaxRecordsPerRequest = 512;

/// @brief The leaf log queue's budget in records, for a processor that
///        cuts batches of @p max_export_batch_size records:
///        `kQueuedFullLeafLogBatches` of them, saturated.
///
/// In records, not batches, because a processor drain becomes one batch per
/// `(Resource, scope)` group: hundreds of small ones from hundreds of leaves
/// (issue #345, for traces).
[[nodiscard]] constexpr std::size_t QueuedRecordBudget(std::size_t max_export_batch_size) noexcept
{
    return common::SaturatingMultiply(kQueuedFullLeafLogBatches, max_export_batch_size);
}

/// @brief Configuration for `OtlpLeafLogExporter`.
struct OtlpLeafLogExporterConfig
{
    /// @brief Maximum number of log batches held in the worker queue.
    /// `Export` returns `Dropped` when the queue is at capacity. Every batch
    /// the processor hands over carries at least one record, so at its
    /// default, equal to `max_queued_records`, this never binds before the
    /// record budget.
    std::size_t max_queue_size = QueuedRecordBudget(kDefaultMaxRecordsPerRequest);
    /// @brief Most log records summed over the queued batches. A batch that
    ///        would take the queue past it is refused like one that finds the
    ///        queue full (`Dropped`, `queue_full` per record); the limit is a
    ///        ceiling the queue may reach. A batch larger than the whole
    ///        budget is accepted only when no record is queued, so that a
    ///        `SetBatchOptions` raising the batch size past the budget fixed
    ///        at build time does not refuse every batch. `SdkBuilder` sets it
    ///        to `QueuedRecordBudget(BatchOptions::max_export_batch_size)`.
    std::size_t max_queued_records = QueuedRecordBudget(kDefaultMaxRecordsPerRequest);
    /// @brief Most log records one export request may carry when the worker
    ///        joins a drain's batches into one request. A batch is never
    ///        split: one larger than this goes as a request of its own.
    ///        `SdkBuilder` sets it to `BatchOptions::max_export_batch_size`.
    std::size_t max_records_per_request = kDefaultMaxRecordsPerRequest;
    /// @brief Most encoded bytes one joined request may carry; 0 for no cap.
    ///        A join stops before the batch that would take the request past
    ///        it; a batch over it alone still goes alone and whole.
    ///        `SdkBuilder` sets it from
    ///        `ExportTransportOptions::max_request_bytes` for an application
    ///        transport, and leaves it 0 for HTTP and gRPC.
    std::size_t max_request_bytes = 0;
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

/// @brief The export pipeline of a concentrator's leaf logs (ICP 0056).
///
/// The log batches that carry a leaf's Resource, as `LeafLogRouter` hands them
/// over; the Provider's own go through `OtlpLogExporter`, on another worker
/// and another queue.
///
/// Owns a worker thread. `Export` is non-blocking: it enqueues the batch and
/// returns immediately.
///
/// **One drain, joined.** A processor drain from many leaves is one small
/// batch per leaf. The batches the worker drains together are joined into one
/// `ExportLogsServiceRequest`, up to `max_records_per_request` records and
/// `max_request_bytes` bytes, by concatenating their encodings
/// (`wire::ConcatenateLogsRequests`), as the trace and metric exporters do
/// (`docs/leaf-concentrator-design.md` §3.6.1). Requests go one after another
/// in queue order, each resolved, retries included, before the next, so one
/// stream's records reach the collector in order. Each has its own
/// `export_deadline` and retries, unlike the metric exporter's, so one that
/// fails does not cost the rest of the drain. Once `Shutdown` has stopped
/// waiting the rest are not sent, and each of their batches is counted as
/// failed (`retry_budget_exhausted`).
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
/// @see docs/icps/0056-leaf-log-requests-join.md
class OtlpLeafLogExporter final
    : public OtlpExporterBase<OtlpLeafLogExporter, internal::ILogExporter, internal::LogBatchHandle>
{
public:
    /// @param diag non-owning diagnostics sink, or `nullptr` to disable drop
    ///        and batch accounting. Borrowed for the exporter's lifetime.
    /// @param clock non-owning steady clock for the retry budget, or `nullptr`
    ///        for `std::chrono::steady_clock`. Borrowed, as `diag` is.
    explicit OtlpLeafLogExporter(internal::ILogEncoder* encoder,
                                 internal::IWireCodec* codec,
                                 OtlpLeafLogExporterConfig config = {},
                                 internal::IDiagnosticsSink* diag = nullptr,
                                 internal::ISteadyClock* clock = nullptr) noexcept;

    ~OtlpLeafLogExporter() noexcept override;

    OtlpLeafLogExporter(const OtlpLeafLogExporter&) = delete;
    OtlpLeafLogExporter& operator=(const OtlpLeafLogExporter&) = delete;
    OtlpLeafLogExporter(OtlpLeafLogExporter&&) = delete;
    OtlpLeafLogExporter& operator=(OtlpLeafLogExporter&&) = delete;

private:
    using Base =
        OtlpExporterBase<OtlpLeafLogExporter, internal::ILogExporter, internal::LogBatchHandle>;
    friend Base;

    /// @brief `OtlpExporterBase` hook: encode and send one drain's batches.
    /// @param delivered appended to, one entry per batch in order: whether it
    ///        was exported. Kept by the caller if this throws part-way.
    void ProcessBatches(std::vector<internal::LogBatchHandle>& batches,
                        std::vector<bool>& delivered);

    /// @name `OtlpExporterBase` hooks.
    /// @{
    /// @brief A batch's items are its records: what `queue_full` and
    ///        `post_shutdown` count, and what the budget holds.
    [[nodiscard]] static std::size_t ItemCount(const internal::LogBatchHandle& batch) noexcept
    {
        return batch.Records().size();
    }
    [[nodiscard]] bool AdmitsLocked(std::uint64_t records) const noexcept
    {
        return m_queued_records == 0 || m_queued_records + records <= m_config.max_queued_records;
    }
    void OnQueuedLocked(std::uint64_t records) noexcept
    {
        m_queued_records += records;
    }
    /// @brief The whole queue was taken, so the whole budget is free again.
    void OnDrainedLocked() noexcept
    {
        m_queued_records = 0;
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
    OtlpLeafLogExporterConfig m_config;
    /// Summed records of the queued batches, held against
    /// `max_queued_records`. Guarded by the base's queue mutex.
    std::uint64_t m_queued_records = 0;
};

}  // namespace microtel::exporter
