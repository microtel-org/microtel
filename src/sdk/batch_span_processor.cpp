// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/batch_span_processor.hpp"

#include "microtel/internal/batch.hpp"
#include "microtel/status.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace microtel::sdk
{

namespace
{

/// Per-record overhead the estimate charges for the fields that are not owned
/// buffers: trace and span ids, the parent context, two timestamps, kind,
/// status, and the protobuf framing around them.
constexpr std::size_t kRecordFixedBytes = 64;
/// Per-event overhead: timestamp plus framing.
constexpr std::size_t kEventFixedBytes = 16;
/// Per-link overhead: the linked trace id, span id, and flags, plus framing.
constexpr std::size_t kLinkFixedBytes = 32;
/// What a scalar attribute value costs — the widest of bool, int64, double.
constexpr std::size_t kScalarValueBytes = 8;

[[nodiscard]] std::size_t ValueBytes(const AttributeValue& value) noexcept
{
    if (const auto* const s = std::get_if<std::string>(&value))
    {
        return s->size();
    }
    if (const auto* const strings = std::get_if<std::vector<std::string>>(&value))
    {
        std::size_t total = 0;
        for (const auto& s : *strings)
        {
            total += s.size();
        }
        return total;
    }
    if (const auto* const bools = std::get_if<std::vector<bool>>(&value))
    {
        return bools->size();
    }
    if (const auto* const ints = std::get_if<std::vector<std::int64_t>>(&value))
    {
        return ints->size() * sizeof(std::int64_t);
    }
    if (const auto* const doubles = std::get_if<std::vector<double>>(&value))
    {
        return doubles->size() * sizeof(double);
    }
    return kScalarValueBytes;
}

[[nodiscard]] std::size_t AttributesBytes(const std::vector<KeyValue>& attributes) noexcept
{
    std::size_t total = 0;
    for (const auto& kv : attributes)
    {
        total += kv.key.size() + ValueBytes(kv.value);
    }
    return total;
}

}  // namespace

std::size_t EstimateRecordBytes(const internal::SpanRecord& record) noexcept
{
    std::size_t total = kRecordFixedBytes + record.name.size() + record.status_description.size();
    total += AttributesBytes(record.attributes);
    for (const auto& event : record.events)
    {
        total += kEventFixedBytes + event.name.size() + AttributesBytes(event.attributes);
    }
    for (const auto& link : record.links)
    {
        total += kLinkFixedBytes + AttributesBytes(link.attributes);
    }
    return total;
}

BatchSpanProcessor::BatchSpanProcessor(internal::IExporter* exporter,
                                       std::shared_ptr<const Resource> resource,
                                       BatchOptions opts,
                                       std::uint32_t max_record_bytes,
                                       std::uint64_t max_total_queue_bytes,
                                       internal::IDiagnosticsSink* diag,
                                       internal::IBatchGroupExporter* group_exporter) noexcept
    : Base(opts),
      m_exporter(exporter),
      m_resource(std::move(resource)),
      m_max_record_bytes(max_record_bytes),
      m_max_total_queue_bytes(max_total_queue_bytes),
      m_diag(diag),
      m_group_exporter(group_exporter)
{
    StartWorker();
}

BatchSpanProcessor::~BatchSpanProcessor() noexcept
{
    ShutdownAndJoinWorker();
}

void BatchSpanProcessor::OnStart(microtel::Span& /*span*/,
                                 const microtel::Context& /*parent*/) noexcept
{
    // No-op — v1 has no in-process span enrichment hooks.
}

void BatchSpanProcessor::OnEnd(internal::SpanRecord&& record,
                               const internal::InstrumentationScope& scope) noexcept
{
    (void)Enqueue(std::move(record), scope);
}

bool BatchSpanProcessor::Enqueue(internal::SpanRecord&& record,
                                 const internal::InstrumentationScope& scope) noexcept
{
    // Measured before the lock: the scan is over the caller's own record and
    // owes nothing to the queue, and holding `m_mu` across it would serialise
    // every other tracer thread behind one span's attribute list.
    const std::size_t record_bytes = EstimateRecordBytes(record);
    // Built before the lock for the same reason: the copy of the scope's
    // strings is this caller's, and under `m_mu` every other caller would wait
    // for it. A refused record is then destroyed here, off the lock too.
    QueuedSpan item{.record = std::move(record), .scope = scope, .bytes = record_bytes};

    bool wake = false;
    {
        const std::scoped_lock lock{m_mu};
        if (!AdmitLocked(record_bytes))
        {
            return false;
        }
        m_queue_bytes += record_bytes;
        m_queue.push_back(std::move(item));
        wake = BatchJustFilledLocked();
    }
    if (wake)
    {
        WakeWorker();
    }
    return true;
}

bool BatchSpanProcessor::AdmitLocked(std::size_t record_bytes) noexcept
{
    if (m_shutdown)
    {
        RecordDropped(DropReason::PostShutdown);
        return false;
    }
    if (record_bytes > m_max_record_bytes)
    {
        // Refused before it is queued, so an oversized record never occupies
        // the queue it would otherwise dominate (issue #181, memory-model.md §6). The
        // limit is a ceiling the record may reach: only `>` drops.
        RecordDropped(DropReason::RecordTooLarge);
        return false;
    }
    return MakeRoomFor(record_bytes);
}

bool BatchSpanProcessor::MakeRoomFor(std::size_t record_bytes) noexcept
{
    // Two caps, one queue: `max_queue_size` counts records and
    // `max_total_queue_bytes` counts their estimated bytes (issue #181,
    // `memory-model.md` §6). Whichever fills first refuses the record, and both report it as
    // `QueueFull` — the queue is full, and a new `DropReason` would be an ICP
    // (`docs/interfaces.md` §3.5) for a distinction an operator reads the same
    // way. The byte cap can need more than one eviction, so this loops where
    // the count cap alone never had to.
    while (m_queue.size() >= m_opts.max_queue_size ||
           m_queue_bytes + record_bytes > m_max_total_queue_bytes)
    {
        // One span is lost per turn of the loop; the policy chooses which one.
        RecordDropped(DropReason::QueueFull);
        if (m_opts.drop_policy != DropPolicy::DropOldest)
        {
            return false;  // DropNewest: discard incoming record
        }
        if (m_queue.empty())
        {
            // A record larger than the whole budget: there is nothing left to
            // evict, so evicting more cannot help and the incoming record is
            // the one that goes. Without this the loop would spin forever.
            return false;
        }
        m_queue_bytes -= m_queue.front().bytes;
        m_queue.pop_front();
    }
    return true;
}

void BatchSpanProcessor::RecordDropped(DropReason reason) noexcept
{
    if (m_diag != nullptr)
    {
        m_diag->RecordDrop(reason);
    }
}

void BatchSpanProcessor::ExportBatch(std::vector<QueuedSpan> batch) noexcept
{
    // Group records by (Resource, scope), preserving first-seen order, into
    // one BatchHandle per group — ICP 0023, and design §3.6 for the Resource.
    // A null record Resource is the processor's own; a leaf Resource is
    // compared by pointer, since the leaf receiver shares one object per leaf.
    //
    // Two passes, so each group's record vector is allocated once, at its
    // final size: the first finds every record's group and counts, the second
    // moves the records. Growing the vectors one record at a time cost a fan-in
    // drain — ~50 small groups, not one large one — enough reallocations and
    // record moves that the worker fell behind a fast ingest loop (issue #345).
    struct Group
    {
        const Resource* resource;
        std::shared_ptr<const Resource> owner;
        internal::InstrumentationScope scope;
        std::vector<internal::SpanRecord> records;
        std::size_t count = 0;
    };
    std::vector<Group> groups;
    std::vector<std::size_t> group_of;
    group_of.reserve(batch.size());
    for (auto& item : batch)
    {
        const std::shared_ptr<const Resource>& owner =
            item.record.resource != nullptr ? item.record.resource : m_resource;
        const Resource* const key = owner.get();
        const auto same_group = [&item, key](const Group& group)
        {
            return group.resource == key && group.scope.name == item.scope.name &&
                   group.scope.version == item.scope.version;
        };
        auto it = std::ranges::find_if(groups, same_group);
        if (it == groups.end())
        {
            // The one refcount taken per group, not per record.
            groups.push_back(Group{.resource = key,
                                   .owner = owner,
                                   .scope = std::move(item.scope),
                                   .records = {},
                                   .count = 0});
            it = std::prev(groups.end());
        }
        ++it->count;
        group_of.push_back(static_cast<std::size_t>(std::distance(groups.begin(), it)));
    }
    for (auto& group : groups)
    {
        group.records.reserve(group.count);
    }
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
        groups[group_of[i]].records.push_back(std::move(batch[i].record));
    }

    std::vector<internal::BatchHandle> handles;
    handles.reserve(groups.size());
    for (auto& group : groups)
    {
        handles.emplace_back(
            std::move(group.records), std::move(group.owner), std::move(group.scope));
    }
    if (m_group_exporter != nullptr)
    {
        m_group_exporter->ExportGroup(std::move(handles));
        return;
    }
    for (auto& handle : handles)
    {
        (void)m_exporter->Export(std::move(handle));
    }
}

}  // namespace microtel::sdk
