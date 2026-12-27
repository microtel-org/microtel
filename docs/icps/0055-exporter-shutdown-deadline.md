# ICP 0055 — Bound the exporter shutdown wait

**Status:** Accepted — signed off 2026-12-26; implemented in #625.
**Affected interfaces / docs:** [ITransport §4.1 and IExporter §4.4](../interfaces.md), [threading model §§2, 5.3 and 6.2](../threading-model.md), `include/microtel/export_transport.hpp`, [ICP 0041](0041-flush-and-shutdown-deadlines.md) (shutdown bound).
**Affected tracks:** SDK, exporters and transport.

## Summary

When an exporter worker outlasts the shutdown deadline, its destructor joins it and the last worker using the built-in transport closes it.

## Motivation

In [#588](https://github.com/microtel-org/microtel/issues/588), a 50 ms shutdown was still blocked after one second with a codec held inside `Send`. The drain wait expired on time. The unconditional join afterwards had no deadline. The same problem affects traces, metrics and logs.

## Proposed change

- In `src/exporter/otlp_exporter_base.hpp`, stop admission, interrupt retry backoff and wait for worker exit under one deadline. Join on timely exit. On expiry, run the existing timeout hook once and return `TimedOut`, preserving ICP 0041's precedence for a batch failure already observed. A repeated shutdown returns `AlreadyShutDown`. Each derived destructor joins any late worker before releasing its state.
- In `src/sdk/sdk_provider.cpp`, keep the transport stage last. Closing a socket while a worker is in lazy connect or submitting a request can race teardown. The provider requests close once. If workers remain, the last one closes the transport after its final codec call. An application transport retains its synchronous `Cancel` hook. Built-in cancellation at the deadline remains separate work in [#492](https://github.com/microtel-org/microtel/issues/492).
- Exercise both orders of transport close, a blocked codec, and a custom transport that ignores cancellation. Hold the send until the test has checked that shutdown returned.

## Migration

No signatures change. After a timeout, final counters and connection state can still change. Keep borrowed dependencies alive through exporter destruction. An application transport must return promptly from `Cancel` and eventually return from `Send`. Destroying the last provider reference still waits for unfinished workers.

## Rationale and alternatives

Detaching leaves a worker using the destroyed exporter. Joining unconditionally defeats the deadline. Deferring all closes until provider destruction would keep a socket and its I/O thread alive for as long as an application retains the provider, even after export has finished.
