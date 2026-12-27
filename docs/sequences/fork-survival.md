# Sequence: Fork Survival

**Status:** M0 deliverable. Normative timeline for `fork()` in a process running microtel.
**See also:** `threading-model.md` §7.

---

## Participants

- **Parent forking thread** — calls `fork()`.
- **Other parent threads** — exporter worker, I/O thread; not present in the child.
- **Child process** — only the forking thread survives.
- **`pthread_atfork` handler** — registered once while the library loads, before any `Build()` (issue #271; see `threading-model.md` §7).
- **`SdkProvider::m_shut_down`** — atomic shutdown flag, one per `Provider`, copied by `fork()` into the child.

---

## Happy path

```
PARENT
  Forking thread       Worker thread       I/O thread
       |                     |                  |
       | (active span work)  |                  |
       |                     |                  |
       | fork()              |                  |
       |--> child process    |                  |
       |                     |                  |
       | (nothing of microtel's runs in the parent: there is no
       |  prepare and no parent handler; all three threads go on)

CHILD
  Forking thread (the only thread) -- the child handler runs here
       |
       | child handler:
       |   for each registry slot (kMaxProfiles of them):
       |     load the Provider; if live, mark it shut down
       |     store nullptr back, so the child can re-Build that name
       |   advance the fork generation, so the first id reseeds
       |   close every span and log queue, giving each a new mutex
       |   (no lock, no allocation)
       |
       | (application code in child resumes)
       |
       | entry points that read the flag answer as after Shutdown
       |
       | option A: child re-initialises microtel
       |   SdkBuilder().With...().Build()
       |   -> new Provider, new threads, new sockets
       |
       | option B: child does not re-init
       |   -> nothing is exported (see below)
       |
       | option C: child execve()
       |   -> microtel state irrelevant after exec replaces the image
```

---

## Annotations

1. **`fork()` produces a child with only one thread alive: the forking thread.** All other threads (exporter worker, I/O thread) are missing in the child. Any locks they were holding remain "held" in the child's memory but with no thread to release them. Any half-written socket buffers are inherited but not safe to use — the parent and child would interfere with each other's TCP state.
2. **There is no prepare and no parent handler.** Earlier versions of this page had the prepare handler record a diagnostic; there is nothing async-signal-safe to record it to (`threading-model.md` §7).
3. **The child handler sets the shutdown flag of every live `Provider`.** No attempt is made to "fix up" the orphaned threads, sockets, or nghttp2 sessions. The handler also advances the fork generation, which makes the child's first trace or span id reseed the id generator instead of repeating the parent's sequence (issue #655).

   "Every" became true in v1.1. Until then the handler could reach exactly one provider, through a single `g_live_provider` slot that a second provider's construction overwrote, so a fork with two live providers left the first unmarked; [ICP 0027](../icps/0027-multi-profile-threading.md) replaced it with the fixed array of atomic slots the handler now walks. The handler also **empties** each slot, so `microtel::GetProvider(name)` answers `nullptr` in the child and option A below can re-build under the parent's own profile names instead of colliding with stale entries.
   The handler also closes the queue of every batch processor, including one that a tracer or logger keeps alive after its `Provider` has gone (issue #666). A thread that does not exist in the child may hold the queue's mutex, so the handler does not lock it: it constructs a new one in its place.
4. **The child must re-initialise microtel explicitly** if it wants to send telemetry. Calling `SdkBuilder().Build()` from the child constructs a fresh `Provider` with fresh threads, fresh sockets, and a fresh nghttp2 session. The parent's I/O state is **not shared.** (LOCKED.)
5. **No automatic re-initialisation in v1.** The application is responsible for the policy. Some applications fork-and-exec (no microtel needed in the brief gap); others fork to spawn workers (each worker re-inits). v1 does not pick a default.

---

## What about API calls after fork without re-init?

The inherited `Provider` exports nothing. The child may let go of it at any time, and of anything obtained from it: see [below](#letting-go-of-the-inherited-provider). What each call does:

- `GetLogger` returns a no-op, `Connect` returns an error, and `ForceFlush` returns `Status::AlreadyShutDown`.
- `GetMeter` returns a meter that nothing collects from.
- `microtel::GetProvider(name)` returns `nullptr`.
- `GetTracer`, and a tracer obtained before the fork, do not read the flag. `StartSpan` works as before the fork, with ids of the child's own. `Span::End` drops the span and counts it as `PostShutdown`, and so does `Emit` on a logger obtained before the fork with its record.
- `Shutdown` returns `Status::AlreadyShutDown` at once, whatever its timeout.
- `GetExporterHealth` returns the counters as they were at the fork, plus what the child dropped since.
- `LeafReceiver::Ingest` returns `IngestStatus::ShutDown`.

The application sees no errors from `Tracer` and `Span`; only the drop counter tells.

### What can block

**Assume that a call on an inherited object can block for ever, unless it is listed here as safe.** Such a call may take a lock that another thread of the parent held at the fork, and nothing in the child will release it.

- **Safe:** `Shutdown`, `ForceFlush`, `Connect`, `GetLogger`, `GetTracer`, `StartSpan`, `Span::End`, `Emit`, `Ingest`, the `Provider`'s setters, and letting go of any of them (next section).
- **Not safe:** the metrics side (`GetMeter`, creating an instrument, recording on one), `GetExporterHealth` and `LeafReceiver::Stats`. Through the shim, also what takes opentelemetry-cpp's own lock: getting or setting its global providers, `UnregisterGlobally` included.
- An application's sampler, log sink and callbacks run in the child as they would in the parent, with the application's own locks.

Except for `Shutdown` and letting go, these are safe because the fork handler has marked the `Provider` and closed its queues. That does not happen if the handler did not run: it could not be installed; the child was made by a raw `clone()` or `_Fork()`; or the fork was made by a static initialiser that ran before microtel's, which with static linking the application's usually do. `Span::End` and `Emit` are not safe either on a queue beyond the 64 that the handler can hold. A `Provider` has two; queues that were already inherited give up their place when room is short.

### Letting go of the inherited `Provider`

The child may destroy the inherited `Provider`, replace it with one of its own, or exit normally with it in a static, such as opentelemetry-cpp's global providers after the shim's `RegisterGlobally`. None of these waits for a thread of the parent, whatever it was doing at the fork; only calling the shim's `UnregisterGlobally` can, as above. Up to v1.4 they hung (issue #666), and the child had to keep the `Provider` and leave with `_exit`.

**The child does not destroy the inherited pipeline: it abandons it.** The last reference runs no destructor in a process that only inherited it. The threads do not exist, so they can be neither joined nor waited for, and what they were changing at the fork (a queue, an nghttp2 or OpenSSL session) may be half changed. `src/sdk/fork_aware.hpp` gives the details. So, until the child exits or execs:

- the `Provider`'s memory stays allocated: queues with their records, metric series, buffers and TLS state. It stays reachable, so a leak checker does not report it. What only a missing thread's stack pointed to, such as a batch it was sending, is lost, as in any fork of a process with threads, and may be reported;
- the child's copies of the sockets stay open, unused. The parent's connection is not touched, but if the parent closes it, the collector may see that only once the child has gone as well;
- what the application handed to the builder (a sampler, an `ExportTransport`, an auth or metric callback and what it captured) is not destroyed in the child. An object that must release something there has to be reachable by other means.

This is once per inherited `Provider`. One that the child builds itself is destroyed normally.

---

## Variant — `vfork()` or `posix_spawn()`

`vfork()` semantics permit only `_exit` or `execve` in the child before the parent resumes. microtel's atfork handlers do not run during `vfork()` (handlers are only invoked for `fork()`). The child must `_exit`/`execve` immediately and microtel state in the child is irrelevant.

`posix_spawn()` is implemented in terms of `vfork()`+`execve()` on Linux; same handling.

If the application's `posix_spawn`/`vfork` flow ever does work between the spawn and the exec (some libcs do), that work must not call into microtel. Applications using `vfork` are expected to know this; no microtel mitigation is added in v1.

---

## Variant — daemonisation (double fork)

The `daemonize` pattern (fork → setsid → fork → exec or run main) ends with a fresh process. Each fork triggers the atfork handlers; by the second fork, the intermediate process's `Provider`s are already marked shut down, so the daemon exports nothing of the parent's. The daemon must call `SdkBuilder::Build()` itself.

Common gotcha: applications that initialise microtel **before** daemonising will end up with a shut-down `Provider` in the daemon. Applications should daemonise first, then build microtel.

---

## Edge cases captured by tests

- A child builds a new `Provider` within a time limit, also under the parent's profile names.
- Every live `Provider` is marked in the child, and the parent's stays usable.
- The handler is installed once, before any `Build()`.
- Destroying the inherited `Provider`, replacing it, exiting normally with it in a static, and releasing a tracer, span, logger, meter, instrument or leaf receiver last, all finish promptly; `Shutdown` returns `AlreadyShutDown` at once. Each with the parent idle after an export and in the middle of one, over HTTP, gRPC and an application `ExportTransport`.
- The same while other threads of the parent record, shut the `Provider` down or destroy it, in a grandchild, and through the opentelemetry-cpp shim's global providers.
- A `Provider` the child builds exports and joins its threads, and the parent's connection still exports after a child has let go of its copy.
- Trace and span ids are unique across the parent, its children and their children, for a fork from any thread.

These are in `tests/unit/sdk/` (`fork_safety_test.cpp`, `fork_aware_test.cpp`, `fork_ids_test.cpp`), `tests/integration/sdk/fork_destroy_test.cpp` and `tests/integration/otelcpp_shim/fork_test.cpp`. Not tested: a fork from the I/O thread, which an application has no way to make.

---

## What v1 does **not** do

- No fork detection that automatically re-initialises microtel in the child. The application opts in.
- No handling of the raw `clone()` system call or of `_Fork()`. Neither runs `pthread_atfork` handlers, so the child's `Provider`s are not marked, it repeats the parent's ids, and ending an inherited span can block. Letting go of an inherited `Provider` works there too: that compares process ids as well.
- No closing of inherited sockets in the child. They are opened with `SOCK_CLOEXEC`, so an `execve` closes them; a child that does not `exec` holds copies and must not use them.

The full design here is "the child must re-init or not use microtel." v1 commits to that and nothing more.
