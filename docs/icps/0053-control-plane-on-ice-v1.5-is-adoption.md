# ICP 0053: put the control plane on ice until deployments ask for it; v1.5 is about adoption

**Status:** Accepted — signed off 2026-11-29.
**Affected interfaces / docs:**
- `docs/roadmap.md`:
  - status table
  - §4 (a new v1.5 section; the control plane moves to an unnumbered, feedback-gated section)
  - §6, §7, §8, §9, §12
  - §11: one new decision-log row
- `docs/icps/README.md` (index row)
- GitHub milestones, once this is accepted:
  - "v1.5 — Control Plane" becomes "Control plane (deferred until deployment feedback)", keeping #296 and #297;
  - "Leaf: metrics and logs (after v1.3)" becomes "v1.5 — Adoption", taking #542, #543 and their implementation issues;
  - new issues file the shim validation work there.
- The other documents that schedule the control plane, updated in the same PR (#605):
  - `docs/control-plane-design.md` (status line, history, disposition)
  - `docs/bench-spec.md`
  - `src/common/config/README.md`
  - `docs/leaf-metrics-logs-design.md` (milestone name)

No interface or header changes.

**Affected tracks:** release planning and documentation only.

## Summary

The control plane (#296, #297) leaves the numbered roadmap until real deployments say what they need. v1.5 becomes the adoption release: leaf metrics and logs, and an otel-cpp shim validated against real applications.

## Motivation

microtel has no external production users yet. The control plane is a large and permanent commitment:
- a Unix-domain-socket server with a JSON wire;
- a fourth thread and a signal handler;
- a standalone `microtelctl` packaged as `.deb` and `.rpm`;
- a threat model and an operator guide;
- mTLS certificate rotation.

Nobody has asked for out-of-process administration. Nothing yet tells us whether operators would want:
- a local socket (`docs/control-plane-design.md`);
- file-watch reload;
- an OpAMP client that a fleet manager already speaks.

In-process tuning is already covered. The four `Provider` setters shipped in v1.1 ([ICP 0026](0026-provider-setters.md)) are `SetBatchOptions`, `SetMetricInterval`, `SetSamplerRatio` and `SetLogLevel`. An application can drive them from whatever admin surface it already has.

Two pieces of work would bring users sooner:
- **Leaf metrics and logs.** The leaf gives Cortex-M devices standard OTLP traces in about 6.5 KB of flash; nothing in opentelemetry-cpp reaches that class of device. Counters, gauges and logs on the device make that the sharpest reason to adopt microtel.
- **A shim existing users can trust.** The otel-cpp shim (`src/adapters/otelcpp/`) is experimental. It is tested end to end against the wire, but never against a real application. Migrating without code changes is the shortest path for a team that already has opentelemetry-cpp.

## Decision

1. **The control plane goes on ice.** #296 (Unix-socket server and `microtelctl`) and #297 (mTLS rotation) move to an unnumbered milestone, "Control plane (deferred until deployment feedback)". `docs/control-plane-design.md` stays as the design on file. It is not cancelled.
2. **What reopens it.** A deployment (an issue, a discussion, or a user's report) asks for administration from outside the process.
   - Before any code, a short ICP chooses the mechanism from what that deployment needs: the design's local socket, file-watch reload of `microtel.toml`, or an OpAMP client.
   - The threat model, the operator guide and `microtelctl` packaging go with whichever mechanism is chosen.
   - mTLS rotation (#297) can reopen on its own if a deployment needs it first.
3. **The supported runtime-tuning surface** is the four v1.1 `Provider` setters. The roadmap says so, and that nothing replaces them; the README's Status table already lists them.
4. **v1.5 is "Adoption"**, with two workstreams:
   1. **Leaf metrics and logs** (#542, #543), the milestone [ICP 0049](0049-leaf-metrics-logs-scope-and-build-selection.md) created:
      - finalise [`leaf-metrics-logs-design.md`](../leaf-metrics-logs-design.md) and ICPs 0049 and 0050 for sign-off;
      - then build compile-time-selectable leaf metrics and logs on both backends, `wire` and `upb`, and their concentrator ingest.

      The milestone stops being unnumbered: it is v1.5.
   2. **otel-cpp shim validation**, pulled forward from v1.6's Tier 3 beta work:
      - build open-source C++ applications and the OpenTelemetry demo's C++ service against the shim;
      - fix the API gaps they find (each a normal PR, with an ICP where a contract changes);
      - publish a drop-in migration guide, expanding [`migration-from-otel-cpp.md`](../migration-from-otel-cpp.md).
5. **When v1.5 ships.** It ships when leaf metrics and logs are done. Shim fixes found by validation ship in whichever release follows them; validation does not hold up the release.
6. **The Tier 3 beta promotion stays in v1.6**, behind §10's gates:
   - at least 10 real-world applications;
   - at least 5 external users validating the migration guide;
   - a frozen API surface.

   v1.5's validation counts toward the first gate. v1.6 and v1.7 keep their numbers and themes.
7. **Decision-log rows keep their numbers**, as ICP 0032 and ICP 0052 set. A new row records this ICP.

## Migration

- **Contributors and agents:**
  - don't start #296 or #297;
  - leaf metrics and logs, and shim validation, are the next work;
  - no document schedules the control plane for a release; it waits for a deployment.
- **Users:** nothing. Runtime tuning stays the v1.1 setters, and no released behaviour changes.

## Rationale & alternatives

- **Build the control plane as planned, in v1.5.** Rejected, for three reasons:
  - it is the largest, most security-sensitive surface on the roadmap, built for operators who don't exist yet;
  - its design picked a mechanism (a local socket) before anyone deployed microtel;
  - if deployments want OpAMP, the socket would be dead weight that still needs a threat model.
- **Cancel it.** Rejected: out-of-process administration is a real need for fleets, and the design work is done. Keeping it on file, with a written trigger, costs nothing.
- **Move it to a later number (v1.8).** Rejected: a number implies a date. The trigger is feedback, not time, which is what the unnumbered milestones already express.
- **Keep the shim work in v1.6.** Rejected: the beta gates need real applications, and finding API gaps early is what makes the gates reachable. Only the promotion waits for v1.6.
