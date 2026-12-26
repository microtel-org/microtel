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

The log exporter joins the batches of one drain into one `ExportLogsServiceRequest`, as the metric exporter does since ICP 0054, but gives each request its own deadline and retries, so that a failed one does not drop the rest. `max_request_bytes` caps those joins on an application `ExportTransport`, and the exporter's queue is budgeted in records.

## Motivation

Leaf logs (#570) carry their leaf's Resource, so one 512-record processor drain can be 512 batches. The log exporter queued at most 256 batches, so it would drop half of such a drain as `queue_full`, and it sent one request per batch, all at once, which overruns the transport's request queue. Traces (#345) and metrics (ICP 0054) had the same two faults.

## Decision

1. **Log requests are joined.** `OtlpLogExporter` concatenates a drain's batch encodings (the message has one field, `repeated ResourceLogs resource_logs = 1`, so concatenation is exact), up to `max_export_batch_size` records and the byte cap. Requests go one after another in queue order, each resolved before the next.
2. **Each request has its own `export_deadline` and retry budget.** One that fails is counted, and the next is sent. This differs from metrics, whose requests share the drain's deadline. Only `Shutdown` ends a drain early: once it has stopped waiting, nothing more is sent.
3. **`max_request_bytes` applies to them** on an application transport, with its default of 64 KiB unchanged and the same rate-limited `Warn`, naming logs, for a single batch over it. There is no byte cap over HTTP and gRPC.
4. **The queue is budgeted in records**: 256 × `max_export_batch_size`, saturated. A batch over the whole budget, possible after `SetBatchOptions` raises the batch size, is accepted when no record is queued.
5. **A batch that encoded to nothing is never joined.** It would be missing from the request and counted as delivered. It goes alone, as before this ICP.

## What it costs

**Log requests no longer overlap.** A backlog drains at one request of up to `max_export_batch_size` records per round trip, where up to 256 batches went out at once.

**A joined request fails as one**, and loses every batch in it, counted once per batch. During an outage a request is lost about every 8 s (five attempts, default backoff). That request used to be one batch and is now up to 512 records. Measured against a collector that refuses at once, with the default policy, no jitter, and timings scaled down 100 times; batches lost, before and after:

| Outage | 100 queued batches of 512 | 100 queued batches of 64 | 100 queued batches of 1 | One batch of 10 every 5 s |
|---|---|---|---|---|
| 20 s | 2 → 2 | 2 → 9 | 2 → 100 | 2 → 2 of 8 |
| 30 s | 3 → 3 | 3 → 18 | 3 → 100 | 3 → 4 of 10 |
| 100 s | 12 → 11 | 12 → 96 | 12 → 100 | 12 → 18 of 24 |
| 300 s | | | | 37 → 57 of 64 |

A backlog of full batches does no worse than before. A backlog of small ones does: it fits in a few requests, and each failure takes many batches. The last column is an ordinary low-rate application at the default `schedule_delay`.

**A drain can hold the worker for longer than metrics' can.** With the defaults a request takes at most about 60 s against a collector that hangs (five 10 s attempts and up to 9.75 s of backoff), or 320 s if the collector keeps answering with a long `Retry-After` (an attempt, the 5-minute budget, and a last attempt). `ForceFlush` waits for the requests ahead of it, possibly a drain in flight and a full queue, 512 requests of full batches or about 8.5 hours at 60 s, and more requests where a cap keeps batches apart. The caller is not held: `ForceFlush` returns `TimedOut` at its own timeout, and `Shutdown` at its own (ICP 0055).

## Migration

None. No signature changes. A Provider with several logger scopes sends fewer, larger log requests. On an application transport a log request now holds several batches, up to the cap; `max_request_bytes = 0` leaves only the record cap.

## Rationale & alternatives

- **One deadline for the drain, as metrics have.** Rejected: once a request failed for good after the deadline, the rest of the drain was dropped unsent. With 100 full batches queued, a 30 s outage lost all 100, not 3. Cumulative metrics recover from that at the next collection; log records do not.
- **Send a joined request that failed again, batch by batch.** Not done. It would bring small-batch losses back to what they were, but a fleet's 512 one-record batches would then hold the worker for over an hour (8 s each) while the queue behind them fills.
- **Send log requests concurrently, as traces are.** This keeps the throughput, but loses the order of a stream's records across requests and can still overrun the transport's queue when the byte cap makes many small requests.
- **A group `Export` for logs, as `IBatchGroupExporter` is for traces.** Deferred, as for metrics: it is an interface change, and without it a drain is only split over a few requests, still in order.
