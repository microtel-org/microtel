# ICP 0056: leaf log requests are joined, and `max_request_bytes` caps them

**Status:** Accepted — signed off 2026-12-26, at review of #641.
**Affected interfaces / docs:**
- [ICP 0036](0036-custom-export-transport.md) ("Traces only", under `max_request_bytes`) and [ICP 0054](0054-metric-requests-join-under-max-request-bytes.md) Decision 2, which says logs are not joined
- `include/microtel/export_transport.hpp` (**public API**): the doc comment of `ExportTransportOptions::max_request_bytes`, and the thread-safety contract of `ExportTransport::Send`: log requests can come from two threads (below). No signature, type or default change
- [`configuration.md`](../configuration.md) §3.15, [`logs-design.md`](../logs-design.md) §3, [`leaf-concentrator-design.md`](../leaf-concentrator-design.md) §3.6.1 ("Leaf logs too"), [`threading-model.md`](../threading-model.md) §§2, 3.2, 4 and 5.3 (thread inventory, lock table), [`interfaces.md`](../interfaces.md) §§4.2, 4.3 and 4.9 (callers of `Encode`, codecs per Provider, callers of the auth provider), [`error-model.md`](../error-model.md) §3 (`queue_full`)
- Internal: new `OtlpLeafLogExporter` and `LeafLogRouter`, both `ILogExporter`. No internal interface changes

**Affected tracks:** the exporter, the SDK builder, the application export transport.

## Summary

A Provider with a leaf receiver exports its leaves' logs through a second log exporter, which joins a drain's batches into one `ExportLogsServiceRequest`, under `max_request_bytes` on an application `ExportTransport`. The Provider's own logs are exported exactly as before.

## Motivation

Leaf logs (#570) carry their leaf's Resource, so one 512-record processor drain can be 512 batches. The log exporter queues at most 256 batches, so it would drop half of such a drain as `queue_full`, and it sends one request per batch, all at once, which overruns the transport's request queue. Traces (#345) and metrics (ICP 0054) had the same two faults. The Provider's own logs do not: a drain is one batch per logger scope.

## Decision

1. **A batch is a leaf's when its Resource is not the Provider's own object.** A leaf's record always carries a Resource of its own ([ICP 0050](0050-leaf-metrics-logs-wire-and-ingest.md) Decision 6), and the log processor puts the Provider's on every other. `LeafLogRouter` compares addresses and picks the exporter. Without a Resource to compare with, every batch is the Provider's. The router exists only when a leaf receiver is enabled.
2. **The Provider's own logs keep `OtlpLogExporter`, unchanged**: a request per batch, sent concurrently, a queue of 256 batches, and no byte cap. In the outages below it loses the same batches as before.
3. **Leaf batches go to `OtlpLeafLogExporter`**, which joins a drain by concatenating encodings (the message has one field, `repeated ResourceLogs resource_logs = 1`, so concatenation is exact), up to `max_export_batch_size` records and, on an application transport, `max_request_bytes`. A single batch over the byte cap goes whole, with the usual rate-limited `Warn`, naming logs. Requests go one after another in queue order, so a stream's records stay in order, each with its own `export_deadline` and retries: one that fails does not drop the rest.
4. **Its queue is budgeted in records**: 256 × `max_export_batch_size`, saturated. A batch over the whole budget, possible after `SetBatchOptions` raises the batch size, is accepted when no record is queued.
5. **A batch that encoded to nothing is never joined**, since it would be missing from the request and counted as delivered. It goes alone. Over an application `ExportTransport` that is a retryable failure, and the retry encodes it again. The built-in HTTP and gRPC codecs still send it as an empty request, and it is counted as delivered, until [#635](https://github.com/microtel-org/microtel/issues/635) is fixed.

## Two exporters, and one more thread

With a leaf receiver and logs enabled, a Provider has one more exporter worker. In exchange:

- A leaf request can take a minute against a hanging collector. On a worker of their own, leaf logs never hold up the Provider's, and there is no order between the two to settle within a drain. One worker with two paths could send the Provider's batches first, but any that arrived later would wait for the leaf request in flight; and taking them out of turn would break `ForceFlush`, which counts batches in queue order.
- Neither queue can crowd out the other. The log *processor's* queue, in front of both, is still shared, as the span processor's is.
- The code for the Provider's own logs does not change at all.

**An application `ExportTransport` still sees one `Send` per signal at a time, but log requests can now come from two threads.** The contract named one exporter worker per signal. With a leaf receiver, logs have two, so an implementer that keeps per-signal state in a `thread_local` sees two copies of it; state guarded by "one call at a time" is unaffected. The header comment says so. `ExportTransportChannel` makes the two log workers take turns, first come, first served, so there a log request of the Provider's can wait for one leaf attempt. An HTTP/1.1 connection, which carries one request at a time, makes signals wait for each other as before.

**How the two combine:**
- `ForceFlush` flushes the Provider's own logs first, then the leaves', under one timeout, and returns the worse outcome. A slow leaf backlog can so make it `TimedOut` after the Provider's own logs were delivered.
- `Shutdown` does the same. The leaf exporter is always told to stop, even with no time left to wait for it, and its worker is joined at destruction ([ICP 0055](0055-exporter-shutdown-deadline.md)).
- `GetExporterHealth()` adds them up, as it adds up the three signals: both report to the Provider's one diagnostics sink.

## What it costs leaf logs

**A joined request fails as one**, and loses every batch in it, counted once per batch. During an outage one request is lost about every 8 s (five attempts, default backoff), which is up to 512 records, however many leaves they came from. Leaf batches lost of 100 queued, against a collector that refuses at once, with the default policy, no jitter, and timings scaled down 100 times:

| Outage | 512 records each | 64 records each | 1 record each |
|---|---|---|---|
| 20 s | 2 | 10 | 100 |
| 30 s | 3 | 18 | 100 |
| 100 s | 12 | 90 | 100 |

One request per batch would lose 2, 3 and 12 of 100 whatever their size, but takes 8 s a batch while the collector is down, or over an hour for 512 leaves, with the queue filling behind.

**A backlog drains at one request per round trip**, and can hold the leaf worker for long: a request takes at most about 60 s against a collector that hangs (five 10 s attempts and up to 9.75 s of backoff), or 320 s if it keeps answering with a long `Retry-After`. Callers are not held: `ForceFlush` and `Shutdown` return at their own timeouts.

## Migration

No signature changes. An `ExportTransport` on a Provider with a leaf receiver and logs on must not keep per-signal state in a `thread_local`. A Provider without a leaf receiver builds the same pipeline as before.

## Rationale & alternatives

- **Join the Provider's own batches too** (the first draft). Rejected: it lost more of an ordinary application's logs in an outage. Batches lost, one request per batch → joined:

  | Outage | 100 queued × 512 records | 100 queued × 64 | 100 queued × 1 | One batch of 10 every 5 s |
  |---|---|---|---|---|
  | 20 s | 2 → 2 | 2 → 9 | 2 → 100 | 2 → 2 of 8 |
  | 30 s | 3 → 3 | 3 → 18 | 3 → 100 | 3 → 4 of 10 |
  | 100 s | 12 → 11 | 12 → 96 | 12 → 100 | 12 → 18 of 24 |
  | 300 s | | | | 37 → 57 of 64 |

- **One deadline for the drain, as metrics have.** Rejected: once a request failed for good after the deadline, the rest of the drain was dropped unsent; a 30 s outage lost all 100 full batches, not 3. Cumulative metrics recover at the next collection; log records do not.
- **Send a joined request that failed again, batch by batch.** Rejected for the hour it can take, above.
- **Send leaf requests concurrently, as traces are.** Loses the order of a stream's records across requests, and can overrun the transport's queue when the byte cap makes many small requests.
