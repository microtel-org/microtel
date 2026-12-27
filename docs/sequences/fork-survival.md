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
       |   (atomic loads and stores only: no lock, no allocation)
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
4. **The child must re-initialise microtel explicitly** if it wants to send telemetry. Calling `SdkBuilder().Build()` from the child constructs a fresh `Provider` with fresh threads, fresh sockets, and a fresh nghttp2 session. The parent's I/O state is **not shared.** (LOCKED.)
5. **No automatic re-initialisation in v1.** The application is responsible for the policy. Some applications fork-and-exec (no microtel needed in the brief gap); others fork to spawn workers (each worker re-inits). v1 does not pick a default.

---

## What about API calls after fork without re-init?

The inherited `Provider` exports nothing. What each call does:

- `GetLogger` returns a no-op, `Connect` returns an error, and `ForceFlush` returns `Status::AlreadyShutDown`.
- `GetMeter` returns a meter that nothing collects from. It takes a mutex, so it can block for ever if another thread of the parent was inside `GetMeter` at the fork.
- `microtel::GetProvider(name)` returns `nullptr`.
- `GetTracer`, and a tracer obtained before the fork, do not read the flag. `StartSpan` works as before the fork, with ids of the child's own. `Span::End` puts the span in the inherited queue, which no worker drains, and no drop counter moves. It takes the queue's mutex, so it can block for ever if another thread of the parent held it at the fork.
- `Shutdown` does not read the flag either. It waits for the inherited worker, which does not exist, and returns `Status::TimedOut` at its timeout.
- **Destroying the inherited `Provider` can hang the child.** The destructor joins worker threads that do not exist in it. A child that goes on running should keep its reference, build a new `Provider` beside it, and leave with `_exit`, so that no static destructor releases it.
- `GetExporterHealth` returns the counters as they were at the fork.

The application sees no errors from `Tracer` and `Span`; telemetry is silently lost.

---

## Variant — `vfork()` or `posix_spawn()`

`vfork()` semantics permit only `_exit` or `execve` in the child before the parent resumes. microtel's atfork handlers do not run during `vfork()` (handlers are only invoked for `fork()`). The child must `_exit`/`execve` immediately and microtel state in the child is irrelevant.

`posix_spawn()` is implemented in terms of `vfork()`+`execve()` on Linux; same handling.

If the application's `posix_spawn`/`vfork` flow ever does work between the spawn and the exec (some libcs do), that work must not call into microtel. Applications using `vfork` are expected to know this; no microtel mitigation is added in v1.

---

## Variant — daemonisation (double fork)

The `daemonize` pattern (fork → setsid → fork → exec or run main) ends with a fresh process. Each fork triggers the atfork handlers; by the second fork, the intermediate process's `Provider`s are already marked shut down, so the daemon exports nothing of the parent's. The daemon must call `SdkBuilder::Build()` itself.

Common gotcha: applications that initialise microtel **before** daemonising will end up with a shut-down `Provider` in the daemon. Applications should daemonise first, then build microtel; that also avoids having to keep the inherited `Provider` alive (above).

---

## Edge cases captured by tests

- A child builds a new `Provider` within a time limit, also under the parent's profile names.
- Every live `Provider` is marked in the child, and the parent's stays usable.
- The handler is installed once, before any `Build()`.
- Trace and span ids are unique across the parent, its children and their children, for a fork from any thread.

These are in `tests/unit/sdk/fork_safety_test.cpp` and `fork_ids_test.cpp`. Not tested: a fork in the middle of an export, and a fork from the I/O thread, which an application has no way to make.

---

## What v1 does **not** do

- No fork detection that automatically re-initialises microtel in the child. The application opts in.
- No handling of the raw `clone()` system call or of `_Fork()`. Neither runs `pthread_atfork` handlers, so the child's `Provider`s are not marked and it repeats the parent's ids.
- No closing of inherited sockets in the child. They are opened with `SOCK_CLOEXEC`, so an `execve` closes them; a child that does not `exec` holds copies and must not use them.

The full design here is "the child must re-init or not use microtel." v1 commits to that and nothing more.
