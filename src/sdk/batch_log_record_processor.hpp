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
#include <memory>
#include <vector>

namespace microtel::sdk
{

/// @brief A queued log record paired with the scope of the logger that
///        emitted it.
struct QueuedLog
{
    LogRecord record;
    internal::InstrumentationScope scope;
};

/// @brief Asynchronous batching log record processor.
///
/// Queues emitted records from `OnEmit` and drains them on a dedicated worker
/// thread in batches of up to `max_export_batch_size`. Draining is triggered by
/// the `schedule_delay` timer, the queue reaching `max_export_batch_size`, or an
/// explicit `ForceFlush` / `Shutdown`. On drain, queued records are grouped by
/// `(Resource, InstrumentationScope)` into one `LogBatchHandle` per scope
/// (design §2), each handed to the exporter.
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

    // ForceFlush, Shutdown, SetOptions and JoinWorker come from
    // BatchProcessorBase.

private:
    /// @brief Whether a record may be queued now: not after `Shutdown`, and
    ///        on a full queue only under `DropOldest`, which evicts the oldest
    ///        to make room. Counts the drop either way. Called with `m_mu`
    ///        held.
    [[nodiscard]] bool AdmitLocked() noexcept;
    /// @brief Group a drained batch by scope and hand each group to the
    ///        exporter. Worker thread, no lock held (`BatchProcessorBase`).
    void ExportBatch(std::vector<QueuedLog> batch) noexcept;
    /// @brief A log record charges nothing: this processor has no byte budget.
    [[nodiscard]] static constexpr std::size_t BytesOf(const QueuedLog& /*item*/) noexcept
    {
        return 0;
    }
    /// @brief Count one dropped record against `reason`. No-op without a
    ///        sink. Lock-free, so it is safe to call under `m_mu`
    ///        (`docs/threading-model.md` §4).
    void RecordDropped(DropReason reason) noexcept;

    internal::ILogExporter* m_exporter;
    std::shared_ptr<const Resource> m_resource;
    internal::IDiagnosticsSink* m_diag;
};

}  // namespace microtel::sdk
