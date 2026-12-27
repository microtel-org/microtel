// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/batch.hpp"
#include "microtel/internal/clock.hpp"
#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/log_record_processor.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"
#include "microtel/internal/processor.hpp"
#include "microtel/internal/sampler.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"

#include "sdk/leaf_boot.hpp"
#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_resource.hpp"
#include "sdk/leaf_table.hpp"
#include "sdk/leaf_time.hpp"
#include "sdk/log_limits.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace microtel::sdk
{

class BatchLogRecordProcessor;
class BatchSpanProcessor;

/// @brief What the receiver borrows from its Provider.
struct LeafReceiverDeps
{
    /// Keeps `sampler`, `processor` and `diagnostics` alive for as long as the
    /// receiver lives, which may be past its Provider (the `TracePipeline`, as
    /// for a tracer; issue #285). Null when the caller guarantees it.
    std::shared_ptr<const void> owner;
    /// Borrowed. The Provider's sampler; every span is sampled as a root.
    internal::ISampler* sampler = nullptr;
    /// Borrowed. Where accepted spans go.
    internal::ISpanProcessor* processor = nullptr;
    /// Borrowed alias of `processor` when it is a `BatchSpanProcessor`, whose
    /// `Enqueue` says whether a span was queued; null otherwise, in which case
    /// every span handed to `OnEnd` is reported as accepted.
    BatchSpanProcessor* batch_processor = nullptr;
    /// Borrowed, or null to count nothing.
    internal::IDiagnosticsSink* diagnostics = nullptr;
    /// Owned. The OTLP decoder (upb in production, a mock or fake in tests).
    std::unique_ptr<internal::IOtlpTraceDecoder> decoder;
    /// The Provider's span limits, applied to every decoded span (§3.6).
    SpanLimitOptions span_limits;
    /// Borrowed. The wall clock read for `R` when a request carries no
    /// `received_at` (§5.1); null means `std::chrono::system_clock`.
    const internal::IClock* clock = nullptr;
    /// Borrowed. The clock the leaf table's idle timeout runs on (§4.5); null
    /// means `std::chrono::steady_clock`.
    const internal::ISteadyClock* steady_clock = nullptr;
    /// Owned. The metrics decoder (`docs/leaf-metrics-logs-design.md` §4.1);
    /// null, or a null `metrics_sink`, means no metrics pipeline: metrics
    /// payloads are then `IngestStatus::Disabled`.
    std::unique_ptr<internal::IOtlpMetricsDecoder> metrics_decoder = nullptr;
    /// Borrowed. Where accepted metrics payloads go (design §4.2); must
    /// outlive the receiver, or be kept alive by `owner`.
    ILeafMetricsSink* metrics_sink = nullptr;
    /// Owned. The logs decoder (design §4.1); null, or a null
    /// `log_processor`, means no logs pipeline: logs payloads are then
    /// `IngestStatus::Disabled`.
    std::unique_ptr<internal::IOtlpLogsDecoder> logs_decoder = nullptr;
    /// Keeps `log_processor` alive as `owner` does the rest (the
    /// `LogPipeline`). Apart from `owner`, so that neither replaces the other.
    std::shared_ptr<const void> log_owner = nullptr;
    /// Borrowed. Where accepted log records go, each with its leaf's Resource.
    internal::ILogRecordProcessor* log_processor = nullptr;
    /// Borrowed alias of `log_processor` when it is a
    /// `BatchLogRecordProcessor`, as `batch_processor` is of `processor`.
    BatchLogRecordProcessor* batch_log_processor = nullptr;
    /// The Provider's log limits, applied to every decoded record.
    LogLimitOptions log_limits{};
};

/// @brief The concentrator's `LeafReceiver` (`docs/leaf-concentrator-design.md`
///        §3–§5; ICP 0034).
///
/// `Ingest`, on the caller's thread and never blocking: size limits, decode,
/// validation of the whole payload (any failure rejects all of it), leaf
/// identity, the leaf's settings (static `leaves` entry and resolver answer,
/// cached in the leaf table), the time-mode rule of §5.1, Resource resolution
/// through the leaf table, time correction (§5.2–§5.4), span limits, root
/// sampling, and `Enqueue` into the Provider's span processor with the leaf's
/// Resource on every record.
///
/// A metrics payload (`docs/leaf-metrics-logs-design.md` §4.1, §4.3) takes
/// the same path to its leaf's settings and Resource, with its own decoder and
/// validation, then the leaf's boot and sequence state: a duplicate, late or
/// stale payload is dropped and counted, and an accepted one has its times
/// corrected, its start taken from the per-boot cache, and is offered to the
/// metrics sink.
///
/// A logs payload takes the metrics payload's path, except that a late one is
/// accepted once within the reorder window, and that its leaf's Resource is
/// cached only once the payload is accepted. Its records get the Provider's
/// log limits and go to the log processor. Nothing after the sequence decision
/// allocates here, so an `OutOfMemory` payload has not used its sequence
/// number and may be handed in again.
///
/// @threadsafety Thread-safe. `Ingest` and `Stats` may run concurrently from
///               any threads. The only lock is the leaf table's (§3.5).
class SdkLeafReceiver final : public microtel::LeafReceiver
{
public:
    /// @throws std::bad_alloc while copying the per-leaf configuration.
    SdkLeafReceiver(LeafReceiverOptions options, LeafReceiverDeps deps);

    ~SdkLeafReceiver() noexcept override = default;

    SdkLeafReceiver(const SdkLeafReceiver&) = delete;
    SdkLeafReceiver& operator=(const SdkLeafReceiver&) = delete;
    SdkLeafReceiver(SdkLeafReceiver&&) = delete;
    SdkLeafReceiver& operator=(SdkLeafReceiver&&) = delete;

    [[nodiscard]] IngestResult Ingest(const IngestRequest& request) noexcept override;

    [[nodiscard]] LeafReceiverStats Stats() const noexcept override;

    /// @brief Refuse every later payload as `IngestStatus::ShutDown`.
    ///
    /// Called by `SdkProvider::Shutdown`, and by its fork-child handler: a
    /// single release store, so it is async-signal-safe.
    void MarkShutDown() noexcept;

private:
    struct Payload;
    struct PreparedResource;
    struct PreparedMetrics;
    struct Budget
    {
        std::uint32_t bytes = 0;
        std::string_view setting;  ///< its `[concentrator]` key, for the log
    };
    struct Counters
    {
        std::atomic<std::uint64_t> trace_payloads_accepted{0};
        std::atomic<std::uint64_t> metric_payloads_accepted{0};
        std::atomic<std::uint64_t> log_payloads_accepted{0};
        std::atomic<std::uint64_t> payloads_rejected{0};
        std::atomic<std::uint64_t> payloads_lost{0};
        /// Late logs payloads taken off `payloads_lost`. Apart from it: two
        /// threads may count one leaf's loss and recovery in either order.
        std::atomic<std::uint64_t> payloads_recovered{0};
        std::atomic<std::uint64_t> payloads_duplicate{0};
        std::atomic<std::uint64_t> payloads_stale{0};
        std::atomic<std::uint64_t> leaf_restarts{0};
        std::atomic<std::uint64_t> leaf_reported_drops{0};
        std::atomic<std::uint64_t> leaf_truncated_bodies{0};
        std::atomic<std::uint64_t> payloads_out_of_memory{0};
        std::atomic<std::uint64_t> resource_attributes_dropped{0};
        std::atomic<std::uint64_t> leaf_id_conflicts{0};
        std::atomic<std::uint64_t> time_fallbacks{0};
        std::atomic<std::uint64_t> payloads_post_shutdown{0};
    };

    /// The body of `Ingest`; may throw `std::bad_alloc`. Fills @p result as
    /// it goes, so a failure part-way still reports what was enqueued.
    void IngestOrThrow(const IngestRequest& request, IngestResult& result);
    /// Whether the receiver has a pipeline for @p signal.
    [[nodiscard]] bool Handles(LeafSignal signal) const noexcept;
    /// The checks every payload passes before its decode: size, leaf id
    /// length, and an unknown leaf refused by its transport id.
    [[nodiscard]] bool Precheck(const IngestRequest& request,
                                const Payload& payload,
                                IngestResult& result);
    /// Decode and check a trace payload; on failure @p result says why.
    [[nodiscard]] bool Admit(const IngestRequest& request, Payload& payload, IngestResult& result);
    /// Decode and check a metrics payload (design §4.1); on failure @p result
    /// says why.
    [[nodiscard]] bool AdmitMetrics(const IngestRequest& request,
                                    Payload& payload,
                                    IngestResult& result);
    /// Decode and check a logs payload (design §4.1); on failure @p result
    /// says why.
    [[nodiscard]] bool AdmitLogs(const IngestRequest& request,
                                 Payload& payload,
                                 IngestResult& result);
    /// Read the header of every ResourceLogs into @p payload; false when one is
    /// invalid, or a leaf's is not the payload's only one.
    [[nodiscard]] static bool CheckLogs(Payload& payload);
    /// Hand an admitted payload on, by its signal.
    /// @return false when it was dropped whole.
    [[nodiscard]] bool Dispatch(LeafSignal signal, Payload& payload, IngestResult& result);
    /// Reject @p failure from a decoder.
    [[nodiscard]] IngestResult RejectDecode(internal::DecodeFailure failure) noexcept;
    /// Leaf identity (§4.1), the unknown-leaf rule (§4.4) and the time-mode
    /// rule (§5.1), for a payload that decoded and passed its own checks.
    [[nodiscard]] bool Identify(const IngestRequest& request,
                                Payload& payload,
                                IngestResult& result);
    /// The settings of a leaf the table has none for, resolved (§4.3); the
    /// resolver runs with no lock held. Null for a leaf `unknown_leaf =
    /// Reject` refuses: its negative answer goes to `m_unknown`, not the table.
    [[nodiscard]] std::shared_ptr<const LeafSettings> UncachedSettings(std::string_view leaf_id,
                                                                       LeafTable::TimePoint now);
    /// The static entry for @p leaf_id with the resolver's answer over it.
    [[nodiscard]] LeafSettings ResolveSettings(std::string_view leaf_id);
    /// The resolver's answer, or nullopt when there is no resolver or it
    /// threw anything but `std::bad_alloc`, which propagates.
    [[nodiscard]] std::optional<LeafConfig> AskResolver(std::string_view leaf_id) const;
    /// The leaf's Resource for the payload's ResourceSpans @p index, from the
    /// table, or resolved and cached; the first's was looked up by `Identify`.
    [[nodiscard]] std::shared_ptr<const Resource> ResourceFor(const Payload& payload,
                                                              std::size_t index);
    /// The Resource of the payload's ResourceSpans, ResourceMetrics or
    /// ResourceLogs @p index, resolved; touches neither the leaf table nor a counter.
    [[nodiscard]] ResolvedLeafResource Resolve(const Payload& payload, std::size_t index) const;
    /// Count the attributes a Resource lost to its budget and, when @p kept
    /// says the table took it, warn.
    void ReportResourceDrops(const Payload& payload, std::uint64_t dropped, bool kept) noexcept;
    /// How one ResourceSpans' or ResourceMetrics' timestamps become Unix
    /// times (§5), given the boot-relative @p anchor the leaf table returned
    /// (none for a previous boot's payload, corrected as concentrator-stamped);
    /// sets @p fell_back on a sync-relative fallback.
    [[nodiscard]] TimeCorrection CorrectionFor(const Payload& payload,
                                               LeafTimeMode mode,
                                               const LeafWireInfo& info,
                                               std::optional<std::int64_t> anchor,
                                               bool& fell_back) const noexcept;
    /// A boot-relative payload's anchor sample (§5.4).
    [[nodiscard]] AnchorSample SampleOf(const Payload& payload,
                                        const LeafWireInfo& info) const noexcept;
    /// Limits, sampling and enqueue for every span of the payload.
    void Enqueue(Payload& payload, IngestResult& result);
    /// ResourceSpans @p index against the leaf's boot state: a new `boot_id`
    /// is a reboot (design §4.3), and a boot-relative one adds its anchor
    /// sample. @return the anchor, unset when there is none to use.
    [[nodiscard]] std::optional<std::int64_t> ObserveTraceBoot(const Payload& payload,
                                                               std::size_t index);
    /// Sequence, time correction and hand-off of an admitted metrics payload,
    /// all of it in one offer, so the sink takes it whole or not at all; a
    /// batch with no point is not offered. Moves the leaf id out.
    /// @return false when the payload was dropped whole as a duplicate, late
    ///         or stale one.
    [[nodiscard]] bool EnqueueMetrics(Payload& payload, IngestResult& result);
    /// The same for logs: the Resource of each ResourceLogs that has a record,
    /// index-aligned with them.
    [[nodiscard]] std::vector<PreparedResource> PrepareLogs(const Payload& payload);
    /// An admitted leaf's logs payload: Resource, sequence, times, hand-off.
    /// @return false when the payload was dropped whole as a duplicate or
    ///         stale one, having changed nothing but that count.
    [[nodiscard]] bool EnqueueLeafLogs(Payload& payload, IngestResult& result);
    /// An admitted full node's logs payload, of any number of ResourceLogs.
    void EnqueueNodeLogs(Payload& payload, IngestResult& result);
    /// What an accepted ResourceLogs lost on the way.
    void CountLogs(const internal::DecodedResourceLogs& rl) noexcept;
    /// Limits and hand-off for every record of @p rl; moves them out.
    void EnqueueRecords(internal::DecodedResourceLogs& rl,
                        const std::shared_ptr<const Resource>& resource,
                        IngestResult& result) const noexcept;
    /// Limits and hand-off for one record; moves it out.
    /// @return whether the log processor took it, as far as it says.
    [[nodiscard]] bool EnqueueRecord(
        LogRecord& record,
        const internal::InstrumentationScope& scope,
        const std::shared_ptr<const Resource>& resource) const noexcept;
    /// Everything `EnqueueMetrics` does that can throw but the sequence: finds
    /// or resolves the Resource of each ResourceMetrics that has a point.
    /// Counts nothing and caches nothing.
    [[nodiscard]] PreparedMetrics PrepareMetrics(Payload& payload);
    /// The Resource of ResourceMetrics or ResourceLogs @p index; @p last is the one prepared
    /// before it, or null.
    [[nodiscard]] PreparedResource PrepareResource(const Payload& payload,
                                                   std::size_t index,
                                                   const PreparedResource* last);
    /// Cache an accepted payload's Resources, count what resolving them
    /// dropped, and put the kept ones in @p resources.
    void CommitResources(const Payload& payload,
                         const BootUpdate& boot,
                         std::vector<PreparedResource>& resources) noexcept;
    /// The leaf's boot and sequence state for a metrics or logs payload from a
    /// leaf, counted; false when the payload is to be dropped.
    /// @param start the metrics start it would fix; none for logs.
    /// @param offer its Resource, cached if it is accepted; null for none.
    [[nodiscard]] bool Sequence(LeafSignal signal,
                                const Payload& payload,
                                std::optional<std::int64_t> start,
                                const ResourceOffer* offer,
                                BootUpdate& boot);
    /// The metrics start the payload would fix for its boot (ICP 0050
    /// Decision 2), by its time mode.
    [[nodiscard]] std::optional<std::int64_t> StartCandidate(const Payload& payload) const;
    /// Whether a sync-relative payload's clock passes §5.3's trust test.
    [[nodiscard]] bool SyncTrusted(const Payload& payload, const LeafWireInfo& info) const noexcept;
    /// Count what @p decision says about the leaf: a reboot, payloads lost or
    /// recovered.
    void CountBoot(const BootDecision& decision) noexcept;
    /// Limits, sampling and enqueue for every span of one ResourceSpans.
    void EnqueueResourceSpans(const std::shared_ptr<const Resource>& resource,
                              const TimeCorrection& correction,
                              internal::DecodedResourceSpans& rs,
                              IngestResult& result) const noexcept;
    /// Time correction, limits, sampling and enqueue for one span; moves it
    /// out when it is handed to the processor.
    void EnqueueSpan(internal::SpanRecord& span,
                     const internal::InstrumentationScope& scope,
                     const std::shared_ptr<const Resource>& resource,
                     const TimeCorrection& correction,
                     IngestResult& result) const noexcept;
    /// `R` in Unix nanoseconds: the request's `received_at`, else the clock.
    [[nodiscard]] std::int64_t ReceivedNs(const IngestRequest& request) const noexcept;
    /// Now, on the clock the leaf table's idle timeout runs on.
    [[nodiscard]] LeafTable::TimePoint SteadyNow() const noexcept;
    /// The leaf id: the transport's, else the first the payload declares
    /// (§4.1); empty when there is none.
    [[nodiscard]] std::string SettleLeafId(const IngestRequest& request,
                                           const Payload& payload) const;
    /// Whether every declared time mode is one the leaf's config allows (§5.1).
    [[nodiscard]] bool ModesAllowed(const Payload& payload) const noexcept;
    /// The leaf's own configured time mode, else `default_time_mode`; unset
    /// is `auto`.
    [[nodiscard]] std::optional<LeafTimeMode> EffectiveMode(
        const LeafSettings& settings) const noexcept;
    /// A leaf-table entry's Resource budget and the setting that sets it:
    /// `max_node_resource_bytes` when its effective mode is `Unix`, else
    /// `max_leaf_resource_bytes` (ICP 0036, §4.5).
    [[nodiscard]] Budget BudgetFor(const LeafSettings& settings) const noexcept;
    /// Count a payload that declares an id other than the transport's (§4.4).
    void CountIdConflict(const Payload& payload) noexcept;
    /// Count a rejected payload once, against @p reason.
    [[nodiscard]] IngestResult Reject(IngestStatus status, DropReason reason) noexcept;
    /// Whether the transport id alone refuses the payload as an unknown
    /// leaf, before the decode (§4.4).
    [[nodiscard]] bool RefusedBeforeDecode(const IngestRequest& request, LeafTable::TimePoint now);
    void RecordDrop(DropReason reason, std::uint64_t n) const noexcept;
    void RecordOutOfMemory() noexcept;

    LeafReceiverOptions m_options;
    LeafReceiverDeps m_deps;
    /// The static `leaves`, keyed by id. Immutable after construction; read
    /// without a lock.
    std::unordered_map<std::string, LeafConfig, TransparentStringHash, std::equal_to<>> m_leaves;
    LeafTable m_table;
    /// Negative settings answers under `unknown_leaf = Reject` (#343).
    UnknownLeafCache m_unknown;
    Counters m_counters;
    std::atomic<bool> m_shut_down{false};
};

}  // namespace microtel::sdk
