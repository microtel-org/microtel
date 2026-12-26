# ICP 0054: metric requests are joined, and `max_request_bytes` caps them as it caps trace requests

**Status:** Accepted — signed off 2026-12-08, at review of #568 PR 4b.
**Affected interfaces / docs:**
- [ICP 0036](0036-custom-export-transport.md), its "Traces only" bullet under `max_request_bytes`: the metric exporter now joins a drain's batches (#568, PR 4b), so the cap applies to it too; logs still do not join
- `include/microtel/export_transport.hpp` (**public API**): the doc comment of `ExportTransportOptions::max_request_bytes`. No signature, type or default change
- `docs/configuration.md` §3.15, the `max_request_bytes` row
- [`leaf-concentrator-design.md`](../leaf-concentrator-design.md) §3.6.1 ("Metrics too")
- [`metrics-design.md`](../metrics-design.md) §5
- Internal: `OtlpMetricExporterConfig` gains `max_points_per_request`, `max_request_bytes` and `max_queued_points`; `ExportTransportCodec`'s oversized-request `Warn` names its signal

**Affected tracks:** the exporter, the SDK builder, the application export transport.

## Summary

The metric exporter joins the batches of one drain into one `ExportMetricsServiceRequest`, as the trace exporter does, and on an application `ExportTransport` the joins stop at `ExportTransportOptions::max_request_bytes`, as trace joins do.

## Motivation

A concentrator's metric collection is one batch per leaf ([`leaf-metrics-logs-design.md`](../leaf-metrics-logs-design.md) §4.2). Sent as one request each, all at once, a few hundred leaves overran the transport's request queue (`transport_busy`, each retry a backoff: 200 leaves did not flush in 30 s), and requests of one stream arrived out of order, so a full node's delta `4` reached the collector before its `3`. Joining fixes both. But a joined request is bigger than the batches it joins, and a full node that sends its metrics over a size-limited link (UDP, ICP 0036) needs the bound it already has for traces.

## Decision

1. **Metric requests are joined.** `OtlpMetricExporter` concatenates a drain's batch encodings (`ConcatenateMetricsRequests`; the message has one field, `repeated ResourceMetrics resource_metrics = 1`, so concatenation is exact), up to `max_points_per_request` points (512) and the byte cap. A drain that needs several requests sends them one after another in queue order, each resolved before the next, so a stream's points stay in order; they share one `export_deadline`, restarted by each request delivered, and none is sent once it has passed or `Shutdown` has stopped waiting, so shutdown stays bounded.
2. **`max_request_bytes` applies to them** on an application transport, with its default of 64 KiB unchanged. The metrics codec logs the same rate-limited `Warn` for a single batch over the cap, naming the signal. Over the built-in HTTP and gRPC transports there is no byte cap, as for traces. Logs are not joined and are unaffected. *([ICP 0056](0056-log-requests-join-under-max-request-bytes.md), a draft, changes that.)*

**What it costs.** A joined request is sent, retried and classified as one: a rejected one loses every batch in it, counted once per batch, as for traces. A Provider with several meter scopes now sends one metrics request per drain instead of one per scope.

## Migration

None. No signature changes. A full node whose metric batches fit under its cap sends fewer requests; one whose single batch exceeds it gets a `Warn`, and its request is sent whole as before.

## Rationale & alternatives

- **A separate metrics byte cap.** Rejected: the cap exists for the link and the concentrator's `max_payload_bytes`, which do not depend on the signal, and a second knob would let the two disagree.
- **Concurrent requests, a bounded number at a time** (the first version of PR 4b). Rejected: it kept the transport's queue from overflowing but not the order of a stream's points, nor the count of requests per collection.
- **A group `Export` for metrics, as `IBatchGroupExporter` is for traces.** Deferred: it is an interface change, and without it a collection may be split across the exporter worker's drains, each joined, still in order.
