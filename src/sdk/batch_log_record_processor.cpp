// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/batch_log_record_processor.hpp"

#include "microtel/internal/log_batch.hpp"
#include "microtel/status.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

namespace microtel::sdk
{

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
    // Built before the lock: the copy of the scope's strings is this caller's,
    // and under `m_mu` every other caller would wait for it. A refused record
    // is then destroyed here, off the lock too.
    QueuedLog item{.record = std::move(record), .scope = scope};

    bool wake = false;
    {
        const std::scoped_lock lock{m_mu};
        if (!AdmitLocked())
        {
            return;
        }
        m_queue.push_back(std::move(item));
        wake = BatchJustFilledLocked();
    }
    if (wake)
    {
        WakeWorker();
    }
}

bool BatchLogRecordProcessor::AdmitLocked() noexcept
{
    if (m_shutdown)
    {
        RecordDropped(DropReason::PostShutdown);
        return false;
    }
    if (m_queue.size() >= m_opts.max_queue_size)
    {
        // One record is lost either way; the policy chooses which one, not
        // how many, so the counter moves once before the branch.
        RecordDropped(DropReason::QueueFull);
        if (m_opts.drop_policy != DropPolicy::DropOldest)
        {
            return false;  // DropNewest: discard incoming record
        }
        m_queue.pop_front();
    }
    return true;
}

void BatchLogRecordProcessor::RecordDropped(DropReason reason) noexcept
{
    if (m_diag != nullptr)
    {
        m_diag->RecordDrop(reason);
    }
}

void BatchLogRecordProcessor::ExportBatch(std::vector<QueuedLog> batch) noexcept
{
    // Group records by scope, preserving first-seen order, into one
    // LogBatchHandle per (Resource, InstrumentationScope) — design §2.
    std::vector<std::pair<internal::InstrumentationScope, std::vector<LogRecord>>> groups;
    for (auto& item : batch)
    {
        const auto same_scope = [&item](const auto& group) {
            return group.first.name == item.scope.name && group.first.version == item.scope.version;
        };
        auto it = std::ranges::find_if(groups, same_scope);
        if (it == groups.end())
        {
            groups.emplace_back(std::move(item.scope), std::vector<LogRecord>{});
            it = std::prev(groups.end());
        }
        it->second.push_back(std::move(item.record));
    }

    for (auto& group : groups)
    {
        internal::LogBatchHandle handle{
            std::move(group.second), m_resource, std::move(group.first)};
        (void)m_exporter->Export(std::move(handle));
    }
}

}  // namespace microtel::sdk
