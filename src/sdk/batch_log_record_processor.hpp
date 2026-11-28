// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/batch.hpp"  // InstrumentationScope
#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/log_exporter.hpp"
#include "microtel/internal/log_record_processor.hpp"
#include "microtel/log_record.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sdk_builder.hpp"  // BatchOptions
#include "microtel/status.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace microtel::sdk
{

/// @brief Asynchronous batching log record processor.
///
/// Queues emitted records from `OnEmit` and drains them on a dedicated worker
/// thread in batches of up to `max_export_batch_size`. Draining is triggered by
/// the `schedule_delay` timer, the queue reaching `max_export_batch_size`, or an
/// explicit `ForceFlush` / `Shutdown`. On drain, queued records are grouped by
/// `(Resource, InstrumentationScope)` into one `LogBatchHandle` per scope
/// (design §2), each handed to the exporter.
///
/// The logs analogue of `BatchSpanProcessor`, sharing its concurrency structure
/// and reusing `BatchOptions` (queue / batch / delay / drop policy).
///
/// **Lifetime.** The exporter is a non-owning reference. The caller keeps it
/// alive until the processor is shut down and `JoinWorker` has returned;
/// after that the processor never reaches it, so it may outlive the exporter.
///
/// @threadsafety Thread-safe — `OnEmit` / `ForceFlush` / `Shutdown` may be
///               called concurrently from multiple threads.
class BatchLogRecordProcessor final : public internal::ILogRecordProcessor
{
public:
    /// @param exporter non-owning; must stay alive until `Shutdown` and
    ///        `JoinWorker` have returned.
    /// @param resource shared with every batch this processor emits.
    /// @param opts queue capacity, batch size, schedule delay, drop policy.
    /// @param diag non-owning diagnostics sink, or `nullptr` to disable drop
    ///        accounting. Borrowed for the processor's lifetime.
    BatchLogRecordProcessor(internal::ILogExporter* exporter,
                            std::shared_ptr<const Resource> resource,
                            BatchOptions opts,
                            internal::IDiagnosticsSink* diag = nullptr) noexcept;

    ~BatchLogRecordProcessor() noexcept override;

    BatchLogRecordProcessor(const BatchLogRecordProcessor&) = delete;
    BatchLogRecordProcessor& operator=(const BatchLogRecordProcessor&) = delete;
    BatchLogRecordProcessor(BatchLogRecordProcessor&&) = delete;
    BatchLogRecordProcessor& operator=(BatchLogRecordProcessor&&) = delete;

    void OnEmit(LogRecord&& record, const internal::InstrumentationScope& scope) noexcept override;

    [[nodiscard]] microtel::Status ForceFlush(std::chrono::milliseconds timeout) noexcept override;
    [[nodiscard]] microtel::Status Shutdown(std::chrono::milliseconds timeout) noexcept override;

    /// @brief Retune the batching knobs while the processor runs (ICP 0026).
    ///
    /// The log-side twin of `BatchSpanProcessor::SetOptions`, with the same
    /// contract: take `m_mu`, assign `m_opts`, notify the worker so it
    /// re-evaluates against the new `max_export_batch_size`. Validation is the
    /// caller's — `SdkProvider::SetBatchOptions` rejects an incoherent `opts`
    /// before reaching this.
    ///
    /// @param opts borrowed; copied under the lock. Not retained.
    ///
    /// @threadsafety Thread-safe.
    /// @noexcept
    void SetOptions(const BatchOptions& opts) noexcept;

    /// @brief Wait, without a timeout, for the worker to exit.
    ///
    /// `Shutdown` waits only up to its timeout, so its worker may still be
    /// inside the exporter when it returns. `SdkProvider` shares this
    /// processor with its loggers (`LogPipeline`), so it may outlive the
    /// exporter; `~SdkProvider` calls this before the exporter is destroyed.
    /// Call only after `Shutdown`, or it blocks until someone else calls it.
    ///
    /// @threadsafety Not thread-safe with itself, nor with the destructor.
    void JoinWorker() noexcept;

private:
    /// A queued record paired with the scope of the logger that emitted it.
    struct QueuedLog
    {
        LogRecord record;
        internal::InstrumentationScope scope;
    };

    struct WakeResult
    {
        std::vector<QueuedLog> batch;
        bool done = false;
        std::size_t pending_flush_seq{0};
    };

    WakeResult WaitAndCollect() noexcept;
    [[nodiscard]] bool JoinWithTimeout(std::chrono::milliseconds timeout) noexcept;
    void WorkerLoop() noexcept;
    void ExportBatch(std::vector<QueuedLog> batch) noexcept;
    /// @brief Count one dropped record against `reason`. No-op without a
    ///        sink. Lock-free, so it is safe to call under `m_mu`
    ///        (`docs/threading-model.md` §4).
    void RecordDropped(DropReason reason) noexcept;

    internal::ILogExporter* m_exporter;
    std::shared_ptr<const Resource> m_resource;
    /// Guarded by `m_mu` (ICP 0026), for the same reason as
    /// `BatchSpanProcessor::m_opts`: every read is already inside the lock —
    /// `OnEmit` and `WaitAndCollect` — and `SetOptions` now writes it while
    /// the worker runs, so no read may be cached across a release.
    BatchOptions m_opts;
    internal::IDiagnosticsSink* m_diag;

    std::mutex m_mu;
    std::condition_variable m_cv;
    std::deque<QueuedLog> m_queue;
    bool m_shutdown{false};
    std::size_t m_flush_seq{0};
    std::size_t m_flush_done_seq{0};
    std::condition_variable m_flush_cv;

    /// Guards `m_done`, the worker-exited flag `Shutdown` waits on. A leaf:
    /// held for the flag's read or write, never with `m_mu`.
    std::mutex m_done_mu;
    std::condition_variable m_done_cv;
    bool m_done{false};

    std::thread m_worker;
};

}  // namespace microtel::sdk
