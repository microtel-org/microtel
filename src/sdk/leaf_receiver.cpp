// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/leaf_receiver.hpp"

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"
#include "microtel/internal/sampler.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/log_sink.hpp"
#include "microtel/provider.hpp"
#include "microtel/trace.hpp"

#include "common/internal_log.hpp"
#include "sdk/batch_log_record_processor.hpp"
#include "sdk/batch_span_processor.hpp"
#include "sdk/leaf_boot.hpp"
#include "sdk/leaf_logs.hpp"
#include "sdk/leaf_metrics.hpp"
#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_resource.hpp"
#include "sdk/leaf_table.hpp"
#include "sdk/leaf_time.hpp"
#include "sdk/log_limits.hpp"
#include "sdk/span_limits.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace microtel::sdk
{
namespace
{

/// Decode depth (§3.7): room for the deepest legal path in the trace schema
/// (nine levels) and a stop to recursion bombs.
constexpr std::uint16_t kDecodeMaxDepth = 16;
/// Decode arena cap: `kArenaFactor * max_payload_bytes + kArenaFloor` (§3.7).
/// §3.7's first estimate was 4x. Measured against upb v29.4 when this landed,
/// legitimate payloads need 6-12x their wire size, up to ~15x for dense
/// numeric arrays, plus about 2 KiB of fixed arena overhead that dominates a
/// small payload. 16x plus 16 KiB covers the worst measured case with margin;
/// otlp_trace_decoder_test pins it.
constexpr std::size_t kArenaFactor = 16;
constexpr std::size_t kArenaFloor = std::size_t{16} * 1024U;

/// The string value of @p key in @p attrs, if it is there and a string.
[[nodiscard]] const std::string* StringValue(const std::vector<KeyValue>& attrs,
                                             std::string_view key) noexcept
{
    const auto it = std::ranges::find(attrs, key, &KeyValue::key);
    return it == attrs.end() ? nullptr : std::get_if<std::string>(&it->value);
}

[[nodiscard]] bool Declares(const std::vector<KeyValue>& attrs, std::string_view key) noexcept
{
    return std::ranges::find(attrs, key, &KeyValue::key) != attrs.end();
}

/// §3.4's per-span rules that a decoded `SpanRecord` can still break.
[[nodiscard]] bool SpansValid(const internal::DecodedResourceSpans& rs) noexcept
{
    for (const auto& scope : rs.scopes)
    {
        const bool any_invalid = std::ranges::any_of(scope.spans,
                                                     [](const internal::SpanRecord& s)
                                                     {
                                                         return !s.context.trace_id.IsValid() ||
                                                                !s.context.span_id.IsValid() ||
                                                                s.end_time < s.start_time;
                                                     });
        if (any_invalid)
        {
            return false;
        }
    }
    return true;
}

/// The logs half of the same rule: a record, one whose body cannot be held
/// included, or, from a leaf, a positive `microtel.leaf.dropped_logs`.
[[nodiscard]] bool CarriesRecordsOrDrops(const std::vector<internal::DecodedResourceLogs>& decoded,
                                         std::int64_t dropped_logs) noexcept
{
    return dropped_logs > 0 ||
           std::ranges::any_of(decoded,
                               [](const internal::DecodedResourceLogs& rl)
                               { return rl.unrepresentable_bodies > 0 || DecodedRecords(rl) > 0; });
}

[[nodiscard]] std::uint64_t NonNegative(std::optional<std::int64_t> v) noexcept
{
    return v.has_value() && *v > 0 ? static_cast<std::uint64_t>(*v) : 0;
}

/// A `boot_id` as §4.3 reads it: absent when it is zero.
[[nodiscard]] std::optional<std::int64_t> NonZero(std::optional<std::int64_t> v) noexcept
{
    return v.has_value() && *v != 0 ? v : std::nullopt;
}

/// ICP 0036 Decision 3: a payload carries at least one span or, from a leaf,
/// a positive `microtel.leaf.dropped_*`, the only report of drops that reset
/// on encode. An undeclared ResourceSpans has no reserved key, so for a full
/// node this is "at least one span".
/// @p infos is index-aligned with @p decoded.
[[nodiscard]] bool CarriesSpansOrDrops(const std::vector<internal::DecodedResourceSpans>& decoded,
                                       const std::vector<LeafWireInfo>& infos) noexcept
{
    for (std::size_t i = 0; i < decoded.size(); ++i)
    {
        const LeafWireInfo& info = infos[i];
        if (NonNegative(info.dropped_spans) + NonNegative(info.dropped_items) > 0 ||
            std::ranges::any_of(decoded[i].scopes,
                                [](const internal::DecodedScopeSpans& scope)
                                { return !scope.spans.empty(); }))
        {
            return true;
        }
    }
    return false;
}

/// @p d in nanoseconds, saturated rather than overflowing for durations
/// beyond about 292 years.
[[nodiscard]] std::int64_t SaturatingNs(std::chrono::seconds d) noexcept
{
    constexpr std::int64_t kNsPerSecond = 1'000'000'000;
    constexpr std::int64_t kMaxSeconds = std::numeric_limits<std::int64_t>::max() / kNsPerSecond;
    return std::clamp<std::int64_t>(d.count(), -kMaxSeconds, kMaxSeconds) * kNsPerSecond;
}

/// Tells the metrics sink, on scope exit, of the leaves one leaf-table call
/// evicted (leaf-metrics-logs-design.md §4.2): after the table's lock is
/// released, and also when the call threw part-way.
class EvictionNotice
{
public:
    explicit EvictionNotice(ILeafMetricsSink* sink) noexcept : m_sink(sink) {}
    ~EvictionNotice() noexcept
    {
        for (const EvictedLeaf& leaf : m_evicted)
        {
            m_sink->DropLeaf(leaf);
        }
    }
    EvictionNotice(const EvictionNotice&) = delete;
    EvictionNotice& operator=(const EvictionNotice&) = delete;
    EvictionNotice(EvictionNotice&&) = delete;
    EvictionNotice& operator=(EvictionNotice&&) = delete;

    /// Where the table lists them; null, so nothing is listed, with no sink.
    [[nodiscard]] std::vector<EvictedLeaf>* Evicted() noexcept
    {
        return m_sink == nullptr ? nullptr : &m_evicted;
    }

private:
    ILeafMetricsSink* m_sink;
    std::vector<EvictedLeaf> m_evicted;
};

/// Move @p rm's scopes to @p out, under @p resource. Allocates nothing when
/// @p out has the room reserved.
void MoveScopes(internal::DecodedResourceMetrics& rm,
                const std::shared_ptr<const Resource>& resource,
                std::vector<LeafScopeMetrics>& out)
{
    for (auto& scope : rm.scopes)
    {
        out.push_back(LeafScopeMetrics{.resource = resource,
                                       .scope = std::move(scope.scope),
                                       .metrics = std::move(scope.metrics)});
    }
}

}  // namespace

/// One payload on its way through `Ingest`.
struct SdkLeafReceiver::Payload
{
    std::vector<internal::DecodedResourceSpans> decoded;    ///< a trace payload's
    std::vector<internal::DecodedResourceMetrics> metrics;  ///< a metrics payload's
    std::vector<internal::DecodedResourceLogs> logs;        ///< a logs payload's
    /// The Resource each ResourceSpans, ResourceMetrics or ResourceLogs
    /// declares, in payload order; borrowed from `decoded`, `metrics` or
    /// `logs`, whose Resources no longer change.
    std::vector<const std::vector<KeyValue>*> resources;
    /// Read once. Index-aligned with `resources` for a trace payload; a
    /// metrics one keeps the first only, as several have no header.
    std::vector<LeafWireInfo> infos;
    std::vector<LeafTimeMode> modes;  ///< index-aligned with `infos`
    std::string leaf_id;
    std::shared_ptr<const LeafSettings> settings;  ///< set by `Identify`
    /// The first ResourceSpans' declared-Resource hash and, if the table had
    /// it, its Resource: looked up by `Identify` with the settings.
    std::uint64_t first_hash = 0;
    std::shared_ptr<const Resource> first_resource;
    /// `leaf_id` is the transport's, not one the payload declares.
    bool transport_id = false;
    std::int64_t received = 0;  ///< `R`, Unix nanoseconds (§5.1)
    LeafTable::TimePoint now;   ///< for the leaf table
};

/// A ResourceMetrics' Resource, resolved or from the table but not yet cached.
struct SdkLeafReceiver::PreparedResource
{
    ResourceOffer offer;                   ///< a null Resource: nothing to forward
    std::uint64_t attributes_dropped = 0;  ///< for the budget, resolving it
};

/// What `EnqueueMetrics` needs that takes memory.
struct SdkLeafReceiver::PreparedMetrics
{
    std::vector<PreparedResource> resources;  ///< index-aligned with `Payload::metrics`
    std::vector<LeafScopeMetrics> scopes;     ///< empty, with room for every scope
    std::uint32_t points = 0;
};

SdkLeafReceiver::SdkLeafReceiver(LeafReceiverOptions options, LeafReceiverDeps deps)
    : m_options(std::move(options)),
      m_deps(std::move(deps)),
      m_table(m_options.max_leaves,
              std::chrono::nanoseconds{SaturatingNs(m_options.leaf_idle_timeout)}),
      m_unknown(kUnknownLeafCacheSize, kUnknownLeafTtl)
{
    for (const auto& [id, config] : m_options.leaves)
    {
        m_leaves.insert_or_assign(id, config);
    }
}

IngestResult SdkLeafReceiver::Ingest(const IngestRequest& request) noexcept
{
    if (m_shut_down.load(std::memory_order_acquire))
    {
        // Not decoded, so its spans are not known: counted as a payload in
        // LeafReceiverStats, never as a post_shutdown record (ICP 0035).
        // A statistics counter: nothing is ordered by it.
        auto& late = m_counters.payloads_post_shutdown;
        late.fetch_add(1, std::memory_order_relaxed);  // NOSONAR(cpp:S8417)
        return IngestResult{.status = IngestStatus::ShutDown};
    }
    if (!Handles(request.signal))
    {
        // No pipeline for the signal (ICP 0050; leaf-metrics-logs-design.md
        // §4.1): refused before the decode, and counted as nothing.
        return IngestResult{.status = IngestStatus::Disabled};
    }
    IngestResult result{.status = IngestStatus::Accepted};
    try
    {
        IngestOrThrow(request, result);
    }
    // The concentrator is short of memory, not the leaf at fault: reported as
    // OutOfMemory and never as leaf_payload_too_large, and not a DropReason
    // (ICP 0034). length_error is the same condition from a size computation.
    catch (const std::bad_alloc&)
    {
        RecordOutOfMemory();
        result.status = IngestStatus::OutOfMemory;
    }
    catch (const std::length_error&)
    {
        RecordOutOfMemory();
        result.status = IngestStatus::OutOfMemory;
    }
    return result;
}

void SdkLeafReceiver::IngestOrThrow(const IngestRequest& request, IngestResult& result)
{
    // R is read once, at the start of the call (§5.1).
    Payload payload{.decoded = {},
                    .metrics = {},
                    .logs = {},
                    .resources = {},
                    .infos = {},
                    .modes = {},
                    .leaf_id = {},
                    .settings = nullptr,
                    .first_hash = 0,
                    .first_resource = nullptr,
                    .transport_id = !request.leaf_id.empty(),
                    .received = ReceivedNs(request),
                    .now = SteadyNow()};
    bool admitted = false;
    switch (request.signal)
    {
        case LeafSignal::Metrics:
            admitted = AdmitMetrics(request, payload, result);
            break;
        case LeafSignal::Logs:
            admitted = AdmitLogs(request, payload, result);
            break;
        default:
            admitted = Admit(request, payload, result);
            break;
    }
    if (!admitted || !Identify(request, payload, result))
    {
        return;
    }
    // A payload dropped whole (a duplicate, late or stale one) is reported as
    // such even when it carried no point or record.
    const bool dropped_whole = !Dispatch(request.signal, payload, result);
    const bool dropped = dropped_whole || result.spans_dropped > 0 ||
                         result.metric_points_dropped > 0 || result.log_records_dropped > 0;
    result.status = dropped ? IngestStatus::PartiallyAccepted : IngestStatus::Accepted;
}

bool SdkLeafReceiver::Dispatch(LeafSignal signal, Payload& payload, IngestResult& result)
{
    switch (signal)
    {
        case LeafSignal::Metrics:
            return EnqueueMetrics(payload, result);
        case LeafSignal::Logs:
            if (payload.infos.front().declared)
            {
                return EnqueueLeafLogs(payload, result);
            }
            EnqueueNodeLogs(payload, result);
            return true;
        default:
            Enqueue(payload, result);
            m_counters.trace_payloads_accepted.fetch_add(1, std::memory_order_relaxed);
            return true;
    }
}

bool SdkLeafReceiver::Handles(LeafSignal signal) const noexcept
{
    switch (signal)
    {
        case LeafSignal::Traces:
            return true;
        case LeafSignal::Metrics:
            return m_deps.metrics_decoder != nullptr && m_deps.metrics_sink != nullptr;
        case LeafSignal::Logs:
            return m_deps.logs_decoder != nullptr && m_deps.log_processor != nullptr;
        default:
            return false;
    }
}

bool SdkLeafReceiver::Precheck(const IngestRequest& request,
                               const Payload& payload,
                               IngestResult& result)
{
    if (request.payload.size() > m_options.max_payload_bytes)
    {
        result = Reject(IngestStatus::TooLarge, DropReason::LeafPayloadTooLarge);
        return false;
    }
    if (request.leaf_id.size() > kMaxLeafIdBytes)
    {
        result = Reject(IngestStatus::Malformed, DropReason::LeafPayloadMalformed);
        return false;
    }
    if (RefusedBeforeDecode(request, payload.now))
    {
        result = Reject(IngestStatus::UnknownLeaf, DropReason::LeafUnknown);
        return false;
    }
    return true;
}

IngestResult SdkLeafReceiver::RejectDecode(internal::DecodeFailure failure) noexcept
{
    return failure == internal::DecodeFailure::TooLarge
               ? Reject(IngestStatus::TooLarge, DropReason::LeafPayloadTooLarge)
               : Reject(IngestStatus::Malformed, DropReason::LeafPayloadMalformed);
}

bool SdkLeafReceiver::Admit(const IngestRequest& request, Payload& payload, IngestResult& result)
{
    if (!Precheck(request, payload, result))
    {
        return false;
    }

    const internal::DecodeLimits limits{
        .max_spans = m_options.max_spans_per_payload,
        .max_depth = kDecodeMaxDepth,
        .max_arena_bytes = (kArenaFactor * m_options.max_payload_bytes) + kArenaFloor,
    };
    auto decoded = m_deps.decoder->Decode(request.payload, limits);
    if (!decoded.has_value())
    {
        result = RejectDecode(decoded.error());
        return false;
    }
    payload.decoded = std::move(*decoded);

    // All or nothing (§3.4): every ResourceSpans must carry a valid wire
    // header, or none (a full node's, checked against its config by
    // Identify), and valid spans, or none of the payload is taken. Each
    // header is read once here and kept for Enqueue.
    payload.infos.reserve(payload.decoded.size());
    payload.modes.reserve(payload.decoded.size());
    payload.resources.reserve(payload.decoded.size());
    for (const auto& rs : payload.decoded)
    {
        payload.resources.push_back(&rs.resource);
        const LeafWireInfo& info = payload.infos.emplace_back(ReadWireInfo(rs.resource));
        const auto mode = CheckWireInfo(info, LeafSignal::Traces);
        if (!mode.has_value() || !SpansValid(rs))
        {
            break;
        }
        payload.modes.push_back(*mode);
    }
    if (payload.decoded.empty() || payload.modes.size() != payload.decoded.size() ||
        !CarriesSpansOrDrops(payload.decoded, payload.infos))
    {
        result = Reject(IngestStatus::Malformed, DropReason::LeafPayloadMalformed);
        return false;
    }
    return true;
}

bool SdkLeafReceiver::AdmitMetrics(const IngestRequest& request,
                                   Payload& payload,
                                   IngestResult& result)
{
    if (!Precheck(request, payload, result))
    {
        return false;
    }
    const internal::MetricsDecodeLimits limits{
        .max_points = m_options.max_metric_points_per_payload,
        .max_depth = kDecodeMaxDepth,
        .max_arena_bytes = (kArenaFactor * m_options.max_payload_bytes) + kArenaFloor,
    };
    auto decoded = m_deps.metrics_decoder->Decode(request.payload, limits);
    if (!decoded.has_value())
    {
        result = RejectDecode(decoded.error());
        return false;
    }
    payload.metrics = std::move(*decoded);

    // Whole payload or nothing (§4.1): each ResourceMetrics' envelope, and
    // every metric valid for its sender — a leaf's by the leaf's rules, an
    // undeclared full node's (checked against its config by Identify) by
    // OTLP's. A leaf sends exactly one; a full node one per meter scope, or
    // per leaf it forwards (#640).
    const bool only = payload.metrics.size() == 1;
    payload.resources.reserve(payload.metrics.size());
    for (const auto& rm : payload.metrics)
    {
        const LeafWireInfo info = ReadWireInfo(rm.resource);
        const auto mode = CheckWireInfo(info, LeafSignal::Metrics);
        const bool valid = info.declared ? only && LeafMetricsValid(rm) : NodeMetricsValid(rm);
        if (!mode.has_value() || !valid)
        {
            break;
        }
        if (payload.resources.empty())
        {
            payload.infos.push_back(info);
            payload.modes.push_back(*mode);
        }
        payload.resources.push_back(&rm.resource);
    }
    if (payload.metrics.empty() || payload.resources.size() != payload.metrics.size())
    {
        result = Reject(IngestStatus::Malformed, DropReason::LeafPayloadMalformed);
        return false;
    }
    return true;
}

bool SdkLeafReceiver::AdmitLogs(const IngestRequest& request,
                                Payload& payload,
                                IngestResult& result)
{
    if (!Precheck(request, payload, result))
    {
        return false;
    }
    const internal::LogsDecodeLimits limits{
        .max_records = m_options.max_log_records_per_payload,
        .max_depth = kDecodeMaxDepth,
        .max_arena_bytes =
            LogsArenaCap(m_options.max_payload_bytes, m_options.max_log_records_per_payload),
    };
    auto decoded = m_deps.logs_decoder->Decode(request.payload, limits);
    if (!decoded.has_value())
    {
        result = RejectDecode(decoded.error());
        return false;
    }
    payload.logs = std::move(*decoded);
    if (!CheckLogs(payload))
    {
        result = Reject(IngestStatus::Malformed, DropReason::LeafPayloadMalformed);
        return false;
    }
    return true;
}

bool SdkLeafReceiver::CheckLogs(Payload& payload)
{
    // Whole payload or nothing (§4.1). A leaf sends one ResourceLogs; a full
    // node any number, since a concentrator joins its leaves' into one request
    // (ICP 0056). None may mix the two.
    for (const auto& rl : payload.logs)
    {
        const LeafWireInfo& info = payload.infos.emplace_back(ReadWireInfo(rl.resource));
        const auto mode = CheckWireInfo(info, LeafSignal::Logs);
        const bool valid =
            mode.has_value() &&
            (info.declared ? payload.logs.size() == 1 && LeafLogsValid(rl) : NodeLogsValid(rl));
        if (!valid)
        {
            return false;
        }
        payload.modes.push_back(*mode);
        payload.resources.push_back(&rl.resource);
    }
    return !payload.logs.empty() &&
           CarriesRecordsOrDrops(payload.logs, payload.infos.front().dropped_logs.value_or(0));
}

bool SdkLeafReceiver::Identify(const IngestRequest& request, Payload& payload, IngestResult& result)
{
    payload.leaf_id = SettleLeafId(request, payload);
    if (payload.leaf_id.empty() || payload.leaf_id.size() > kMaxLeafIdBytes)
    {
        result = Reject(IngestStatus::Malformed, DropReason::LeafPayloadMalformed);
        return false;
    }

    // One acquisition of the table's lock for a leaf it has seen: the
    // settings and the first ResourceSpans' Resource together. Both are
    // plain reads, so nothing is called with the lock held (§3.5).
    payload.first_hash = HashDeclaredResource(*payload.resources.front());
    LeafHit hit = m_table.Lookup(payload.leaf_id, payload.first_hash, payload.now);
    payload.first_resource = std::move(hit.resource);
    payload.settings = hit.settings != nullptr ? std::move(hit.settings)
                                               : UncachedSettings(payload.leaf_id, payload.now);
    if (payload.settings == nullptr)
    {
        result = Reject(IngestStatus::UnknownLeaf, DropReason::LeafUnknown);
        return false;
    }
    if (!ModesAllowed(payload))
    {
        result = Reject(IngestStatus::Malformed, DropReason::LeafPayloadMalformed);
        return false;
    }
    return true;
}

std::string SdkLeafReceiver::SettleLeafId(const IngestRequest& request,
                                          const Payload& payload) const
{
    if (!request.leaf_id.empty())
    {
        return std::string{request.leaf_id};
    }
    const std::string_view id_key = m_options.leaf_id_attribute;
    if (id_key.empty())
    {
        return {};
    }
    // No transport id: the first id the payload declares (§4.1).
    for (const auto* const resource : payload.resources)
    {
        if (const auto* const declared = StringValue(*resource, id_key); declared != nullptr)
        {
            return *declared;
        }
    }
    return {};
}

std::optional<LeafTimeMode> SdkLeafReceiver::EffectiveMode(
    const LeafSettings& settings) const noexcept
{
    return settings.time_mode.has_value() ? settings.time_mode : m_options.default_time_mode;
}

SdkLeafReceiver::Budget SdkLeafReceiver::BudgetFor(const LeafSettings& settings) const noexcept
{
    if (EffectiveMode(settings) == LeafTimeMode::Unix)
    {
        return Budget{.bytes = m_options.max_node_resource_bytes,
                      .setting = "max_node_resource_bytes"};
    }
    return Budget{.bytes = m_options.max_leaf_resource_bytes, .setting = "max_leaf_resource_bytes"};
}

bool SdkLeafReceiver::ModesAllowed(const Payload& payload) const noexcept
{
    // §5.1: the leaf declares, the config constrains.
    const std::optional<LeafTimeMode> allowed = EffectiveMode(*payload.settings);
    return std::ranges::all_of(
        payload.modes, [&allowed](LeafTimeMode mode) { return TimeModeAllowed(mode, allowed); });
}

void SdkLeafReceiver::CountIdConflict(const Payload& payload) noexcept
{
    // The transport id wins; a payload that claims another is counted, which
    // is how an operator finds cloned or mis-flashed images (§4.4).
    const std::string_view id_key = m_options.leaf_id_attribute;
    if (!payload.transport_id || id_key.empty())
    {
        return;
    }
    const bool conflict =
        std::ranges::any_of(payload.resources,
                            [&payload, id_key](const std::vector<KeyValue>* resource)
                            {
                                const auto* const declared = StringValue(*resource, id_key);
                                return Declares(*resource, id_key) &&
                                       (declared == nullptr || *declared != payload.leaf_id);
                            });
    if (conflict)
    {
        m_counters.leaf_id_conflicts.fetch_add(1, std::memory_order_relaxed);
    }
}

std::shared_ptr<const LeafSettings> SdkLeafReceiver::UncachedSettings(std::string_view leaf_id,
                                                                      LeafTable::TimePoint now)
{
    const bool rejects = m_options.unknown_leaf == UnknownLeafPolicy::Reject;
    if (rejects && m_unknown.Contains(leaf_id, now))
    {
        return nullptr;
    }
    // Resolved with no lock held; two threads racing on a new leaf may both
    // get here, and the table keeps the first answer (§3.5).
    LeafSettings fresh = ResolveSettings(leaf_id);
    if (rejects && !fresh.configured)
    {
        // A leaf that will be refused gets no leaf-table entry, so a burst of
        // unknown ids cannot evict a leaf that is accepted (#343).
        m_unknown.Insert(leaf_id, now);
        return nullptr;
    }
    EvictionNotice notice{m_deps.metrics_sink};
    return m_table.AdoptSettings(
        leaf_id, std::make_shared<const LeafSettings>(std::move(fresh)), now, notice.Evicted());
}

LeafSettings SdkLeafReceiver::ResolveSettings(std::string_view leaf_id)
{
    LeafSettings settings;
    if (const auto it = m_leaves.find(leaf_id); it != m_leaves.end())
    {
        settings = LeafSettings{
            .configured = true, .time_mode = it->second.time_mode, .resource = it->second.resource};
    }
    const auto answer = AskResolver(leaf_id);
    if (!answer.has_value())
    {
        return settings;
    }
    // The resolver's answer sits above the static entry, per key (§4.3).
    settings.configured = true;
    if (answer->time_mode.has_value())
    {
        settings.time_mode = answer->time_mode;
    }
    const std::uint64_t dropped =
        MergeResolverResource(settings.resource,
                              answer->resource,
                              LeafResourceLayers{
                                  .defaults = &m_options.leaf_defaults_resource,
                                  .declared = nullptr,
                                  .configured = nullptr,
                                  .id_key = m_options.leaf_id_attribute,
                                  .leaf_id = leaf_id,
                                  .budget = BudgetFor(settings).bytes,
                              });
    m_counters.resource_attributes_dropped.fetch_add(dropped, std::memory_order_relaxed);
    return settings;
}

std::optional<LeafConfig> SdkLeafReceiver::AskResolver(std::string_view leaf_id) const
{
    if (!m_options.resolver)
    {
        return std::nullopt;
    }
    try
    {
        return m_options.resolver(leaf_id);
    }
    catch (const std::bad_alloc&)
    {
        // Out of memory is the concentrator's condition, reported as such by
        // Ingest, not a resolver that failed to answer.
        throw;
    }
    catch (const std::exception& e)
    {
        internal::LogImpl(LogLevel::Warn,
                          std::string{"leaf receiver: the leaf config resolver threw ("} +
                              e.what() + "); the leaf is treated as not configured");
        return std::nullopt;
    }
}

std::shared_ptr<const Resource> SdkLeafReceiver::ResourceFor(const Payload& payload,
                                                             std::size_t index)
{
    const std::vector<KeyValue>& declared = *payload.resources.at(index);
    const bool first = index == 0;
    const std::uint64_t hash = first ? payload.first_hash : HashDeclaredResource(declared);
    if (auto cached =
            first ? payload.first_resource : m_table.Find(payload.leaf_id, hash, payload.now);
        cached != nullptr)
    {
        return cached;
    }
    // Resolved with no lock held; two threads racing on a new leaf may both
    // get here, and the table keeps the first (§3.5).
    ResolvedLeafResource resolved = Resolve(payload, index);
    const Resource* const mine = resolved.resource.get();
    EvictionNotice notice{m_deps.metrics_sink};
    auto kept = m_table.Insert(
        payload.leaf_id, hash, std::move(resolved.resource), payload.now, notice.Evicted());
    ReportResourceDrops(payload, resolved.attributes_dropped, kept.get() == mine);
    return kept;
}

ResolvedLeafResource SdkLeafReceiver::Resolve(const Payload& payload, std::size_t index) const
{
    return ResolveLeafResource(LeafResourceLayers{
        .defaults = &m_options.leaf_defaults_resource,
        .declared = payload.resources.at(index),
        .configured = &payload.settings->resource,
        .id_key = m_options.leaf_id_attribute,
        .leaf_id = payload.leaf_id,
        .budget = BudgetFor(*payload.settings).bytes,
    });
}

void SdkLeafReceiver::ReportResourceDrops(const Payload& payload,
                                          std::uint64_t dropped,
                                          bool kept) noexcept
{
    m_counters.resource_attributes_dropped.fetch_add(dropped, std::memory_order_relaxed);
    // One Warn per table entry: only the thread whose Resource the table kept
    // logs, so a race on a new leaf logs once (ICP 0036).
    if (dropped == 0 || !kept)
    {
        return;
    }
    const Budget budget = BudgetFor(*payload.settings);
    try
    {
        internal::LogImpl(LogLevel::Warn,
                          "leaf receiver: leaf '" + payload.leaf_id + "': dropped " +
                              std::to_string(dropped) + " Resource attribute(s) over the " +
                              std::to_string(budget.bytes) + "-byte budget; raise " +
                              std::string{budget.setting} + " to keep them");
    }
    catch (const std::exception&)
    {
        // Composing the line could only fail to allocate. The loss is counted,
        // and the payload, already accepted, must not fail for its Warn.
        return;
    }
}

TimeCorrection SdkLeafReceiver::CorrectionFor(const Payload& payload,
                                              LeafTimeMode mode,
                                              const LeafWireInfo& info,
                                              std::optional<std::int64_t> anchor,
                                              bool& fell_back) const noexcept
{
    // CheckWireInfo has made sure each mode's own attributes are present.
    if (mode == LeafTimeMode::Unix)
    {
        // A full node's own clock: t' = t (§5.6), clamped as every mode is.
        return TimeCorrection{.offset = 0, .fixed = std::nullopt};
    }
    if (mode == LeafTimeMode::SyncRelative)
    {
        if (SyncTrusted(payload, info))
        {
            // A trusted sync: t' = t (§5.3).
            return TimeCorrection{};
        }
        // A stale or wrong sync: corrected as concentrator-stamped (§5.3).
        fell_back = true;
    }
    else if (mode == LeafTimeMode::BootRelative && anchor.has_value())
    {
        // t' = t + B (§5.4). With no anchor — a delayed payload of the leaf's
        // previous boot, which must not touch the current boot's — it is
        // corrected as concentrator-stamped below (§4.3).
        return TimeCorrection{.offset = *anchor, .fixed = std::nullopt};
    }
    return ConcentratorStamped(payload.received, info.encode_time);
}

AnchorSample SdkLeafReceiver::SampleOf(const Payload& payload,
                                       const LeafWireInfo& info) const noexcept
{
    return AnchorSample{
        .offset = SaturatingSub(payload.received, info.encode_time.value_or(0)),
        .at = payload.received,
        .window = SaturatingNs(m_options.boot_anchor_window),
    };
}

void SdkLeafReceiver::Enqueue(Payload& payload, IngestResult& result)
{
    CountIdConflict(payload);
    bool fell_back = false;
    for (std::size_t i = 0; i < payload.decoded.size(); ++i)
    {
        auto& rs = payload.decoded[i];
        const LeafWireInfo& info = payload.infos[i];
        m_counters.leaf_reported_drops.fetch_add(NonNegative(info.dropped_spans) +
                                                     NonNegative(info.dropped_items),
                                                 std::memory_order_relaxed);
        m_counters.resource_attributes_dropped.fetch_add(rs.dropped_resource_attributes,
                                                         std::memory_order_relaxed);
        RecordDrop(DropReason::SpanAttributeLimit, rs.dropped_span_attributes);

        const TimeCorrection correction = CorrectionFor(
            payload, payload.modes.at(i), info, ObserveTraceBoot(payload, i), fell_back);
        EnqueueResourceSpans(ResourceFor(payload, i), correction, rs, result);
    }
    if (fell_back)
    {
        m_counters.time_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
}

std::optional<std::int64_t> SdkLeafReceiver::ObserveTraceBoot(const Payload& payload,
                                                              std::size_t index)
{
    // Trace payloads carry no seq: only a new boot_id says anything about the
    // leaf's boot (§4.3). A boot-relative one also brings an anchor sample,
    // taken under the same lock; one of the previous boot brings none, and is
    // forwarded as concentrator-stamped.
    const LeafWireInfo& info = payload.infos.at(index);
    const bool boot_relative = payload.modes.at(index) == LeafTimeMode::BootRelative;
    const auto boot_id = NonZero(info.boot_id);
    if (!boot_relative && !boot_id.has_value())
    {
        return std::nullopt;
    }
    EvictionNotice notice{m_deps.metrics_sink};
    const BootUpdate update =
        m_table.ObserveBoot(payload.leaf_id,
                            BootObservation{.signal = LeafSignal::Traces,
                                            .boot_id = boot_id,
                                            .seq = 0,
                                            .encode_time = info.encode_time,
                                            .uptime = std::nullopt},
                            std::nullopt,
                            boot_relative ? std::optional{SampleOf(payload, info)} : std::nullopt,
                            payload.now,
                            notice.Evicted());
    CountBoot(update.decision);
    return update.anchor;
}

SdkLeafReceiver::PreparedResource SdkLeafReceiver::PrepareResource(const Payload& payload,
                                                                   std::size_t index,
                                                                   const PreparedResource* last)
{
    const bool first = index == 0;
    PreparedResource prepared;
    prepared.offer.declared_hash =
        first ? payload.first_hash : HashDeclaredResource(*payload.resources.at(index));
    if (last != nullptr && last->offer.declared_hash == prepared.offer.declared_hash)
    {
        // A node's meter scopes share its Resource, resolved just now.
        prepared.offer.resource = last->offer.resource;
        return prepared;
    }
    prepared.offer.resource =
        first ? payload.first_resource
              : m_table.Find(payload.leaf_id, prepared.offer.declared_hash, payload.now);
    if (prepared.offer.resource == nullptr)
    {
        ResolvedLeafResource resolved = Resolve(payload, index);
        prepared.offer.resource = std::move(resolved.resource);
        prepared.attributes_dropped = resolved.attributes_dropped;
    }
    return prepared;
}

SdkLeafReceiver::PreparedMetrics SdkLeafReceiver::PrepareMetrics(Payload& payload)
{
    PreparedMetrics prepared;
    prepared.resources.resize(payload.metrics.size());
    std::size_t scopes = 0;
    const PreparedResource* last = nullptr;
    for (std::size_t i = 0; i < payload.metrics.size(); ++i)
    {
        auto& rm = payload.metrics[i];
        prepared.points += static_cast<std::uint32_t>(DecodedPoints(rm));
        DropEmptyMetrics(rm);
        if (rm.scopes.empty())
        {
            // Not forwarded, so it needs no Resource.
            continue;
        }
        scopes += rm.scopes.size();
        prepared.resources[i] = PrepareResource(payload, i, last);
        last = &prepared.resources[i];
    }
    prepared.scopes.reserve(scopes);
    return prepared;
}

void SdkLeafReceiver::CommitResources(const Payload& payload,
                                      const BootUpdate& boot,
                                      std::vector<PreparedResource>& resources) noexcept
{
    const bool leaf = payload.infos.front().declared;
    for (auto& [offer, attributes_dropped] : resources)
    {
        if (offer.resource == nullptr)
        {
            continue;
        }
        // A leaf's was cached with its sequence decision.
        auto kept = leaf ? boot.resource : m_table.Cache(payload.leaf_id, offer, payload.now);
        ReportResourceDrops(payload, attributes_dropped, kept == offer.resource);
        offer.resource = std::move(kept);
    }
}

bool SdkLeafReceiver::EnqueueMetrics(Payload& payload, IngestResult& result)
{
    // All that can throw comes first, and changes and counts nothing: a
    // payload there is no memory for is only an out-of-memory one, and leaves
    // the leaf's sequence as it was, so handed in again it is taken. Sequence
    // throws only before it changes anything, and caches the leaf's Resource
    // only with a payload it accepts: a stale one leaves it alone (§4.3).
    PreparedMetrics prepared = PrepareMetrics(payload);
    // A leaf's payload has one ResourceMetrics. A full node's may have more,
    // but no header: they share the first's info, mode and correction.
    const LeafWireInfo& info = payload.infos.front();
    BootUpdate boot;
    const ResourceOffer& offer = prepared.resources.front().offer;
    const bool sequenced = !info.declared || Sequence(LeafSignal::Metrics,
                                                      payload,
                                                      StartCandidate(payload),
                                                      offer.resource != nullptr ? &offer : nullptr,
                                                      boot);
    CountIdConflict(payload);
    if (!sequenced)
    {
        // A duplicate, late or stale payload: its values are already, or no
        // longer, the leaf's latest (§4.3).
        result.metric_points_dropped = prepared.points;
        return false;
    }
    CommitResources(payload, boot, prepared.resources);
    m_counters.metric_payloads_accepted.fetch_add(1, std::memory_order_relaxed);
    m_counters.leaf_reported_drops.fetch_add(NonNegative(info.dropped_measurements),
                                             std::memory_order_relaxed);

    bool fell_back = false;
    const TimeCorrection correction =
        CorrectionFor(payload, payload.modes.front(), info, boot.anchor, fell_back);
    if (fell_back)
    {
        m_counters.time_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    // A leaf's start comes from the per-boot cache; a full node's is its own.
    const auto start = info.declared ? boot.decision.metric_start : std::nullopt;
    for (std::size_t i = 0; i < payload.metrics.size(); ++i)
    {
        auto& rm = payload.metrics[i];
        m_counters.resource_attributes_dropped.fetch_add(rm.dropped_resource_attributes,
                                                         std::memory_order_relaxed);
        // A full node's Summary points, and its histogram points with no sum,
        // have no MetricData: dropped and counted (§4.1).
        result.metric_points_dropped +=
            static_cast<std::uint32_t>(rm.summary_points + rm.points_without_sum);
        ApplyMetricTimes(rm, correction, start);
        MoveScopes(rm, prepared.resources[i].offer.resource, prepared.scopes);
    }
    if (prepared.points == 0)
    {
        // Nothing to hold: no empty leaf snapshot, and no full-node entry the
        // queue's point cap could not see (§4.2).
        return true;
    }
    const bool taken = m_deps.metrics_sink->Offer(LeafMetricsBatch{
        .leaf_id = std::move(payload.leaf_id),
        .full_node = !info.declared,
        .boot_epoch = boot.decision.epoch,
        .seq = info.declared ? static_cast<std::uint64_t>(info.seq.value_or(0)) : 0,
        .incarnation = boot.incarnation,
        .scopes = std::move(prepared.scopes),
        .points = prepared.points,
    });
    (taken ? result.metric_points_accepted : result.metric_points_dropped) += prepared.points;
    return true;
}

std::vector<SdkLeafReceiver::PreparedResource> SdkLeafReceiver::PrepareLogs(const Payload& payload)
{
    std::vector<PreparedResource> resources(payload.logs.size());
    const PreparedResource* last = nullptr;
    for (std::size_t i = 0; i < resources.size(); ++i)
    {
        // One with no record is not forwarded, so it needs no Resource.
        if (DecodedRecords(payload.logs[i]) > 0)
        {
            resources[i] = PrepareResource(payload, i, last);
            last = &resources[i];
        }
    }
    return resources;
}

bool SdkLeafReceiver::EnqueueLeafLogs(Payload& payload, IngestResult& result)
{
    // As for metrics: all that can throw comes first, and changes and counts
    // nothing. The sequence decision caches the Resource, only with a payload
    // it accepts.
    std::vector<PreparedResource> resources = PrepareLogs(payload);
    auto& rl = payload.logs.front();
    const LeafWireInfo& info = payload.infos.front();
    const ResourceOffer& offer = resources.front().offer;
    BootUpdate boot;
    const bool sequenced = Sequence(LeafSignal::Logs,
                                    payload,
                                    std::nullopt,
                                    offer.resource != nullptr ? &offer : nullptr,
                                    boot);
    CountIdConflict(payload);
    if (!sequenced)
    {
        result.log_records_dropped = static_cast<std::uint32_t>(DecodedRecords(rl));
        return false;
    }
    CommitResources(payload, boot, resources);
    m_counters.log_payloads_accepted.fetch_add(1, std::memory_order_relaxed);
    m_counters.leaf_reported_drops.fetch_add(NonNegative(info.dropped_logs),
                                             std::memory_order_relaxed);
    m_counters.leaf_truncated_bodies.fetch_add(NonNegative(info.truncated_bodies),
                                               std::memory_order_relaxed);
    CountLogs(rl);

    bool fell_back = false;
    const TimeCorrection correction =
        CorrectionFor(payload, payload.modes.front(), info, boot.anchor, fell_back);
    if (fell_back)
    {
        m_counters.time_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    ApplyLeafLogTimes(rl, correction, payload.received);
    EnqueueRecords(rl, boot.resource, result);
    return true;
}

void SdkLeafReceiver::EnqueueNodeLogs(Payload& payload, IngestResult& result)
{
    // Every Resource first: a failed allocation then queues and counts nothing.
    std::vector<PreparedResource> resources = PrepareLogs(payload);
    CountIdConflict(payload);
    CommitResources(payload, BootUpdate{}, resources);
    m_counters.log_payloads_accepted.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < resources.size(); ++i)
    {
        auto& rl = payload.logs[i];
        CountLogs(rl);
        result.log_records_dropped += static_cast<std::uint32_t>(rl.unrepresentable_bodies);
        // The node's own clock: its times are kept (ICP 0036, §5.6).
        FillObservedTimes(rl, payload.received);
        EnqueueRecords(rl, resources[i].offer.resource, result);
    }
}

void SdkLeafReceiver::CountLogs(const internal::DecodedResourceLogs& rl) noexcept
{
    m_counters.resource_attributes_dropped.fetch_add(rl.dropped_resource_attributes,
                                                     std::memory_order_relaxed);
    RecordDrop(DropReason::LogAttributeLimit, rl.dropped_log_attributes);
}

void SdkLeafReceiver::EnqueueRecords(internal::DecodedResourceLogs& rl,
                                     const std::shared_ptr<const Resource>& resource,
                                     IngestResult& result) const noexcept
{
    for (auto& scope : rl.scopes)
    {
        for (auto& record : scope.records)
        {
            const bool taken = EnqueueRecord(record, scope.scope, resource);
            ++(taken ? result.log_records_accepted : result.log_records_dropped);
        }
    }
}

bool SdkLeafReceiver::EnqueueRecord(LogRecord& record,
                                    const internal::InstrumentationScope& scope,
                                    const std::shared_ptr<const Resource>& resource) const noexcept
{
    ApplyLogLimits(record, m_deps.log_limits, m_deps.diagnostics);
    if (m_deps.batch_log_processor != nullptr)
    {
        return m_deps.batch_log_processor->Enqueue(std::move(record), scope, resource);
    }
    m_deps.log_processor->OnEmit(std::move(record), scope, resource);
    return true;
}

bool SdkLeafReceiver::Sequence(LeafSignal signal,
                               const Payload& payload,
                               std::optional<std::int64_t> start,
                               const ResourceOffer* offer,
                               BootUpdate& boot)
{
    const LeafWireInfo& info = payload.infos.front();
    const LeafTimeMode mode = payload.modes.front();
    // encode_time is the leaf's uptime in these modes; in sync-relative mode
    // it is Unix time.
    const bool uptime = mode == LeafTimeMode::BootRelative ||
                        (mode == LeafTimeMode::ConcentratorStamped && info.encode_time.has_value());
    const BootObservation observation{
        .signal = signal,
        .boot_id = NonZero(info.boot_id),
        .seq = static_cast<std::uint64_t>(info.seq.value_or(0)),
        .encode_time = info.encode_time,
        .uptime = uptime ? info.encode_time : std::nullopt,
    };
    // The boot decision and, for a boot-relative payload, its anchor sample,
    // in one acquisition of the table's lock.
    const bool boot_relative = mode == LeafTimeMode::BootRelative;
    EvictionNotice notice{m_deps.metrics_sink};
    boot =
        m_table.ObserveBoot(payload.leaf_id,
                            observation,
                            start,
                            boot_relative ? std::optional{SampleOf(payload, info)} : std::nullopt,
                            payload.now,
                            notice.Evicted(),
                            offer);
    CountBoot(boot.decision);
    switch (boot.decision.verdict)
    {
        case BootVerdict::Accept:
            return true;
        case BootVerdict::Duplicate:
            m_counters.payloads_duplicate.fetch_add(1, std::memory_order_relaxed);
            return false;
        default:
            m_counters.payloads_stale.fetch_add(1, std::memory_order_relaxed);
            return false;
    }
}

std::optional<std::int64_t> SdkLeafReceiver::StartCandidate(const Payload& payload) const
{
    const LeafWireInfo& info = payload.infos.front();
    if (!info.encode_time.has_value())
    {
        // Concentrator-stamped with no clock: the first payload's arrival,
        // the one start that does not survive a lost payload (§4.3).
        return std::max<std::int64_t>(0, payload.received);
    }
    const auto delta = TimeSinceAttach(payload.metrics.front());
    if (!delta.has_value())
    {
        return std::nullopt;
    }
    // Synced: encode_time is already Unix. Otherwise the arrival less the
    // leaf's time since attach.
    const bool synced =
        payload.modes.front() == LeafTimeMode::SyncRelative && SyncTrusted(payload, info);
    const std::int64_t base = synced ? *info.encode_time : payload.received;
    return std::max<std::int64_t>(0, SaturatingSub(base, *delta));
}

bool SdkLeafReceiver::SyncTrusted(const Payload& payload, const LeafWireInfo& info) const noexcept
{
    const SyncLimits limits{.max_sync_age = SaturatingNs(m_options.max_sync_age),
                            .max_clock_skew = SaturatingNs(m_options.max_clock_skew)};
    return SyncRelative(
               payload.received, info.encode_time.value_or(0), info.sync_age.value_or(0), limits)
        .has_value();
}

void SdkLeafReceiver::CountBoot(const BootDecision& decision) noexcept
{
    if (decision.rebooted)
    {
        m_counters.leaf_restarts.fetch_add(1, std::memory_order_relaxed);
    }
    m_counters.payloads_lost.fetch_add(decision.lost, std::memory_order_relaxed);
    m_counters.payloads_recovered.fetch_add(decision.recovered ? 1 : 0, std::memory_order_relaxed);
}

void SdkLeafReceiver::EnqueueResourceSpans(const std::shared_ptr<const Resource>& resource,
                                           const TimeCorrection& correction,
                                           internal::DecodedResourceSpans& rs,
                                           IngestResult& result) const noexcept
{
    for (auto& scope : rs.scopes)
    {
        for (auto& span : scope.spans)
        {
            EnqueueSpan(span, scope.scope, resource, correction, result);
        }
    }
}

void SdkLeafReceiver::EnqueueSpan(internal::SpanRecord& span,
                                  const internal::InstrumentationScope& scope,
                                  const std::shared_ptr<const Resource>& resource,
                                  const TimeCorrection& correction,
                                  IngestResult& result) const noexcept
{
    // §3.6 step 1: leaf timestamps become Unix times.
    ApplyTimeCorrection(span, correction);
    ApplySpanLimits(span, m_deps.span_limits, m_deps.diagnostics);

    // Every span is sampled as a root (§3.6): a leaf does no sampling, so
    // there is no parent decision to inherit, and a trace-id sampler then
    // decides the same for every span of a trace. As for an in-process root,
    // a kept span takes the sampler's additional attributes, under the span
    // limits, and its trace state when it sets one (#340).
    const internal::SamplingContext ctx{
        .parent = {},
        .span_kind = span.kind,
        .span_name = span.name,
        .initial_attributes = span.attributes,
        .links = span.links,
        .trace_id = span.context.trace_id,
    };
    const internal::SamplingResult sampling = m_deps.sampler->ShouldSample(ctx);
    if (sampling.decision != internal::SamplingDecision::RecordAndSample)
    {
        ++result.spans_sampled_out;
        return;
    }
    AppendAttributes(
        span.attributes, sampling.additional_attributes, m_deps.span_limits, m_deps.diagnostics);
    if (sampling.trace_state.has_value())
    {
        span.context.trace_state = *sampling.trace_state;
    }
    span.context.trace_flags = TraceFlags{TraceFlags::kSampled};
    span.resource = resource;
    if (m_deps.batch_processor == nullptr)
    {
        m_deps.processor->OnEnd(std::move(span), scope);
        ++result.spans_accepted;
        return;
    }
    if (m_deps.batch_processor->Enqueue(std::move(span), scope))
    {
        ++result.spans_accepted;
        return;
    }
    ++result.spans_dropped;
}

IngestResult SdkLeafReceiver::Reject(IngestStatus status, DropReason reason) noexcept
{
    RecordDrop(reason, 1);
    m_counters.payloads_rejected.fetch_add(1, std::memory_order_relaxed);
    return IngestResult{.status = status};
}

std::int64_t SdkLeafReceiver::ReceivedNs(const IngestRequest& request) const noexcept
{
    std::chrono::system_clock::time_point r;
    if (request.received_at.has_value())
    {
        r = *request.received_at;
    }
    else
    {
        r = m_deps.clock != nullptr ? m_deps.clock->Now() : std::chrono::system_clock::now();
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(r.time_since_epoch()).count();
}

LeafTable::TimePoint SdkLeafReceiver::SteadyNow() const noexcept
{
    return m_deps.steady_clock != nullptr ? m_deps.steady_clock->Now()
                                          : std::chrono::steady_clock::now();
}

bool SdkLeafReceiver::RefusedBeforeDecode(const IngestRequest& request, LeafTable::TimePoint now)
{
    // A transport id is enough to refuse an unknown leaf before paying for
    // the decode: when no resolver can configure it, or when the resolver's
    // "not configured" for it is still cached.
    if (request.leaf_id.empty() || m_options.unknown_leaf != UnknownLeafPolicy::Reject ||
        m_leaves.contains(request.leaf_id))
    {
        return false;
    }
    return !m_options.resolver || m_unknown.Contains(request.leaf_id, now);
}

void SdkLeafReceiver::RecordDrop(DropReason reason, std::uint64_t n) const noexcept
{
    if (n > 0 && m_deps.diagnostics != nullptr)
    {
        m_deps.diagnostics->RecordDrop(reason, n);
    }
}

void SdkLeafReceiver::RecordOutOfMemory() noexcept
{
    const std::uint64_t count =
        m_counters.payloads_out_of_memory.fetch_add(1, std::memory_order_relaxed) + 1;
    // The internal log is not rate-limited yet (error-model.md §9.2), so this
    // limits itself: the 1st, 2nd, 4th, 8th ... failure is logged.
    if ((count & (count - 1)) == 0)
    {
        internal::LogImpl(LogLevel::Warn,
                          "leaf receiver: allocation failed while ingesting a payload; it was not "
                          "processed (payloads_out_of_memory in LeafReceiver::Stats)");
    }
}

void SdkLeafReceiver::MarkShutDown() noexcept
{
    m_shut_down.store(true, std::memory_order_release);
}

LeafReceiverStats SdkLeafReceiver::Stats() const noexcept
{
    const auto& late = m_counters.payloads_post_shutdown;
    const std::uint64_t traces = m_counters.trace_payloads_accepted.load(std::memory_order_relaxed);
    const std::uint64_t metrics =
        m_counters.metric_payloads_accepted.load(std::memory_order_relaxed);
    const std::uint64_t logs = m_counters.log_payloads_accepted.load(std::memory_order_relaxed);
    const std::uint64_t lost = m_counters.payloads_lost.load(std::memory_order_relaxed);
    const std::uint64_t recovered = m_counters.payloads_recovered.load(std::memory_order_relaxed);
    return LeafReceiverStats{
        .payloads_accepted = traces + metrics + logs,
        .payloads_rejected = m_counters.payloads_rejected.load(std::memory_order_relaxed),
        .leaves_tracked = m_table.Size(),
        .leaves_evicted = m_table.Evicted(),
        .leaf_reported_drops = m_counters.leaf_reported_drops.load(std::memory_order_relaxed),
        .time_fallbacks = m_counters.time_fallbacks.load(std::memory_order_relaxed),
        .payloads_out_of_memory = m_counters.payloads_out_of_memory.load(std::memory_order_relaxed),
        .resource_attributes_dropped =
            m_counters.resource_attributes_dropped.load(std::memory_order_relaxed),
        .leaf_id_conflicts = m_counters.leaf_id_conflicts.load(std::memory_order_relaxed),
        .payloads_post_shutdown = late.load(std::memory_order_relaxed),  // NOSONAR(cpp:S8417)
        .trace_payloads_accepted = traces,
        .metric_payloads_accepted = metrics,
        .log_payloads_accepted = logs,
        .payloads_lost = lost - std::min(lost, recovered),
        .payloads_duplicate = m_counters.payloads_duplicate.load(std::memory_order_relaxed),
        .payloads_stale = m_counters.payloads_stale.load(std::memory_order_relaxed),
        .leaf_restarts = m_counters.leaf_restarts.load(std::memory_order_relaxed),
        .metric_starts_remapped = m_table.StartsRemapped(),
        .leaf_truncated_bodies = m_counters.leaf_truncated_bodies.load(std::memory_order_relaxed),
    };
}

}  // namespace microtel::sdk
