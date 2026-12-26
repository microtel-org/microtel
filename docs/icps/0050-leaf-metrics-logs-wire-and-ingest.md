# ICP 0050: Leaf metrics and logs — wire contract and concentrator ingest

**Status:** Accepted — signed off 2026-11-29 (Draft 2026-11-27). Milestone "v1.5 — Adoption" ([ICP 0053](0053-control-plane-on-ice-v1.5-is-adoption.md)); issues #542, #543. Builds on [ICP 0049](0049-leaf-metrics-logs-scope-and-build-selection.md).
**Revised 2026-11-29**, after a review against v1.4.0:
- Decision 2 now has the concentrator own every start time.
- Decision 3 tells reordering apart from reboots, and a delayed previous-boot payload from a reboot back.
- Decision 6 names the internal changes leaf logs and metrics need: an `ILogRecordProcessor` overload and a composite metric producer.
- Decision 7 gains the new counters.

**Clarified 2026-12-26** (#569; approved by the user on 2026-12-26): Decision 3 says that `seq` counts only encodes that produce a payload, and that a logs encode with nothing to report produces none.
**Amended 2026-12-26** (#570; approved by the user on 2026-12-26): Decision 7 gains `LeafReceiverStats::leaf_truncated_bodies`.
**Clarified 2026-12-26** (#570, at review; no change of behaviour): Decision 3's "never a reboot" within the window is about the sequence rule. The uptime rule is checked first.

The design, [`leaf-metrics-logs-design.md`](../leaf-metrics-logs-design.md) §4, has the detail.

**Affected interfaces / docs:**
- `docs/leaf-concentrator-design.md`:
  - §6.4 (**reversed**: leaf metrics are cumulative since boot, not delta)
  - §3.8 (new reserved attributes)
  - §3.4 (validation per signal)
- [ICP 0036](0036-custom-export-transport.md) Decision 3 (**lifted**: metrics and logs payloads may be passed to `LeafReceiver::Ingest`)
- `include/microtel/leaf_receiver.hpp` (**public API**, [ICP 0034](0034-leaf-receiver-api.md)): `IngestRequest::signal`; per-signal counts in `IngestResult` and `LeafReceiverStats`
- `include/microtel/internal/log_record_processor.hpp` (**internal**, not public API, ICP 0020 Decision 2): a three-argument `OnEmit` overload carrying a Resource, with a default that forwards to the existing one
- `src/sdk/batch_log_record_processor.*`: a per-record Resource, empty on the SDK path
- A new `CompositeMetricProducer` (additive, implements `IMetricProducer`), given to `PeriodicExportingMetricReader` when a `LeafReceiver` is configured
- New internal decoder interfaces for metrics and logs under `include/microtel/internal/` (additive)
- The leaf's internal backend contract (`leaf/src/leaf_internal.h`): per-signal batch types and entry points; the trace batch is unchanged
- `docs/configuration.md` §3.14 (new `[concentrator]` limits); `docs/error-model.md` §3 (units of the existing `leaf_payload_*` reasons)

**Affected tracks:** the leaf (C), the SDK's concentrator and log processor (A), the wire decoder (F).

## Summary

Leaf metrics are sent cumulative since boot, with a start time the concentrator fixes once per leaf boot. Metrics and logs payloads carry a sequence number, so the concentrator can count lost payloads and tell a reordered payload from a reboot. `LeafReceiver::Ingest` takes metrics and logs payloads and forwards them as received, logs under each leaf's own Resource.

## Motivation

- **§6.4 required delta leaf metrics**, so that the concentrator would hold no per-series state. Over an unreliable link (UDP, BLE) a lost delta payload loses its increments for good, and nothing notices: the counter under-reports from then on (#542 question 9). The two §6.4 objections to cumulative can both be met without per-series state at the concentrator, as the design shows.
- **ICP 0036 Decision 3 forbade metrics and logs payloads**, because the concentrator could not ingest them. This ICP is what lets it.
- **Two pieces of the SDK can't carry leaf data as they stand:**
  - the log processor attaches the Provider's one Resource to every batch;
  - the periodic reader takes exactly one metric producer.

## Decision

1. **Cumulative since boot, not delta.** Every leaf Sum point (counter, up-down counter) and Histogram point is `AGGREGATION_TEMPORALITY_CUMULATIVE`, counted from the leaf's metrics attach. A lost payload is made up by the next one. §6.4 is reversed.
2. **The concentrator owns the start time, cached per leaf boot.**
   - **What the leaf sends:** `start_time_unix_nano` = its attach time `A` and `time_unix_nano` = the encode time `E`, on its own clock. It keeps no Unix start.
   - **What the concentrator computes,** from the first accepted metrics payload of each boot, using `Δ = E − A` (which does not depend on the leaf's clock offset):
     - **sync-relative:** `encode_time − Δ`;
     - **boot-relative, or concentrator-stamped with a clock:** `arrival − Δ`;
     - **concentrator-stamped with no clock:** the first payload's arrival.
   - **It caches the result** in the leaf-table entry (§4.5) until the next reboot, so the start does not jitter with link latency, and a backend sees one series, not a new one per payload.
   - **Robustness:** reconstructing the start from `Δ` survives a lost first payload and a concentrator restart, except with no clock. That case is a documented limitation: a lost first payload or a restart moves the start, and a backend may read that as a reset.
   - **No per-series state:** the cache is per leaf, bounded by `max_leaves`.
3. **Sequence numbers: loss, reordering and reboots.** `microtel.leaf.seq` counts successful encodes that produce a payload, per signal since boot, from 1. A logs encode with no record and no dropped record to report succeeds, produces no payload and does not advance `seq`: the header-only payload would be rejected, and the next one would then count a payload that was never lost. The concentrator keeps the highest accepted `seq` per (leaf, signal), with a reorder window of `W = 64` payloads.
   - **A reboot** is decided when any of these hold:
     - a non-zero `microtel.leaf.boot_id` that differs from both the current one and the one it replaced. When the leaf sends one, it is the only trigger.
     - Without a `boot_id`: a second, non-duplicate `seq = 1` in the same boot.
     - Without a `boot_id`: a `seq` more than `W` below the highest.
     - Without a `boot_id`: an uptime more than 60 s below the highest seen.
   - **Within the window:** `seq ≤ highest` is a duplicate or a late payload, never a reboot. *(Clarified 2026-12-26: never by its `seq` alone. The triggers above are checked first, so without a `boot_id` a payload whose uptime is more than 60 s below the highest is a reboot inside the window too, as is a second, non-duplicate `seq = 1`.)*
     - Late metrics payloads are dropped, because their cumulative values are older.
     - Late logs payloads are accepted once, tracked in a `uint64_t` bitmask per (leaf, logs): fixed O(1) state.
     - Neither re-anchors anything.
   - **A delayed payload from the previous boot is stale.** The concentrator keeps one `prev_boot_id` slot per leaf. A payload of any signal carrying `prev_boot_id` is not a reboot back: metrics and logs are dropped as `payloads_stale`, and traces are forwarded. Without the slot, one delayed datagram would flip the leaf between boots and re-anchor its start twice.
   - **Gaps** count `payloads_lost`.
   - **A reboot is per leaf, not per signal.** It resets every signal's sequence state and the cached start, and a trace payload carrying a new `boot_id` counts too.
   - **Trace payloads do not carry `seq`**, so trace bytes are unchanged.
4. **Wire contract version 2 for the new payloads.**
   - **What changes:** metrics and logs payloads carry `microtel.leaf.proto = 2` and `microtel.leaf.signal` (1 = metrics, 2 = logs), and `boot_id` whenever it is non-zero.
   - **Traces are untouched:** trace payloads keep version 1 and their bytes.
   - **Older concentrators:** a v1.3 or v1.4 concentrator rejects a version-2 payload as `Malformed`, which is the intended behaviour.
   - **Reserved keys:** the concentrator strips every `microtel.leaf.*` key, known or not, from the leaf's Resource before export, as it already does for traces.
5. **`Ingest` takes every signal.**
   - **The new field:** `IngestRequest` gains `LeafSignal signal = LeafSignal::Traces`, so existing callers are unchanged.
   - **Envelope check:** `signal`, the payload's `microtel.leaf.signal` and the decoded request type must all agree, or the payload is `Malformed`.
   - **ICP 0036 Decision 3's prohibition is lifted.**
6. **Forward as received.** The concentrator applies the leaf's Resource (§4.4) and time correction (§5) to each point or record and forwards it; it never re-aggregates.
   - **Logs** enter the `BatchLogRecordProcessor` queue through a new internal overload, `ILogRecordProcessor::OnEmit(LogRecord&&, const InstrumentationScope&, std::shared_ptr<const Resource>)`.
     - Its default implementation forwards to the existing two-argument `OnEmit`, and only `LeafReceiver` calls it.
     - SDK logging keeps calling the two-argument `OnEmit`. That leaves the queued record's Resource empty, so the caller's hot path performs no `shared_ptr` refcount operation; the worker substitutes the Provider's Resource when it groups by `(Resource, scope)`.
     - The PR that makes this change is gated on `hot-loop-logs` showing no regression.
   - **Metrics** enter a bounded leaf metrics queue, which a `CompositeMetricProducer` adds to the SDK producer's output on each collection.
     - A leaf's payloads are coalesced into **one snapshot per (leaf, boot)**. That is lossless, because each cumulative payload carries every series of the boot. The previous boot's last snapshot is kept until drained.
     - A full node's payloads (ICP 0036) are kept **FIFO**, because they may be delta.
     - Every collection drains the queue: the periodic tick, the collections that `ForceFlush` and `Shutdown` run. Nothing enters after `Shutdown` begins.
     - Leaf points keep their cumulative temporality whatever the Provider's `TemporalityPreference`.
7. **Limits and counts.**
   - **New `[concentrator]` limits:**
     - `max_metric_points_per_payload` (512);
     - `max_log_records_per_payload` (512);
     - `max_queued_leaf_metric_points` (8192), across all snapshots and FIFO entries. A payload that does not fit is dropped whole.
   - **Reused reasons:** payload-level failures reuse `leaf_payload_malformed`, `_too_large` and `leaf_unknown` (unit: payloads, any signal). A full leaf metrics queue counts `queue_full` (unit: points). No new `DropReason`.
   - **`IngestResult` gains** per-signal accepted and dropped counts.
   - **`LeafReceiverStats` gains** `payloads_lost`, `payloads_duplicate`, `payloads_stale`, `leaf_restarts`, `metric_starts_remapped`, `leaf_truncated_bodies` and per-signal `payloads_accepted`.
     - `leaf_truncated_bodies` was added on 2026-12-26 (#570, approved by the user): the sum of `microtel.leaf.truncated_bodies` over accepted logs payloads. Decision 7 had given that key no counter, and `leaf_reported_drops` counts what was dropped, while a record with a truncated body is delivered.

## Migration

- **Trace-only leaves and concentrators:** nothing changes on the wire or in the API.
- **Applications that bridge metrics or logs from an `ExportTransport` (ICP 0036) to a concentrator:** set `IngestRequest::signal`. A full node's payloads have no `microtel.leaf.*` keys and are accepted from a sender configured `unix`, as traces are.
- **Custom `ILogRecordProcessor` implementations:** none need changing. The new overload has a default, and an internal processor that ignores it exports leaf records under the Provider's Resource.
- **Backends:** leaf counters and histograms arrive cumulative, with a start time that changes only when the leaf reboots, or, for a leaf without a clock, when the concentrator restarts.

## Rationale & alternatives

- **Delta plus a sequence number (§6.4 as it stands).** Rejected in favour of 1–3.
  - **What it lacks:** loss becomes visible but is never repaired, and up-down counters arrive as non-monotonic deltas, which many backends handle badly.
  - **What it offers:** the leaf can free a series after each encode. That matters only for high-cardinality leaves, and the leaf's series table is sized at build time for fixed, low-cardinality fleet metrics.
  - The sequence number is kept anyway, because logs cannot heal and loss should be visible.
- **Cumulative on the leaf, converted to delta at the concentrator.** Rejected: it needs the previous value of every series, which §4.5 exists to prevent.
- **The leaf freezes a Unix start after its first sync** (the first draft). Rejected:
  - two owners of the start, the leaf in one mode and the concentrator in the others, made the pre-sync case ambiguous;
  - it cost the leaf 8 bytes of state.

  Reconstructing from `Δ` at the concentrator covers every mode with one rule.
- **Treat any `seq` regression as a reboot** (the first draft). Rejected: one reordered datagram would re-anchor the start, and a backend would see a false counter reset.
- **Recompute the start time on every payload.** Rejected: the §6.4 objection, a new series per payload in two of the three time modes.
- **Add a Resource to the public `LogRecord`.** Rejected: it would change public API for a concentrator-internal need. The internal overload carries it instead.
- **A second metric reader for leaf points.** Rejected: two readers mean two export cadences and two `ForceFlush` paths. A composite producer keeps one.
- **A one-byte signal prefix instead of `microtel.leaf.signal`.** Rejected: the leaf does not frame, and the payload stays plain OTLP.
- **A sequence number on trace payloads too.** Deferred: it would change trace bytes, which ICP 0049 keeps fixed. It can be added later behind version 2.
