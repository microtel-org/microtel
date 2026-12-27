// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/attribute.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// @file
/// The concentrator's ingest API: `LeafReceiver`, obtained from
/// `Provider::GetLeafReceiver()` (ICP 0034, `docs/leaf-concentrator-design.md`
/// §3.2). Section numbers in the comments below refer to that design.
///
/// **Experimental in v1.2.** The receiver is compiled in only with
/// `MICROTEL_WITH_CONCENTRATOR=ON` (default OFF, design §6.2). The types here
/// are always declared; in a build without the option, and in any provider
/// built without `SdkBuilder::WithLeafReceiver`, `GetLeafReceiver()` returns a
/// receiver whose `Ingest` answers `IngestStatus::Disabled`.

namespace microtel
{

/// @brief The time mode a leaf payload declares (design §5), or, for `Unix`,
///        the one a sender is configured with.
enum class LeafTimeMode : std::uint8_t
{
    ConcentratorStamped = 0,
    SyncRelative = 1,
    BootRelative = 2,
    /// Configuration only, never on the wire (ICP 0036, design §5.6): the
    /// sender is a full node whose clock already holds Unix time. A payload
    /// with no `microtel.leaf.*` key is accepted only from a sender whose
    /// effective mode is `Unix`, with its timestamps used unchanged. Such a
    /// sender may still declare `ConcentratorStamped`, and nothing else. Its
    /// leaf-table entry gets `max_node_resource_bytes` as its Resource budget.
    Unix = 3,
};

/// @brief The signal of one payload handed to `LeafReceiver::Ingest`
///        (ICP 0050 Decision 5). The value is the payload's
///        `microtel.leaf.signal` on the wire; trace payloads carry no such key.
enum class LeafSignal : std::uint8_t
{
    Traces = 0,   ///< an OTLP ExportTraceServiceRequest
    Metrics = 1,  ///< an OTLP ExportMetricsServiceRequest
    Logs = 2,     ///< an OTLP ExportLogsServiceRequest
};

/// @brief One leaf payload handed to the receiver.
struct IngestRequest
{
    /// Transport-derived identity of the sender (§4.1). May be empty, in
    /// which case the payload's `leaf_id_attribute` value is used. Whichever
    /// id is used is also exported as that attribute (§4.4).
    std::string_view leaf_id;
    /// The OTLP request bytes, of the type `signal` names. Borrowed for the
    /// call only.
    std::span<const std::byte> payload;
    /// When the application received the payload. Unset means "now" (read
    /// from the Provider's clock at the start of the call).
    std::optional<std::chrono::system_clock::time_point> received_at;
    /// What `payload` is. It, the payload's `microtel.leaf.signal` and the
    /// request type the payload decodes as must all agree, or the payload is
    /// `IngestStatus::Malformed` (ICP 0050 Decision 5). A signal the Provider
    /// has no pipeline for is `IngestStatus::Disabled`.
    LeafSignal signal = LeafSignal::Traces;
};

/// @brief What `LeafReceiver::Ingest` did with one payload (§3.3).
enum class IngestStatus : std::uint8_t
{
    Accepted = 0,  ///< every span, point or record entered the pipeline
    /// decoded and valid, but some of its spans, points or records were
    /// dropped: by the pipeline, or, for a leaf's metrics or logs, the whole
    /// payload as a duplicate, late or stale one (`docs/leaf-metrics-logs-design.md` §4.3)
    PartiallyAccepted = 1,
    Malformed = 2,    ///< not decodable, or failed validation (§3.4)
    TooLarge = 3,     ///< over a size limit (§3.7)
    UnknownLeaf = 4,  ///< leaf not configured and unknown_leaf = reject
    ShutDown = 5,     ///< Provider shut down
    /// concentrator not enabled or not compiled in, or no pipeline for the
    /// payload's signal
    Disabled = 6,
    OutOfMemory = 7,  ///< allocation failed while processing (§3.3)
};

/// @brief The result of one `Ingest` call. A small value; reporting a failure
///        never allocates.
///
/// Only the counts of the payload's own signal move. For an accepted trace
/// payload the three span counts add up to the number of spans it decoded to;
/// for an accepted metrics payload the two point counts add up to the number
/// of data points it decoded to, and for an accepted logs payload the two
/// record counts to its log records. For a rejected payload every count is zero.
struct IngestResult
{
    IngestStatus status = IngestStatus::Disabled;
    std::uint32_t spans_accepted = 0;  ///< entered the span processor
    std::uint32_t spans_sampled_out = 0;
    std::uint32_t spans_dropped = 0;  ///< dropped by limits or the processor
    /// entered the metrics pipeline: exported by the next collection, or
    /// superseded before it by a newer payload of the same leaf and boot
    std::uint32_t metric_points_accepted = 0;
    /// dropped: `Summary` points and histogram points with no `sum` from a
    /// full node, every point of a duplicate or late leaf payload, or points
    /// the metrics pipeline had no room for
    std::uint32_t metric_points_dropped = 0;
    std::uint32_t log_records_accepted = 0;  ///< entered the log processor
    /// dropped: a full node's records whose body `LogRecord` cannot hold,
    /// every record of a duplicate or stale leaf payload, or records the log
    /// processor refused
    std::uint32_t log_records_dropped = 0;
};

/// @brief Counters that describe the receiver, not the export pipeline.
///
/// Drops of whole payloads are also counted on the Provider's
/// `HealthSnapshot::drop_counters` (`leaf_payload_malformed`,
/// `leaf_payload_too_large`, `leaf_unknown`), so they show in
/// `GetExporterHealth()` whether or not the caller reads `IngestResult`. A
/// payload that arrives after `Shutdown` is counted only here, in
/// `payloads_post_shutdown` (ICP 0035).
struct LeafReceiverStats
{
    /// Every signal: the sum of the three per-signal counts below.
    std::uint64_t payloads_accepted = 0;
    std::uint64_t payloads_rejected = 0;
    std::uint64_t leaves_tracked = 0;  ///< current size of the leaf table
    std::uint64_t leaves_evicted = 0;
    std::uint64_t leaf_reported_drops = 0;          ///< sum of microtel.leaf.dropped_* (§1.7)
    std::uint64_t time_fallbacks = 0;               ///< sync-relative payloads re-anchored (§5.3)
    std::uint64_t payloads_out_of_memory = 0;       ///< §3.3
    std::uint64_t resource_attributes_dropped = 0;  ///< over the entry's Resource budget (§4.5)
    std::uint64_t leaf_id_conflicts = 0;            ///< payload declared a different id (§4.4)
    std::uint64_t payloads_post_shutdown = 0;       ///< Ingest after Shutdown; not decoded
    std::uint64_t trace_payloads_accepted = 0;
    /// Metrics payloads whose points were offered to the metrics pipeline. A
    /// duplicate, late or stale one is counted below instead.
    std::uint64_t metric_payloads_accepted = 0;
    /// Logs payloads whose records were handed to the log processor, ones that
    /// only report dropped records included.
    std::uint64_t log_payloads_accepted = 0;
    /// Sequence numbers a leaf skipped: payloads lost on the link
    /// (`docs/leaf-metrics-logs-design.md` §4.3, as for the counts below).
    /// **It can go down:** a logs payload that arrives late, but within the
    /// reorder window, is accepted and no longer lost. Do not subtract two
    /// snapshots as unsigned values.
    std::uint64_t payloads_lost = 0;
    /// Payloads whose sequence number was already accepted.
    std::uint64_t payloads_duplicate = 0;
    /// Metrics payloads older than one already accepted, logs payloads more
    /// than 64 sequence numbers older, and metrics and logs payloads of a
    /// leaf's previous boot that arrived after it rebooted.
    std::uint64_t payloads_stale = 0;
    /// Leaf reboots seen: boot epochs after a leaf's first.
    std::uint64_t leaf_restarts = 0;
    /// Cached per-boot metrics start times lost to leaf-table eviction; the
    /// leaf's next metrics payload starts a new one.
    std::uint64_t metric_starts_remapped = 0;
    /// Log bodies the leaves cut to their `max_body_bytes`: the sum of
    /// `microtel.leaf.truncated_bodies` over accepted payloads. Their records
    /// are delivered, so they are not in `leaf_reported_drops`.
    std::uint64_t leaf_truncated_bodies = 0;
};

/// @brief What the receiver does with a leaf that has no configuration (§4.4).
enum class UnknownLeafPolicy : std::uint8_t
{
    /// Process it with the fleet defaults, its own Resource and its id.
    Accept = 0,
    /// Reject its payloads as `IngestStatus::UnknownLeaf`, counted `leaf_unknown`.
    Reject = 1,
};

/// @brief Configuration for one leaf (§4.3).
struct LeafConfig
{
    /// Unset: the receiver's `default_time_mode`. Set: the payload's declared
    /// mode must be this one or `ConcentratorStamped` (§5.1). `Unix` also
    /// admits a payload that declares no mode at all (ICP 0036).
    std::optional<LeafTimeMode> time_mode;
    /// Merged above the leaf's own Resource and below its id (§4.4).
    std::vector<KeyValue> resource;
};

/// @brief Looks up the configuration of a leaf the receiver has not seen yet
///        (§4.3): for fleets whose per-device table lives in a database or an
///        inventory service rather than in `LeafReceiverOptions::leaves`.
///
/// Called the first time a leaf id is seen, and again after the leaf's entry
/// is evicted from the leaf table (§4.5). It runs on the `Ingest` caller's
/// thread with no microtel lock held, so it may block, but every `Ingest` for
/// a new leaf waits for it. Two threads that race on a new leaf may both call
/// it; the first answer is kept.
///
/// `std::nullopt` means "not configured", which `unknown_leaf` then governs.
/// Under `UnknownLeafPolicy::Reject` that answer is not kept in the leaf
/// table, so refused leaves never evict accepted ones; it is remembered
/// apart for up to 60 s (at most 256 ids), and the leaf is asked about again
/// after that, so a leaf configured later is accepted.
/// An answer sits above the leaf's static entry in `leaves`, per key. A
/// `microtel.leaf.*` key or the `leaf_id_attribute` key in the answer's
/// Resource is ignored, and keys that would take the configured Resource over
/// its budget (`max_leaf_resource_bytes`, or `max_node_resource_bytes` when
/// the leaf's effective time mode is `Unix`) are dropped and counted in
/// `LeafReceiverStats::resource_attributes_dropped`. A resolver that throws is
/// treated as having answered `std::nullopt`.
///
/// @threadsafety Must be safe to call concurrently from several threads.
using LeafConfigResolver = std::function<std::optional<LeafConfig>(std::string_view leaf_id)>;

/// @brief Options for `SdkBuilder::WithLeafReceiver` (§4.3), and the
///        `[concentrator]` TOML table and `MICROTEL_CONCENTRATOR_*` variables
///        that set the same fields (§4.2, `docs/configuration.md` §3.14).
///
/// Every limit is validated by `SdkBuilder::Build()`; a value it rejects fails
/// the build with `ConfigError::Kind::InvalidValue`.
struct LeafReceiverOptions
{
    bool enabled = true;  ///< WithLeafReceiver implies enabled
    /// Payloads larger than this are rejected before decode (§3.7).
    std::uint32_t max_payload_bytes = 64U * 1024U;
    /// Payloads decoding to more spans than this are rejected (§3.7).
    std::uint32_t max_spans_per_payload = 512;
    /// Metrics payloads decoding to more data points than this, across every
    /// metric, or holding more ResourceMetrics, are rejected as `TooLarge`
    /// (ICP 0050 Decision 7).
    std::uint32_t max_metric_points_per_payload = 512;
    /// Bound on the leaf metric points held between two collections, across
    /// every leaf (ICP 0050 Decision 7). A payload that does not fit is
    /// dropped whole, counted `queue_full` in points.
    std::uint32_t max_queued_leaf_metric_points = 8192;
    /// Logs payloads decoding to more records than this, or holding more
    /// ResourceLogs, are rejected as `TooLarge` (ICP 0050 Decision 7).
    std::uint32_t max_log_records_per_payload = 512;
    /// Bound on the leaf table; the least recently seen entry is evicted (§4.5).
    std::uint32_t max_leaves = 1024;
    /// Bound on one leaf's resolved Resource, keys plus values (§4.5), for
    /// every leaf-table entry whose effective time mode is not `Unix`.
    std::uint32_t max_leaf_resource_bytes = 2U * 1024U;
    /// A leaf not seen for longer than this loses its table entry, checked
    /// when an entry is inserted (§4.5). Must be positive.
    std::chrono::seconds leaf_idle_timeout{3600};
    UnknownLeafPolicy unknown_leaf = UnknownLeafPolicy::Accept;
    /// The Resource key the leaf id is exported as, and the payload key the id
    /// is read from when `IngestRequest::leaf_id` is empty. `""` disables both
    /// (§4.1).
    std::string leaf_id_attribute = "device.id";
    std::optional<LeafTimeMode> default_time_mode;  ///< unset: auto
    /// A sync-relative payload whose last clock sync is older than this is
    /// corrected as concentrator-stamped instead (§5.3). Must be positive.
    std::chrono::seconds max_sync_age{3600};
    /// A sync-relative payload whose encode time is further than this from the
    /// receive time is corrected as concentrator-stamped instead (§5.3). Must
    /// be positive.
    std::chrono::seconds max_clock_skew{300};
    /// How long a boot-relative sample counts towards the leaf's anchor
    /// (§5.4). Must be positive.
    std::chrono::seconds boot_anchor_window{600};
    /// Fills gaps in every leaf's Resource; the lowest layer (§4.4).
    std::vector<KeyValue> leaf_defaults_resource;
    /// Per-leaf configuration, keyed by leaf id. A leaf listed here is
    /// "configured" for the purposes of `unknown_leaf`.
    std::vector<std::pair<std::string, LeafConfig>> leaves;
    /// Optional; consulted for every leaf the table does not hold (§4.3).
    LeafConfigResolver resolver;
    /// Bound on the resolved Resource of a leaf-table entry whose effective
    /// time mode is `LeafTimeMode::Unix`, a full node, in place of
    /// `max_leaf_resource_bytes` (ICP 0036, §4.5).
    std::uint32_t max_node_resource_bytes = 16U * 1024U;
};

/// @brief Receives OTLP payloads from leaves and feeds their spans, and their
///        metric points and log records, when the Provider has a pipeline for
///        that signal, into the Provider's pipelines (§3; `docs/leaf-metrics-logs-design.md` §4).
///
/// Obtained from `Provider::GetLeafReceiver()`. microtel opens no socket: the
/// application owns the transport and hands each payload to `Ingest`.
class LeafReceiver
{
public:
    LeafReceiver() noexcept = default;
    virtual ~LeafReceiver() noexcept = default;

    LeafReceiver(const LeafReceiver&) = delete;
    LeafReceiver& operator=(const LeafReceiver&) = delete;
    LeafReceiver(LeafReceiver&&) = delete;
    LeafReceiver& operator=(LeafReceiver&&) = delete;

    /// @brief Decode, validate and enqueue one leaf payload.
    ///
    /// Runs on the caller's thread and never blocks (§3.5). A payload that
    /// fails a size limit, decoding or validation is rejected whole (§3.4).
    /// An allocation failure is reported as `IngestStatus::OutOfMemory`, never
    /// thrown (§3.3).
    ///
    /// @threadsafety Thread-safe; may be called concurrently from any thread.
    [[nodiscard]] virtual IngestResult Ingest(const IngestRequest& request) noexcept = 0;

    /// @brief A snapshot of the receiver's counters.
    /// @threadsafety Thread-safe.
    [[nodiscard]] virtual LeafReceiverStats Stats() const noexcept = 0;
};

}  // namespace microtel
