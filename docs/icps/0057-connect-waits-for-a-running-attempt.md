# ICP 0057: a `Connect` during another connect waits for its result

**Status:** Accepted — signed off 2026-12-26, at review of #642.
**Affected interfaces / docs:**
- [`docs/interfaces.md`](../interfaces.md) §4.1 (`ITransport::Connect` and `Close`: threading and error model) and their Doxygen in `include/microtel/internal/transport.hpp`. No signature change
- `include/microtel/provider.hpp` (**public API**): the doc comment of `Provider::Connect`. No signature change, but results change (Migration)
- [`docs/threading-model.md`](../threading-model.md) §2.3, §4 and §5.3, [`docs/error-model.md`](../error-model.md) §3 (`connect_failure`), [`docs/troubleshooting.md`](../troubleshooting.md) ("Lifecycle")
- [ICP 0017](0017-lazy-transport-connect.md) §2, which this supersedes; [ICP 0055](0055-exporter-shutdown-deadline.md), whose last-user-closes rule now covers `Provider::Connect`

**Affected tracks:** D (transport); A (`SdkProvider::Connect`); B/C (`TransportShutdown`). The codecs are unchanged.

## Summary

A `Connect` that finds another in progress waits for that attempt and returns its result, instead of failing with `already connecting`.

## Motivation

[#629](https://github.com/microtel-org/microtel/issues/629). The three exporters share one transport. When their first sends coincide, one connects and the others fail with the retryable `already connecting`. ICP 0017 §2 left them to their retry loops. `Shutdown` turns retries off first, so in a process whose first export is `Shutdown`, such as a command-line tool, the metrics and logs are lost. In normal running the same collision costs each loser a backoff of about a second and a false `connect_failure`.

## Proposed change

1. **One attempt at a time, shared.** The first caller runs the attempt on its own thread. Callers that arrive during it, including during the switch to HTTP/1.1 (ICP 0042 §2), block and get its result. A waiter starts no attempt from the same call, so a failure is not followed by a burst of connects.
2. **A waiter's bound is the longest attempt its own options allow.** Each transport states it (`ConnectBudget`): HTTP/2 is connect + TLS + connect again for SETTINGS; HTTP/1.1 is connect + TLS; the fallback is both plus its 2 s switch. Past it the waiter fails with a retryable `Cancelled`, "timed out waiting for another thread's connect". Two things are outside the bound: name resolution, which has only the resolver's own timeouts, and a wedged I/O thread during the switch. In either case a waiter can give up on an attempt that later succeeds.
3. **Already connected is success.** A caller can see `Disconnected`, then reach `Connect` just after another finished. That was `already connecting` too.
4. **From inside the attempt** (a log sink that calls `Connect`), the call fails at once with `already connecting`, which now means only this.

The implementation is `ConnectGate` (`src/transport/connect_gate.hpp`), used by all three transports. `Connect` is called by the exporter workers (`EnsureConnected` in both codecs) and by the application (`Provider::Connect`), never on the I/O thread, which the switch to HTTP/1.1 joins.

**Two older defects on the same path are fixed here.** Both predate this ICP.

- **`Provider::Connect` raced `Shutdown`.** Only exporter workers counted as users of the transport, so with idle workers `Shutdown` freed the socket and session under a running `Connect`. The call is now a user too. `Shutdown` waits for it within its deadline; past that, `Shutdown` returns `TimedOut` and the call closes the transport as it leaves. `ITransport::Close` during a running `Connect` stays unsupported, now stated in `interfaces.md`.
- **An exception inside `Connect`** (out of memory) left the transport in `Connecting`, or the fallback mid-switch, and every later `Connect` failed. Both now roll back.

**Shutdown stays bounded (ICP 0055)** whether its workers are connecting, waiting or sending. Against a hanging collector it can now return `TimedOut` where it returned `Failed` sooner, because metrics and logs are still pending rather than already lost. Metrics drain before the logs are handed over, so if the first attempt fails a second can follow inside the deadline.

**Fork.** Nothing documented changes. `SdkProvider::Connect` checks the shut-down flag, which the fork handler sets, before anything that locks or waits.

## Migration

No code changes. `Provider::Connect()` behaves differently in three cases:

- on a connected provider it returns success, not `already connecting`;
- during another connect it blocks until that ends, up to the bound above;
- once `Shutdown` has begun it is refused with "transport is closed", where it could start a connect until the transport itself was closed.

A shared attempt that fails counts one `connect_failure` for each caller, as when the losers were refused.

## Rationale & alternatives

- **The exporter retries this one error during shutdown.** Rejected: it needs a new `WireResult` field or matching text, and a polling interval, and leaves normal running as it is.
- **`Shutdown` stops aborting retries.** Rejected: a refusing collector would hold every shutdown for its whole timeout, undoing #310.
- **`Shutdown` and `ForceFlush` connect first.** Rejected: that blocks the caller past its own deadline, and connects when there is nothing to send.
- **A plain mutex.** Rejected: the wait has no deadline, and after a failure each waiter connects in turn.
- **Queue requests during a connect ([ICP 0019](0019-connect-on-the-io-thread.md)).** Still open, and much larger. If accepted, this wait goes away with the caller-thread connect.
