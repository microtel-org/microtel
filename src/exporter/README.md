# `src/exporter/`

## What lives here

The protocol-agnostic export pipelines, one per signal. Each exporter owns a
worker thread and a bounded batch queue. `Export` enqueues a batch and returns
at once; the worker drains the queue, encodes each batch, hands the bytes to
the wire codec, and accounts for what failed.

This is the layer between the SDK, which knows nothing about the OTLP wire, and
the wire codecs, which know nothing about OpenTelemetry semantics.

| File | Class | Signal |
|---|---|---|
| [`otlp_exporter.hpp`](otlp_exporter.hpp) | `OtlpExporter` | traces |
| [`otlp_metric_exporter.hpp`](otlp_metric_exporter.hpp) | `OtlpMetricExporter` | metrics |
| [`otlp_log_exporter.hpp`](otlp_log_exporter.hpp) | `OtlpLogExporter` | logs |
| [`otlp_leaf_log_exporter.hpp`](otlp_leaf_log_exporter.hpp) | `OtlpLeafLogExporter` | leaf logs |
| [`leaf_log_router.hpp`](leaf_log_router.hpp) | `LeafLogRouter` | logs, with a leaf receiver |
| [`otlp_exporter_base.hpp`](otlp_exporter_base.hpp) | `OtlpExporterBase` | all three |
| [`joined_requests.hpp`](joined_requests.hpp) | `SendJoined` | metrics, leaf logs |
| [`flush_tracker.hpp`](flush_tracker.hpp) | `FlushTracker` | all three |
| [`retry_policy.hpp`](retry_policy.hpp) | `RetryPolicyConfig`, `ComputeBackoff` | all three |
| [`retry_engine.hpp`](retry_engine.hpp) | `RetryEngine` | all three |

The exporters share one pipeline, `OtlpExporterBase`, a CRTP base that
owns the queue, its lock and its two condition variables (one wakes the
worker, one wakes `ForceFlush` and `Shutdown`), the `FlushTracker`, the
`RetryEngine`, the shutdown flag and the worker thread, and implements
`Export`, `ForceFlush`, `Shutdown`, the worker loop and its drain, and the
drop and drain-failure accounting. Each exporter supplies only what is its
signal's: what a drained batch turns into on the wire (`ProcessBatches`;
`FanOutAndProcess` for traces), its queue budget in items
(`max_queued_spans`, `max_queued_points`, `max_queued_records`), and, for
traces only, the queue-depth gauge. The base's class comment lists
the hooks, and the two rules a derived exporter keeps: `StartWorker()` last in
its constructor, `ShutdownAndJoinWorker()` first in its destructor.

Every exporter retries through one `RetryEngine`. It applies a retry
budget, exponential backoff with jitter and a per-export deadline
(`docs/sequences/retry-after-failure.md`), and records each batch's
final-outcome counter. `Shutdown` wakes a backoff sleep and ends the retry
loop (`docs/sequences/shutdown-drain.md`). The trace and log exporters make
attempt 0 themselves as a `SendAll` fan-out, then hand each result to the
engine; the metric and leaf log exporters send one request at a time (`SendJoined`).

## Owner

Track A — Trace SDK.

## What it implements

- `internal::IExporter`, `internal::IMetricExporter` and
  `internal::ILogExporter` (declared in
  [`include/microtel/internal/`](../../include/microtel/internal/)
  `exporter.hpp`, `metric_exporter.hpp` and `log_exporter.hpp`).
- Retry orchestration for every signal, with defaults from the OTLP spec: 5 attempts,
  1 s initial backoff, 32 s ceiling, 1.5× multiplier, ±20 % jitter, a 5-minute
  budget.
- Multi-Resource requests for traces
  ([`leaf-concentrator-design.md`](../../docs/leaf-concentrator-design.md)
  §3.6.1): the batches the worker drains together go out as one request, up
  to `max_spans_per_request` spans, joined by `wire::ConcatenateTraceRequests`.
  With an application `ExportTransport` a join also stops at
  `max_request_bytes` encoded bytes (ICP 0036): each batch is encoded once,
  the drain is grouped on those sizes, and the grouping is fixed, so a retry
  re-encodes the same group byte for byte. A request is sent, retried and classified once, and its outcome counted once
  per batch in it. `OtlpExporter` also implements
  `internal::IBatchGroupExporter`, so the span processor can hand over a whole
  drain under one lock. The trace queue is bounded in spans
  (`max_queued_spans`) as well as in batches, because a drain from many
  leaves is many small batches (issue #345).
- The same joining for metrics: `OtlpMetricExporter` joins a drain with
  `wire::ConcatenateMetricsRequests`, up to `max_points_per_request` points
  and `max_request_bytes` bytes (an application `ExportTransport`'s cap,
  ICP 0054). Its requests go one after another in queue
  order, each resolved before the next, under one deadline for the drain
  that each delivered request restarts, and none after `Shutdown` stopped
  waiting (`ShutdownTimedOut`). Its queue
  counts points.
- And for leaf logs, through the same `SendJoined`: `OtlpLeafLogExporter` joins
  a drain with `wire::ConcatenateLogsRequests`, up to
  `max_records_per_request` records and `max_request_bytes` bytes (ICP 0056).
  Each request has its own deadline and retries (`deadline_per_request`), so
  one that fails does not cost the rest of the drain. Its queue counts records.
  A batch whose encoding came back empty is not joined
  (`isolate_empty_encodings`), so it cannot be counted as delivered with a
  request it is missing from. The metric exporter does not set that flag yet.
- `LeafLogRouter`, the `ILogExporter` of a Provider with a leaf receiver: the
  Provider's own batches, told by the address of their Resource, go to
  `OtlpLogExporter`, unjoined, and the leaves' to `OtlpLeafLogExporter`.
- `Shutdown` waits for worker exit under one deadline (#588). On timeout it
  runs `on_shutdown_timeout` once, outside the lock. For an application
  `ExportTransport` this calls `Cancel` (ICP 0036 Decision 2). The derived
  destructor joins a late worker while its codec and diagnostics are alive.
- [`TransportShutdown`](transport_shutdown.hpp) coordinates the
  built-in exporters, `Provider::Connect` and their provider. Normally the
  provider closes the transport. If a worker or a `Connect` call is still using
  it at the shutdown deadline, the last to leave closes it, so teardown cannot
  race a connect or a submission.
- Drop accounting at the export boundary: `retryable_failure_recovered`,
  `retry_budget_exhausted`, `non_retryable_failure`,
  `partial_success_rejection`, and `queue_full` / `post_shutdown` when a batch
  cannot be queued (`error-model.md` §3). `force_flush_timeout` and
  `shutdown_timeout` are recorded one level up, by `SdkProvider` in
  [`src/sdk/`](../sdk/).

## Dependencies and test doubles

- `IOtlpEncoder`, `IMetricEncoder`, `ILogEncoder` (Track F; one `OtlpEncoder`
  implements all three). Mocks: `mock_otlp_encoder.hpp`,
  `mock_metric_encoder.hpp`, `mock_log_encoder.hpp` in
  [`tests/mocks/`](../../tests/mocks/).
- `IWireCodec` (Tracks B/C). Mock `mock_wire_codec.hpp` in
  [`tests/mocks/`](../../tests/mocks/); fake `fake_wire_codec.hpp` in
  [`tests/fakes/`](../../tests/fakes/) where a test needs scripted results.
- `ISteadyClock` (optional; `fake_steady_clock.hpp`) and `IDiagnosticsSink`
  (`fake_diagnostics_sink.hpp`), both in [`tests/fakes/`](../../tests/fakes/).

## Tests

- `tests/unit/exporter/otlp_exporter_test.cpp`: the retry, partial-success and
  non-retryable rows of the `error-model.md` §7 matrix, against
  `MockWireCodec` and `FakeWireCodec`, including the partial-success
  "never retried" rule (LOCKED — `error-model.md` §6).
- `tests/unit/exporter/retry_policy_test.cpp`: backoff and jitter arithmetic.
- `tests/unit/exporter/retry_engine_test.cpp`: the retry schedule, including
  the backoff before the first retry (issue #311).
- `tests/unit/exporter/otlp_metric_exporter_test.cpp` and
  `otlp_log_exporter_test.cpp`: the metric and log pipelines, including the
  same retry rows (recovered, exhausted, non-retryable, `retry_after`, partial
  success, Shutdown during a backoff).
- `tests/unit/exporter/otlp_leaf_log_exporter_test.cpp` and
  `leaf_log_router_test.cpp`: joining, the record budget and outages for leaf
  logs, and what goes to which exporter.
- `tests/integration/sdk/retry_budget_test.cpp`,
  `auth_failure_export_test.cpp` and `exporter_health_test.cpp`: the exporter
  wired into a real SDK pipeline.

## Style notes

- **The exporter does not reinterpret the codec's classification.**
  `WireResult.retryable` and `retry_after` are respected as returned;
  protocol-specific details (`Retry-After` vs `RetryInfo`) stay inside
  the codec (LOCKED — `interfaces.md` §4.3).
- **The exporter never retries a partial-success response.** This is the least
  intuitive rule here, and it has its own sequence diagram in
  `docs/sequences/partial-success.md`.
- **Per-encode arena** (LOCKED — `memory-model.md` §3.1): on retry, the
  exporter calls `IOtlpEncoder::Encode` again rather than reusing the
  failed `EncodedPayload`. The encoder produces fresh bytes each time.
- `OtlpExporterBase::DrainQueue` releases its queue lock before calling the
  exporter's `ProcessBatches`, so the worker never holds two non-leaf locks
  (`docs/threading-model.md` §4 rule 2).
