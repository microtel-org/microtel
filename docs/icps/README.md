# Interface Change Proposals (ICPs)

An ICP is a short markdown document that records a breaking change to an
interface locked in M0, or a material change to an architecture document that
contributors and AI agents treat as a standing rule.

Keep them light (spec §13.2): a few paragraphs that give people a heads-up.
They are not meant to become multi-week reviews.

## Index

The index is append-only (see File naming). Nothing is removed, including
superseded proposals, because the rationale is what the record is for and an
accepted ICP is a decision that still applies. Several are referenced directly
from `CLAUDE.md`, `CMakeLists.txt`, `ci/header_check.cpp` and the headers.

| ICP | Subject | Status | Implemented by |
|---|---|---|---|
| [0001](0001-m0-deliverables-clarification.md) | M0 deliverables clarification | Accepted | — |
| [0002](0002-vendor-tl-expected.md) | Vendor `tl::expected` for `microtel::Expected` | Accepted | — |
| [0003](0003-m0-deferred-decisions.md) | M0 deferred decisions | Accepted | — |
| [0004](0004-vendor-tomlplusplus.md) | Vendor toml++ | Accepted | — |
| [0005](0005-in-repo-benchmarks.md) | In-repo benchmarks | Accepted | — |
| [0006](0006-bench-drop-counter-naming.md) | Bench drop-counter naming | Accepted | — |
| [0007](0007-wire-codec-send-all.md) | `IWireCodec::SendAll` | Accepted | — |
| [0008](0008-metric-drop-reasons.md) | Metric `DropReason` values | Accepted | #75 |
| [0009](0009-transport-concurrent-send.md) | `ITransport::Send` safe for concurrent callers | Accepted (retroactively) | M12; docs + test in #156 |
| [0010](0010-milestone-renumber-views.md) | Milestone renumber (Views → M13) | Accepted | — |
| [0011](0011-log-attribute-limit-drop-reason.md) | `LogAttributeLimit` drop reason | Accepted | — |
| [0012](0012-provider-get-logger.md) | `Provider::GetLogger` | Accepted | — |
| [0013](0013-rescope-defer-python-bindings.md) | Defer Python bindings to M18 | Accepted | #107 |
| [0014](0014-otelcpp-shim-and-rule-13.md) | otel-cpp shim, source-only, rule 13 | Accepted | #107 |
| [0015](0015-unrepresentable-attribute-policy.md) | Unrepresentable attribute values | Accepted | #110 |
| [0016](0016-adapter-drop-accounting.md) | Adapter drop accounting (shim-local) | Accepted | #127 |
| [0017](0017-lazy-transport-connect.md) | Lazy transport connect | Accepted | #129 |
| [0018](0018-reconnect-after-drop.md) | Reconnect after a mid-connection drop | Accepted | #151, #153 |
| [0019](0019-connect-on-the-io-thread.md) | Perform `Connect` on the I/O thread | Draft | — |
| [0020](0020-install-and-package-config.md) | `install()` rules and the exported target set | Accepted | — (M9/M10) |
| [0021](0021-threading-model-reconciliation.md) | Reconcile `threading-model.md`; make LOCKED checkable | Accepted | #231 |
| [0022](0022-tls-peer-verification.md) | Enforce TLS server-certificate verification | Accepted | #164 |
| [0023](0023-span-processor-scope.md) | `ISpanProcessor::OnEnd` carries the `InstrumentationScope` | Accepted | #175 |
| [0024](0024-v1.1-rescope.md) | v1.1 rescope — hot reload without a socket | Accepted | — |
| [0025](0025-propagation-core.md) | Propagation core — baggage, `TraceState` storage, `StartAsCurrentSpan` | Accepted | — (v1.1 packets 2.3a–c) |
| [0026](0026-provider-setters.md) | The four hot-reload `Provider` setters | Accepted | — (v1.1 packets 2.2, 2.4) |
| [0027](0027-multi-profile-threading.md) | Multi-profile — named `Provider`s at full independence | Accepted | — (v1.1 packet 3.1) |
| [0028](0028-sugar-surface.md) | The sugar layer's public surface — `microtel::sugar` | Accepted | — (v1.1 sugar packet) |
| [0029](0029-auth-caller-count-correction.md) | Auth-provider caller-count correction (§4.9 LOCKED sentence) | Accepted | — (docs only) |
| [0030](0030-compile-time-feature-selection.md) | Compile-time feature selection — `MICROTEL_WITH_*` | Draft | — |
| [0031](0031-leaf-concentrator-in-v1.3.md) | Move leaf / concentrator, with upb and nanopb leaf backends, into v1.3 (experimental) | Accepted | — (docs follow-up) |
| [0032](0032-release-reorder-v1.1.1.md) | v1.1.1 patch release; v1.2 Logs + Leaf, v1.3 Metrics, v1.4 Control Plane, later themes +1 | Accepted | — (docs follow-up) |
| [0033](0033-shim-attribute-value-length-limit.md) | otel-cpp shim `ShimOptions::attribute_value_length_limit`; omit oversized byte-span attributes | Accepted | #336 |
| [0034](0034-leaf-receiver-api.md) | `Provider::GetLeafReceiver`, the `LeafReceiver` API, and three leaf `DropReason`s | Accepted | — (v1.2 leaf receiver packet) |
| [0035](0035-leaf-post-shutdown-counter.md) | Leaf payloads after `Shutdown` counted in `LeafReceiverStats::payloads_post_shutdown`, not `post_shutdown` | Accepted | #354 |
| [0036](0036-custom-export-transport.md) | `SdkBuilder::WithExportTransport` for full-SDK nodes; `LeafTimeMode::Unix` for undeclared concentrator payloads | Accepted | #357, #358 |
| [0037](0037-retire-the-v1-spec.md) | Retire `microtel-spec.md`: move the tiers, ABI policy and performance targets to live docs, rewrite references outside the ICPs, delete it (archived at `v1.2.1`) | Accepted | #404, #405, #406, #407 |
| [0038](0038-reject-reserved-request-headers.md) | `Build()` rejects static request headers that HTTP/2 forbids (pseudo-headers, connection-specific, `host`) or that microtel sets for the resolved protocol (#408) | Accepted | #410 |
| [0039](0039-metric-start-timestamps.md) | Metric data-point `time` and `start_time`: one collection time per collect, delta windows chained, cumulative series start at first measurement (observable: the prior collection), gauges time only (#448). Amended: observable sums under delta, first observation, forgotten series, resets (#450) | Accepted | #449, #453 |
| [0040](0040-contract-docs-match-the-code.md) | Contract docs match the code: `IWireCodec::SendAll` and one codec per signal, one `IExporter` per Provider, RAII names (`Release()`, `UniqueFd`) and the missing wrappers, upb containment names the leaf, ICP 0020 graph amended, CLAUDE.md rule 9 points at `memory-model.md` §4.2. Amendment: `IOtlpEncoder` is called concurrently, one worker per signal | Accepted | #481, #485 |
| [0041](0041-flush-and-shutdown-deadlines.md) | Flush and shutdown: an exporter's `ForceFlush` waits for the batches queued before the call, not an empty queue; Provider `ForceFlush`/`Shutdown` share one deadline, run every stage and return the worst status; `Shutdown` cancels the in-flight send at the deadline (#484, #486). Amendment: a flush's range starts where the last completed flush's range ended; the HTTP/2 shutdown cancel moves to v1.3 (#492) | Accepted | — |
| [0042](0042-http1-fallback-for-otlp-http.md) | HTTP/1.1 fallback for OTLP/HTTP (v1.2.6): automatic on the plaintext HTTP/1.1-preface signal or a TLS ALPN `http/1.1`/empty answer, remembered per transport; `Http1Transport` with serial requests on one keep-alive connection; hand-written response parser with a fuzz target; gRPC never falls back; at most one I/O thread at a time; CR/LF/NUL header validation in the codecs' `BuildHeaders` (#166, roadmap §12 q6). Amended: the auth-token claim corrected (#412 already checks it); stale-connection retry, once, counted | Accepted | #503 (v1.2.6) |
| [0043](0043-exemplar-capture-off-in-v1.3.md) | Exemplar capture off in v1.3: `SdkProvider` passes a null span source to `SdkMeter`; an internal test-only `SdkProviderArgs` hook keeps the capture path tested; no public option until export (#454); `trace_based` deferred, not removed; exemplars outside the v1.3 compatibility promise | Accepted | #544 (v1.3) |
| [0044](0044-claude-md-ci-sync.md) | clang-format 18.1.3 pin and `ubuntu-24.04` runners recorded (retroactive for #539); CLAUDE.md edits that only sync it with what CI already enforces need a PR note, not an ICP | Draft | #539 |
| [0045](0045-temporality-selectors.md) | Temporality per instrument kind: `IMetricProducer::Collect` takes a `CollectRequest` holding a `TemporalitySelector` (kind → temporality) with built-in `Cumulative`, `Delta` and `LowMemory` presets per the OTLP exporter spec; each stream resolves its own, so #299 adds an override without changing `Collect`; no public API change | Accepted | #455 (v1.3) |
| [0046](0046-async-callback-deadline.md) | Per-collection deadline for async callbacks: the export interval, capped by the caller's remaining time on `ForceFlush`/`Shutdown`/`Collect` (ICP 0041); the first async callback always runs, a late one keeps its measurements, the rest are skipped, counted as `MetricCallbackTimeout` and rate-limit logged; skipped series keep their state (no ICP 0039 forgetting); a first callback that always overruns starves the rest (counted; rotation deferred); `CollectRequest` gains `callback_deadline` (ICP 0045); amended: rate-limited logging falls back to power-of-two logging until the shared limiter is built | Accepted | #237 (v1.3) |
| [0047](0047-histogram-drops-negative-values.md) | Histogram and ExponentialHistogram instruments drop negative values (behaviour change; today they reach `sum`), counted as the new `DropReason::NegativeHistogramValue = 27` (`kDropReasonCount` 28) and rate-limit logged; observable, counter and gauge instruments unchanged; the View case is #554; amended: same rate-limited logging fallback | Accepted | #458 (v1.3) |
| [0048](0048-meter-identity-includes-schema-url.md) | A meter's identity includes its schema URL: `GetMeter` caches by `(name, version, schema_url)` and the producer groups scopes by the same triple, so each URL gets its own meter and `ScopeMetrics` (OTel API "distinct" meters); replaces the M12 "does not affect caching" contract; scope attributes out of scope | Accepted | #456 (v1.3) |
| [0049](0049-leaf-metrics-logs-scope-and-build-selection.md) | Leaf metrics before leaf logs (reverses `leaf-concentrator-design.md` §1.3), in an unnumbered milestone after v1.3; every leaf signal and metric kind selected by plain C defines (`MICROTEL_LEAF_TRACES`/`_METRICS`/`_LOGS`, one per kind), a disabled one has no API and is not linked, no selection is a compile error, trace-only unchanged | Accepted | #542, #543; #610 |
| [0050](0050-leaf-metrics-logs-wire-and-ingest.md) | Leaf metrics cumulative since boot; the concentrator owns the start time, reconstructed from encode time minus attach time and cached per leaf boot (reverses design §6.4); `microtel.leaf.seq` with a 64-payload reorder window that tells late payloads from reboots, and a previous-boot slot so a delayed payload is stale, not a reboot back; wire version 2 with `microtel.leaf.signal`; `LeafReceiver::Ingest` takes metrics and logs (lifts ICP 0036 Decision 3), forwarded as received: logs through an internal `ILogRecordProcessor` overload carrying the leaf Resource (empty on the SDK path), metrics through a composite producer and a per-leaf snapshot queue; per-signal limits and stats, no new `DropReason` | Accepted | #542, #543; #610 |
| [0051](0051-leaf-wire-encoder-backend.md) | A third leaf encoder backend, `MICROTEL_LEAF_ENCODER=wire`: hand-written C11 that writes the trace request straight to protobuf, no descriptors or runtime, byte-identical to nanopb and upb (three-way diff and fuzz); M0+ targets below 7,500 B flash and 512 B stack; nanopb verified against through phase 2.7, then `wire` becomes the default and nanopb is retired (phase 2.8) before leaf metrics and logs (#565) | Accepted | phases 2.7, 2.8 |
| [0052](0052-v1.4-is-the-refactor-release.md) | The refactor and performance round ships as v1.4.0 (nanopb removed and `wire` the leaf default need a minor); the control plane, conformance push and performance themes move to v1.5, v1.6 and v1.7, with the GitHub milestones renamed to match; amends ICP 0049 Decision 2; the BSP ring buffer (#530) shipped in v1.4; other documents follow up | Accepted | #602 (roadmap); docs follow-up |
| [0053](0053-control-plane-on-ice-v1.5-is-adoption.md) | The control plane (#296 socket + `microtelctl`, #297 mTLS rotation) leaves the numbered roadmap until a deployment asks for out-of-process administration; an ICP then picks the mechanism (local socket, file-watch reload or OpAMP); the four v1.1 `Provider` setters stay the runtime-tuning surface; v1.5 becomes "Adoption": leaf metrics and logs (#542, #543) and otel-cpp shim validation pulled forward from v1.6, with the beta promotion still in v1.6; milestones renamed to match | Accepted | #605 |
| [0054](0054-metric-requests-join-under-max-request-bytes.md) | The metric exporter joins a drain's batches into one request, up to 512 points, sent in queue order under one restartable deadline; on an application `ExportTransport`, `max_request_bytes` caps those joins as it caps trace joins (logs unchanged) | Accepted | #568 (PR 4b) |
| [0055](0055-exporter-shutdown-deadline.md) | Exporter shutdown waits for worker exit up to the deadline. A late worker is joined at destruction and the last worker closes the built-in transport (#588) | Accepted | #588 (#625) |
| [0056](0056-leaf-log-requests-join.md) | A Provider with a leaf receiver exports leaf logs (batches whose Resource is not the Provider's own) through a second exporter and worker, which joins a drain into requests of up to `max_export_batch_size` records and, on an application `ExportTransport`, `max_request_bytes`; the Provider's own logs are exported as before | Accepted | #641 |
| [0057](0057-connect-waits-for-a-running-attempt.md) | A `Connect` that finds another in progress waits for its result, up to the longest its own timeouts allow, instead of failing with `already connecting`; already connected is success; `Shutdown` no longer closes the transport under a `Provider::Connect`; supersedes ICP 0017 §2 (#629) | Accepted | #642 |
| [0058](0058-unsampled-parents-and-contexts.md) | `MakeParentBasedSampler` drops a span whose parent is not sampled (OpenTelemetry's default; per-case samplers not offered); an unsampled span carries a real context from a fixed static pool of 65,536 slots, still without allocating, and falls back to the old empty one when the pool is full; amends ICP 0003 §3.2 and the LOCKED `memory-model.md` §8.1 implementation text | Draft | #643, #644 |

[ICP 0024](0024-v1.1-rescope.md) reserved number 0027 for an amendment to
`docs/control-plane-design.md` §9 (the fourth thread role). That amendment is
still unwritten and will now come with the v1.2 socket. 0027 went instead to
the other `docs/threading-model.md` amendment v1.1 needed, for multi-profile.

"Implemented by" is filled in only where a commit explicitly applies the ICP.
A dash means commit messages don't say which change implemented it; it does
not mean the ICP is unimplemented. Several early ones were applied as part of
the milestone that prompted them. Grepping for an ICP number turns up passing
mentions as often as implementations, so the column is left sparse instead of
guessed.

### ICP 0009: a cautionary example

0009 proposed relaxing `ITransport::Send` from "single-caller" to "safe for
concurrent callers" so the M12 metrics pipeline could share one transport.
The relaxation shipped but the ICP did not. Since M12, `SdkBuilder::Build`
has built three codecs over one transport, each driven by its own exporter
worker, while `interfaces.md` §4.1 went on stating, as a LOCKED claim, that concurrent
`Send` was a contract violation. The TSAN test 0009 specified was never
written.

Nothing ever raced, and the implementation was safe for exactly the reasons
0009 gave. But for four milestones the contract said the opposite of what the
code did, and there was no evidence for the safety claim until #156.

It stays here because it shows what issue #134 is about. Documents drift; the
real problem was that nothing checked the document against the code.

## LOCKED claims cite code (ICP 0021)

> **A LOCKED claim that cannot cite code is a claim about intent, and must be
> marked as such.**

Every LOCKED marker carries one of two annotations:

```
(LOCKED — cites `src/sdk/sdk_provider.cpp:Shutdown`)    a claim about code
(LOCKED — cites `src/a.cpp:Foo`, `src/b.hpp:m_bar`)     several, comma-separated
(LOCKED — intent)                                       a claim about intent
```

A citation names a function or member, never a line number. Line numbers go
stale: one added in #149 was already wrong by #144.

[`ci/scripts/citation-check.py`](../../ci/scripts/citation-check.py) (CI job
`citation-check`, a required status check) enforces it in two passes:

- Resolution, over every document under `docs/`: a cited file must exist and
  a cited symbol must appear in it. A stale citation fails the build wherever it
  is written.
- Coverage, only over documents with a `**Citation policy:** complete` line in
  their header: every LOCKED marker there must be annotated with either `cites`
  or `intent`. Documents opt in one at a time because the issue #134 audit of
  all ~90 markers is still open, and the pass that reconciles a document is the
  one that flips it to `complete`.
  [`docs/threading-model.md`](../threading-model.md) was the first.

The check is weak on purpose. It proves a symbol exists, not that the sentence
around it is true. That is still worth having, because it catches a failure
you can't spot by reading: `ShutdownState`, which three normative documents
called the shutdown "single source of truth", did not exist in any commit for
four milestones. Run it locally with `ci/scripts/citation-check.py`, and add
`--self-test` to watch it fail on purpose.

LOCKED has never meant "verified". It means that changing the claim requires
an ICP. Every marker in the repository was written in the M0 commit, before
there was any code to check it against, and ICP 0021 is the cleanup that
followed.

## When an ICP is required

After M0 closes, an ICP is required for:

- Breaking changes to any interface in `include/microtel/internal/*.hpp` or to the public API in `include/microtel/`.
- Changes to a contract documented in `docs/interfaces.md`.
- Changes to architectural commitments in `docs/architecture.md`, `docs/threading-model.md`, `docs/memory-model.md`, or `docs/error-model.md`.
- Changes to durable agent / contributor instructions in `CLAUDE.md`.
- Changes to the deliverable set or scope of a milestone in `microtel-spec.md` §13 or §14.

## When an ICP is *not* required

- Adding a new interface (no existing contract to break).
- Bug fixes that don't alter observable behavior.
- Documentation polish that doesn't change a normative claim.
- Test additions, formatting, comment-only changes.
- New methods on an interface that's still being drafted (M0 in progress).
- Edits to `CLAUDE.md` that only bring it in line with what CI already enforces: a tool version, a check's name, a script's invocation. The PR description must say so and link the CI change. A CLAUDE.md edit that adds, removes or relaxes a rule still needs an ICP ([ICP 0044](0044-claude-md-ci-sync.md)).

## Pre-M0-close ICPs

Before M0 closed, ICPs were encouraged but optional. They were used for changes that reshaped the M0 deliverable set or amended CLAUDE.md, the spec or repository-layout.md in ways later contributors would need to find. ICP 0001 is one.

## File naming

`NNNN-short-slug.md`, four digits, zero-padded and increasing. The directory is append-only: a superseded ICP stays, and a new ICP records the supersession.

## Process

1. PR an ICP into `docs/icps/`.
2. Reviewer sign-off (single reviewer for now).
3. Merge the ICP before the implementing PR, so the implementing PR can reference it by number.
4. The implementing PR makes the substantive changes.

## Required sections

Every ICP includes:

- **Status:** Draft | Accepted | Implemented | Superseded.
- **Affected interfaces / docs:** explicit file list.
- **Affected tracks:** which of Tracks A–F (spec §13.1) consume what's changing — or "none / docs only".
- **Summary:** one sentence.
- **Motivation:** why now.
- **Proposed change:** what changes, with file paths.
- **Migration:** what contributors / agents need to do differently.
- **Rationale & alternatives:** what other shapes were considered.
