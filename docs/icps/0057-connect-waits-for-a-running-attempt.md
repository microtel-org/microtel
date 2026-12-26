# ICP 0057: a `Connect` during another connect waits for its result

**Status:** Draft
**Affected interfaces / docs:**
- [`docs/interfaces.md`](../interfaces.md) §4.1 (`ITransport::Connect`, threading and error model) and its Doxygen in `include/microtel/internal/transport.hpp`. No signature change
- `include/microtel/provider.hpp` (**public API**): the doc comment of `Provider::Connect`. No signature change, but two results change (Migration)
- [`docs/threading-model.md`](../threading-model.md) §2.3 and §4, [`docs/error-model.md`](../error-model.md) §3 (`connect_failure`), [`docs/troubleshooting.md`](../troubleshooting.md) ("Lifecycle")
- [ICP 0017](0017-lazy-transport-connect.md) §2, which this supersedes

**Affected tracks:** D (transport); A (`SdkProvider::Connect`). The codecs and exporters are unchanged.

## Summary

A `Connect` that finds another in progress waits for that attempt and returns its result, instead of failing with `already connecting`.

## Motivation

[#629](https://github.com/microtel-org/microtel/issues/629). The three exporters share one transport. When their first sends coincide, one connects and the others fail with the retryable `already connecting`. ICP 0017 §2 left them to their retry loops. `Shutdown` turns retries off first (`OtlpExporterBase::Shutdown` calls `RetryEngine::Abort`), so in a process whose first export is `Shutdown`, such as a command-line tool, the metrics and logs are lost. In normal running the same collision costs each loser a backoff of about a second and a false `connect_failure`.

## Proposed change

`ITransport::Connect` becomes safe for concurrent callers:

1. **One attempt at a time, shared.** The first caller runs the attempt on its own thread. Callers that arrive during it, including during the switch to HTTP/1.1 (ICP 0042 §2), block and get its result, success or error. A waiter never starts an attempt from the same call, so a failure is not followed by a burst of connects: each exporter goes back to its own jittered backoff, or gives up if it is shutting down.
2. **A waiter's bound is its own:** `connect_timeout` plus `tls_handshake_timeout` from its own `ConnectOptions`. Past it, it fails with a retryable `Cancelled`, "timed out waiting for another thread's connect".
3. **`Close` releases waiters** at once with "transport is closed". It does not interrupt the attempt itself, as before.
4. **Already connected is success.** A caller can see `Disconnected`, then reach `Connect` just after another caller finished. That was reported as `already connecting` too, and lost data the same way.
5. **From inside the attempt** (a log sink that calls `Connect`), the call fails at once with `already connecting`, which now means only this.

The implementation is one internal class, `ConnectGate` (`src/transport/connect_gate.hpp`), used by all three transports. It replaces `FallbackTransport::m_connect_mu`.

**Who calls `Connect`:**

| Caller | Thread |
|---|---|
| `HttpWireCodec::EnsureConnected`, `GrpcWireCodec::EnsureConnected` | the exporter worker of each signal |
| `SdkProvider::Connect` | the application's |
| `FallbackTransport`, on its inner transport | whichever of the above called it |

None is the I/O thread, which must not call it: the switch to HTTP/1.1 joins that thread. `Http1Transport`'s own background reconnects run on the I/O thread but do not go through `Connect`.

**Shutdown stays bounded (ICP 0055).** `Provider::Shutdown` waits for workers up to its deadline whether they are connecting, waiting or sending. A worker still waiting then is joined by the destructor, and leaves when the attempt it waits for ends. Against a collector that hangs, `Shutdown` now returns `TimedOut` where it could return `Failed` sooner, because the metrics and logs are still pending rather than already lost. Because `Shutdown` drains the metrics before it hands over the logs, two connect attempts can run one after the other inside its deadline if the first fails.

**Fork.** Nothing documented changes. A child forked during a connect inherits an attempt that will never finish, so `SdkProvider::Connect` now checks the provider's shut-down flag, which the fork handler sets, and refuses before it reaches the transport.

## Migration

No code changes. Two results of `Provider::Connect()` change: a second call on a connected provider returns success, where it returned `already connecting`; and a call during another connect blocks until that ends, for up to the caller's connect and TLS timeouts. Custom `ITransport` test doubles need nothing.

A failed attempt still counts one `connect_failure` for each signal that needed it, as it did when the losers were refused.

## Rationale & alternatives

- **The exporter retries this one error during shutdown.** Rejected: it needs a way to tell the error from other retryable ones (a new `WireResult` field, or matching text), and then a polling interval. It would fix shutdown only, and not the second of backoff in normal running.
- **`Shutdown` stops aborting retries.** Rejected: a refusing collector would then hold every shutdown for its whole timeout, undoing #310.
- **`Provider::Shutdown` and `ForceFlush` connect first.** Rejected: it blocks the caller in the connect, past its own deadline, and opens a connection when there is nothing to send.
- **Serialise with a plain mutex.** Rejected: the wait has no deadline, `Close` cannot end it, and after a failure each waiter would connect in turn, each for a full timeout.
- **Queue requests during a connect ([ICP 0019](0019-connect-on-the-io-thread.md)).** Still open, and much larger. If it is accepted, this wait goes away with the caller-thread connect.
