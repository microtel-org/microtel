# ICP 0056: log requests are joined, and `max_request_bytes` caps them too

**Status:** Draft
**Affected interfaces / docs:**
- [ICP 0036](0036-custom-export-transport.md) ("Traces only", under `max_request_bytes`) and [ICP 0054](0054-metric-requests-join-under-max-request-bytes.md) Decision 2, which says logs are not joined
- `include/microtel/export_transport.hpp` (**public API**): the doc comment of `ExportTransportOptions::max_request_bytes`. No signature, type or default change
- [`configuration.md`](../configuration.md) §3.15, the `max_request_bytes` row
- [`logs-design.md`](../logs-design.md) §3 and [`leaf-concentrator-design.md`](../leaf-concentrator-design.md) §3.6.1 ("Logs too")
- Internal: `OtlpLogExporterConfig` gains `max_queued_records`, `max_records_per_request` and `max_request_bytes`; the metric and log exporters share `SendJoined`. No internal interface changes

**Affected tracks:** the exporter, the SDK builder, the application export transport.

## Summary

The log exporter joins the batches of one drain into one `ExportLogsServiceRequest`, as the metric exporter does since ICP 0054, `max_request_bytes` caps those joins on an application `ExportTransport`, and the exporter's queue is budgeted in records.

## Motivation

Leaf logs (#570) carry their leaf's Resource, so one 512-record processor drain can be 512 batches. The log exporter queued at most 256 batches, so it would drop half of such a drain as `queue_full`, and it sent one request per batch, all at once, which overruns the transport's request queue. Traces (#345) and metrics (ICP 0054) had the same two faults.

## Decision

1. **Log requests are joined.** `OtlpLogExporter` concatenates a drain's batch encodings (the message has one field, `repeated ResourceLogs resource_logs = 1`, so concatenation is exact), up to `max_export_batch_size` records and the byte cap. Requests go one after another in queue order, each resolved before the next, under one `export_deadline` that each delivered request restarts; none is sent once it has passed or `Shutdown` has stopped waiting.
2. **`max_request_bytes` applies to them** on an application transport, with its default of 64 KiB unchanged and the same rate-limited `Warn`, naming logs, for a single batch over it. There is no byte cap over HTTP and gRPC.
3. **The queue is budgeted in records**: 256 × `max_export_batch_size`, saturated, the most the 256-batch bound admitted. A batch over the whole budget, possible after `SetBatchOptions` raises the batch size, is accepted when no record is queued.
4. **A batch that encoded to nothing is never joined.** It would be missing from the request and counted as delivered. It goes alone, as before this ICP.

**What it costs.**
- A joined request is sent, retried and classified as one: a rejected one loses every batch in it, counted once per batch.
- Log requests no longer overlap. A backlog drains at one request of up to `max_export_batch_size` records per round trip, where up to 256 batches went out at once.
- **An outage longer than `export_deadline` loses more of a backlog.** When a request fails for good after the drain's deadline (10 s by default), the rest of that drain is abandoned without being sent. Until now each batch had its own retries, so a backlog could outlast the outage. A drain is whatever was queued, at most the whole queue. With 100 full batches queued against a collector that refuses at once, and the timings scaled down 100 times, an outage of 20 s lost 2 batches before and after this change, and one of 30 s lost 3 before and all 100 after. Cumulative metrics recover from that at the next collection; log records do not.

## Migration

None. No signature changes. A Provider with several logger scopes sends fewer, larger log requests. On an application transport a log request now holds several batches, up to the cap; `max_request_bytes = 0` leaves only the record cap.

## Rationale & alternatives

- **Send log requests concurrently, as traces are.** This keeps the throughput and the per-request retries, but loses the order of a stream's records across requests and can still overrun the transport's queue when the byte cap makes many small requests.
- **Give each log request its own deadline.** It would keep a backlog through a longer outage, at the cost of one deadline and retry schedule per request against a quiet collector. `Shutdown` would stay bounded, since it stops the drain by itself. Left open for sign-off; the metric rule is used here so that the two signals behave alike.
- **A group `Export` for logs, as `IBatchGroupExporter` is for traces.** Deferred, as for metrics: it is an interface change, and without it a drain is only split over a few requests, still in order.
