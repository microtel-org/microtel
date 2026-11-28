// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/batch_span_processor.hpp"

#include "microtel/internal/batch.hpp"
#include "microtel/status.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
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

/// Up to this many groups, a drained record finds its group by a scan; past
/// it, through a hash map. An in-process drain has one group per scope, rarely
/// more than a few, and a scan of a handful of pointers beats hashing two
/// strings. A concentrator's has one per leaf in the drain, about fifty at the
/// default batch size and ten spans per payload, where the scan was
/// O(records x groups).
constexpr std::size_t kScanGroupLimit = 8;

/// What a drained record is grouped by (ICP 0023, design §3.6). The scope
/// strings are borrowed from the batch.
struct GroupKey
{
    const Resource* resource = nullptr;
    std::string_view name;
    std::string_view version;

    [[nodiscard]] bool operator==(const GroupKey&) const noexcept = default;
};

struct GroupKeyHash
{
    [[nodiscard]] std::size_t operator()(const GroupKey& key) const noexcept
    {
        // boost::hash_combine's mix: the golden-ratio constant and two shifts.
        constexpr auto kGolden = static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
        constexpr unsigned kLeft = 6;
        constexpr unsigned kRight = 2;
        std::size_t h = std::hash<const Resource*>{}(key.resource);
        for (const std::string_view s : {key.name, key.version})
        {
            h ^= std::hash<std::string_view>{}(s) + kGolden + (h << kLeft) + (h >> kRight);
        }
        return h;
    }
};

/// @brief The group of each record of one drain, in first-seen order.
///
/// A scan while there are at most `kScanGroupLimit` groups, then a hash map.
/// Kept per worker thread and cleared between drains, so a concentrator's
/// map reuses its buckets rather than allocating them for every drain.
class GroupIndex
{
public:
    /// @brief The index of @p key's group, adding it as the next group if it
    ///        is new; a new group's index is the previous group count.
    /// @throws std::bad_alloc if the index cannot grow.
    [[nodiscard]] std::size_t FindOrAdd(const GroupKey& key)
    {
        // A group's records tend to arrive together (one leaf payload's
        // spans, a burst from one scope), so the last record's group is
        // tried first.
        if (m_last < m_keys.size() && m_keys[m_last] == key)
        {
            return m_last;
        }
        m_last = m_keys.size() > kScanGroupLimit ? FindOrAddHashed(key) : FindOrAddScanned(key);
        return m_last;
    }

    /// @brief Forget every key, keeping the storage.
    void Clear() noexcept
    {
        m_keys.clear();
        m_map.clear();
        m_last = 0;
    }

private:
    [[nodiscard]] std::size_t FindOrAddScanned(const GroupKey& key)
    {
        if (const auto it = std::ranges::find(m_keys, key); it != m_keys.end())
        {
            return static_cast<std::size_t>(std::distance(m_keys.begin(), it));
        }
        m_keys.push_back(key);
        if (m_keys.size() > kScanGroupLimit)
        {
            // Past the limit: every key so far goes into the map.
            for (std::size_t i = 0; i < m_keys.size(); ++i)
            {
                m_map.emplace(m_keys[i], i);
            }
        }
        return m_keys.size() - 1;
    }

    [[nodiscard]] std::size_t FindOrAddHashed(const GroupKey& key)
    {
        const auto [it, added] = m_map.try_emplace(key, m_keys.size());
        if (added)
        {
            m_keys.push_back(key);
        }
        return it->second;
    }

    std::vector<GroupKey> m_keys;                                   ///< by group index
    std::unordered_map<GroupKey, std::size_t, GroupKeyHash> m_map;  ///< past the limit only
    std::size_t m_last = 0;  ///< the group the previous record joined
};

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
        m_queue.PushBack(std::move(item));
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
    while (m_queue.Size() >= m_opts.max_queue_size ||
           m_queue_bytes + record_bytes > m_max_total_queue_bytes)
    {
        // One span is lost per turn of the loop; the policy chooses which one.
        RecordDropped(DropReason::QueueFull);
        if (m_opts.drop_policy != DropPolicy::DropOldest)
        {
            return false;  // DropNewest: discard incoming record
        }
        if (m_queue.Empty())
        {
            // A record larger than the whole budget: there is nothing left to
            // evict, so evicting more cannot help and the incoming record is
            // the one that goes. Without this the loop would spin forever.
            return false;
        }
        m_queue_bytes -= m_queue.Front().bytes;
        m_queue.PopFront();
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
    // A group's scope stays in its first record's slot until the handles are
    // built, so the index can borrow its strings.
    struct Group
    {
        std::shared_ptr<const Resource> owner;
        std::size_t first = 0;  ///< the batch slot whose scope the group takes
        std::vector<internal::SpanRecord> records;
        std::size_t count = 0;
    };
    // Worker thread only, so one index per worker, reused drain to drain.
    thread_local GroupIndex s_group_index;
    s_group_index.Clear();
    std::vector<Group> groups;
    std::vector<std::size_t> group_of;
    group_of.reserve(batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
        const QueuedSpan& item = batch[i];
        const std::shared_ptr<const Resource>& owner =
            item.record.resource != nullptr ? item.record.resource : m_resource;
        const std::size_t g = s_group_index.FindOrAdd(GroupKey{
            .resource = owner.get(), .name = item.scope.name, .version = item.scope.version});
        if (g == groups.size())
        {
            // The one refcount taken per group, not per record.
            groups.push_back(Group{.owner = owner, .first = i, .records = {}, .count = 0});
        }
        ++groups[g].count;
        group_of.push_back(g);
    }
    // The index borrows the batch's scope strings, which the handles take.
    s_group_index.Clear();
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
            std::move(group.records), std::move(group.owner), std::move(batch[group.first].scope));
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
