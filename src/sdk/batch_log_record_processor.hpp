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

#include "sdk/batch_processor_base.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace microtel::sdk
{

/// @brief A queued log record paired with the scope of the logger that
///        emitted it and, for a leaf's record, the leaf's Resource.
struct QueuedLog
{
    LogRecord record;
    internal::InstrumentationScope scope;
    /// Null for the SDK's own records, which are exported under the
    /// processor's Resource: moving a null `shared_ptr` through the queue
    /// touches no reference count, so `Logger::Emit` pays none.
    std::shared_ptr<const Resource> resource{};
};

/// @brief Asynchronous batching log record processor.
///
/// Queues emitted records from `OnEmit` and drains them on a dedicated worker
/// thread in batches of up to `max_export_batch_size`. Draining is triggered by
/// the `schedule_delay` timer, the queue reaching `max_export_batch_size`, or an
/// explicit `ForceFlush` / `Shutdown`. On drain, queued records are grouped by
/// `(Resource, InstrumentationScope)` into one `LogBatchHandle` per group
/// (`docs/logs-design.md` §2), each handed to the exporter. A Resource is
/// compared by pointer, since the leaf receiver shares one object per leaf.
///
/// The logs analogue of `BatchSpanProcessor`, sharing its worker lifecycle
/// (`BatchProcessorBase`) and reusing `BatchOptions` (queue / batch / delay /
/// drop policy). It keeps no byte budget.
///
/// **Lifetime.** The exporter is a non-owning reference. The caller keeps it
/// alive until the processor is shut down and `JoinWorker` has returned;
/// after that the processor never reaches it, so it may outlive the exporter.
///
/// @threadsafety Thread-safe — `OnEmit` / `ForceFlush` / `Shutdown` may be
///               called concurrently from multiple threads.
class BatchLogRecordProcessor final
    : public BatchProcessorBase<BatchLogRecordProcessor, internal::ILogRecordProcessor, QueuedLog>
{
    using Base =
        BatchProcessorBase<BatchLogRecordProcessor, internal::ILogRecordProcessor, QueuedLog>;
    friend Base;

public:
    /// @param exporter non-owning; must stay alive until `Shutdown` and
    ///        `JoinWorker` have returned.
    /// @param resource shared with every batch of records that carry no
    ///        Resource of their own. Not null.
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
    void OnEmit(LogRecord&& record,
                const internal::InstrumentationScope& scope,
                std::shared_ptr<const Resource> resource) noexcept override;

    /// @brief `OnEmit`, saying whether the record was queued, as
    ///        `BatchSpanProcessor::Enqueue` does for spans.
    ///
    /// @param resource the record's own, or `nullptr` for the processor's.
    /// @return true if @p record was queued, even if `DropOldest` evicted
    ///         others for it; false if it was dropped, and counted, because
    ///         the queue was full under `DropNewest`, there was no memory to
    ///         queue it (both `QueueFull`), or the processor has been shut
    ///         down (`PostShutdown`).
    [[nodiscard]] bool Enqueue(LogRecord&& record,
                               const internal::InstrumentationScope& scope,
                               std::shared_ptr<const Resource> resource) noexcept;

    // ForceFlush, Shutdown, SetOptions and JoinWorker come from
    // BatchProcessorBase.

private:
    /// @brief `Enqueue`, which counts the record if this throws.
    /// @throws std::bad_alloc or std::length_error, the queue unchanged.
    [[nodiscard]] bool TryEnqueue(LogRecord&& record,
                                  const internal::InstrumentationScope& scope,
                                  std::shared_ptr<const Resource> resource);
    /// @brief Whether a record may be queued now: not after `Shutdown`, and
    ///        on a full queue only under `DropOldest`, which evicts the oldest
    ///        to make room. Counts every record dropped. Called with `m_mu`
    ///        held.
    /// @param evicted takes the last record evicted, for the caller to destroy
    ///        off the lock. When a lowered `max_queue_size` evicts several,
    ///        the earlier ones are destroyed under it: keeping them all would
    ///        need an allocation, for a case only `SetOptions` can cause.
    [[nodiscard]] bool AdmitLocked(std::optional<QueuedLog>& evicted) noexcept;
    /// @brief Group a drained batch by Resource and scope and hand each group
    ///        to the exporter. A drain there is no memory to group is
    ///        dropped, and counted as `QueueFull`. Worker thread, no lock held
    ///        (`BatchProcessorBase`).
    void ExportBatch(std::vector<QueuedLog> batch) noexcept;
    /// @brief A log record charges nothing: this processor has no byte budget.
    [[nodiscard]] static constexpr std::size_t BytesOf(const QueuedLog& /*item*/) noexcept
    {
        return 0;
    }
    /// @brief Count `n` dropped records against `reason`. No-op without a
    ///        sink. Lock-free, so it is safe to call under `m_mu`
    ///        (`docs/threading-model.md` §4).
    void RecordDropped(DropReason reason, std::uint64_t n = 1) noexcept;

    internal::ILogExporter* m_exporter;
    std::shared_ptr<const Resource> m_resource;
    internal::IDiagnosticsSink* m_diag;
};

}  // namespace microtel::sdk
