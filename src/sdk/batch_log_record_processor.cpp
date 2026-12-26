// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/batch_log_record_processor.hpp"

#include "microtel/internal/log_batch.hpp"
#include "microtel/status.hpp"

#include "sdk/group_index.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace microtel::sdk
{

namespace
{

/// The records of one drain that share a Resource and a scope.
struct LogGroup
{
    std::shared_ptr<const Resource> owner;
    std::size_t first = 0;  ///< the batch slot whose scope the group takes
    std::vector<LogRecord> records;
    std::size_t count = 0;
};

/// @brief Move a drained batch's records into one group per
///        (Resource, InstrumentationScope), in first-seen order.
///
/// Two passes, as in `BatchSpanProcessor::ExportBatch`, so that each group's
/// vector is allocated once, at its final size. The scopes stay in @p batch,
/// which @p index borrows their strings from.
///
/// @param own the Resource of a record that carries none.
/// @param index empty; the caller clears it before @p batch goes, even if this
///        throws.
/// @throws std::bad_alloc or std::length_error; records already moved out of
///         @p batch are then lost.
[[nodiscard]] std::vector<LogGroup> GroupRecords(std::vector<QueuedLog>& batch,
                                                 const std::shared_ptr<const Resource>& own,
                                                 GroupIndex& index)
{
    std::vector<LogGroup> groups;
    std::vector<std::size_t> group_of;
    group_of.reserve(batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
        const QueuedLog& item = batch[i];
        const std::shared_ptr<const Resource>& owner =
            item.resource != nullptr ? item.resource : own;
        const std::size_t g = index.FindOrAdd(GroupKey{
            .resource = owner.get(), .name = item.scope.name, .version = item.scope.version});
        if (g == groups.size())
        {
            // The one refcount taken per group, not per record.
            groups.push_back(LogGroup{.owner = owner, .first = i, .records = {}, .count = 0});
        }
        ++groups[g].count;
        group_of.push_back(g);
    }
    for (auto& group : groups)
    {
        group.records.reserve(group.count);
    }
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
        groups[group_of[i]].records.push_back(std::move(batch[i].record));
    }
    return groups;
}

}  // namespace

BatchLogRecordProcessor::BatchLogRecordProcessor(internal::ILogExporter* exporter,
                                                 std::shared_ptr<const Resource> resource,
                                                 BatchOptions opts,
                                                 internal::IDiagnosticsSink* diag) noexcept
    : Base(opts), m_exporter(exporter), m_resource(std::move(resource)), m_diag(diag)
{
    StartWorker();
}

BatchLogRecordProcessor::~BatchLogRecordProcessor() noexcept
{
    ShutdownAndJoinWorker();
}

void BatchLogRecordProcessor::OnEmit(LogRecord&& record,
                                     const internal::InstrumentationScope& scope) noexcept
{
    (void)Enqueue(std::move(record), scope, nullptr);
}

void BatchLogRecordProcessor::OnEmit(LogRecord&& record,
                                     const internal::InstrumentationScope& scope,
                                     std::shared_ptr<const Resource> resource) noexcept
{
    (void)Enqueue(std::move(record), scope, std::move(resource));
}

bool BatchLogRecordProcessor::Enqueue(LogRecord&& record,
                                      const internal::InstrumentationScope& scope,
                                      std::shared_ptr<const Resource> resource) noexcept
{
    // The scope's copy and the ring's growth allocate, and an exception out of
    // this noexcept frame would terminate the host. Either throws before the
    // record is queued; it and its Resource go in the unwind. Neither follows
    // an eviction (the copy comes first, and an evicted record leaves room in
    // the ring), so one record is lost and one is counted.
    try
    {
        return TryEnqueue(std::move(record), scope, std::move(resource));
    }
    catch (const std::exception&)
    {
        RecordDropped(DropReason::QueueFull);
        return false;
    }
}

bool BatchLogRecordProcessor::TryEnqueue(LogRecord&& record,
                                         const internal::InstrumentationScope& scope,
                                         std::shared_ptr<const Resource> resource)
{
    // Built before the lock: the copy of the scope's strings is this caller's,
    // and under `m_mu` every other caller would wait for it. A refused record
    // is then destroyed here, off the lock too.
    QueuedLog item{.record = std::move(record), .scope = scope, .resource = std::move(resource)};

    // Declared before the lock is taken, so destroyed after it is released:
    // it may hold the last reference to a leaf's Resource.
    std::optional<QueuedLog> evicted;
    bool wake = false;
    {
        const std::scoped_lock lock{m_mu};
        if (!AdmitLocked(evicted))
        {
            return false;
        }
        m_queue.PushBack(std::move(item));
        wake = BatchJustFilledLocked();
    }
    if (wake)
    {
        WakeWorker();
    }
    return true;
}

bool BatchLogRecordProcessor::AdmitLocked(std::optional<QueuedLog>& evicted) noexcept
{
    if (m_shutdown)
    {
        RecordDropped(DropReason::PostShutdown);
        return false;
    }
    // Usually one turn: the queue is one record too long. It is more only
    // after SetOptions lowered max_queue_size.
    while (m_queue.Size() >= m_opts.max_queue_size)
    {
        // One record is lost per turn; the policy chooses which one.
        RecordDropped(DropReason::QueueFull);
        if (m_opts.drop_policy != DropPolicy::DropOldest || m_queue.Empty())
        {
            return false;  // DropNewest, or nothing left to evict: the incoming record goes
        }
        evicted = std::move(m_queue.Front());
        m_queue.PopFront();
    }
    return true;
}

void BatchLogRecordProcessor::RecordDropped(DropReason reason, std::uint64_t n) noexcept
{
    if (m_diag != nullptr)
    {
        m_diag->RecordDrop(reason, n);
    }
}

void BatchLogRecordProcessor::ExportBatch(std::vector<QueuedLog> batch) noexcept
{
    // Worker thread only, so one index per worker, reused drain to drain.
    thread_local GroupIndex s_group_index;
    std::vector<LogGroup> groups;
    try
    {
        groups = GroupRecords(batch, m_resource, s_group_index);
    }
    catch (const std::exception&)
    {
        // Only the grouping allocates, so none of the drain has reached the
        // exporter: all of it is lost, and the worker goes on to the next.
        // Only the counter shows it: ForceFlush and Shutdown can still return
        // Completed, where docs/error-model.md §5.1 asks for Failed (#628).
        RecordDropped(DropReason::QueueFull, batch.size());
    }
    // On either path: the index borrows the batch's scope strings, which the
    // handles take and which go with the batch.
    s_group_index.Clear();
    for (auto& group : groups)
    {
        (void)m_exporter->Export(internal::LogBatchHandle{
            std::move(group.records), std::move(group.owner), std::move(batch[group.first].scope)});
    }
}

}  // namespace microtel::sdk
