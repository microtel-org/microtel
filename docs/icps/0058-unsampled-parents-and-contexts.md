# ICP 0058 — Follow an unsampled parent, and give an unsampled span a context

**Status:** Accepted — signed off 2026-12-27, at review of #658.
**Affected interfaces / docs:** `include/microtel/sampler.hpp`, `span.hpp` and `tracer.hpp` (comments only), [`memory-model.md`](../memory-model.md) §8.1 (LOCKED text), [`interfaces.md`](../interfaces.md) §4.5, [`configuration.md`](../configuration.md) §3.10, [`migration-from-otel-cpp.md`](../migration-from-otel-cpp.md). Amends [ICP 0003](0003-m0-deferred-decisions.md) §3.2 and closes the question [ICP 0025](0025-propagation-core.md) left open ("A non-recording span handle").
**Affected tracks:** A (trace SDK) and the otel-cpp shim. No public signature, type or layout changes.

## Summary

`MakeParentBasedSampler` drops a span whose parent is not sampled, and an unsampled span carries a real `SpanContext` kept in a fixed static pool, so it allocates nothing until 65,536 of them are alive at once.

## Motivation

[#643](https://github.com/microtel-org/microtel/issues/643): the parent-based sampler asks its root when the parent exists but is not sampled, so a trace that the caller left out is exported and the next service is told to sample it. [#644](https://github.com/microtel-org/microtel/issues/644): every unsampled span is one shared object with an empty context, so nothing is injected into outgoing requests and a child started from it is a new root that samples for itself. Traffic Server on the otel-cpp shim met both.

The [OpenTelemetry trace SDK specification](https://opentelemetry.io/docs/specs/otel/trace/sdk/) settles what is right. `ParentBased` defaults to AlwaysOff for both unsampled-parent cases. "SDK Span creation" uses the parent's trace id or generates one *before* `ShouldSample`, and generates the span id "independently of the sampling decision".

## Proposed change

### 1. The parent-based sampler (#643)

| Parent | Before | After |
|---|---|---|
| none, or an invalid context | `root` decides | `root` decides |
| sampled, remote or local | sample | sample |
| not sampled, remote or local | **`root` decides** | **drop** |

Only the default is fixed. OpenTelemetry also lets a caller replace the sampler for each of the four parent cases. That needs a new public overload, nobody has asked for it, and it can be added later without breaking anything.

`Provider::SetSamplerRatio` still reaches the root through the composite. The new ratio now affects new traces only, never the rest of a trace whose parent was already left out.

### 2. The unsampled span's context (#644)

`GetContext()` on an unsampled span returns the parent's trace id (or a new one for a root), a new span id, the sampled flag off, `remote` false, and the sampler's trace state if it set one, else the parent's. This is the context that `StartAsCurrentSpan` already installs. The sampler sees the same trace id that is propagated, as before.

**Where it lives.** `src/sdk/noop_span.cpp` gets a static pool of 65,536 slots of 64 bytes and a bitmap of the slots in use:

- `StartSpan` claims a free bit with one compare-and-swap and constructs the span in that slot. `SpanHandle` keeps its type: `SpanDeleter`'s function pointer, null until now on this path, destroys the span and clears the bit.
- A slot belongs to the handle, not to a thread. A handle can be moved, ended on another thread, or outlive its thread, its tracer and its provider. The pool has no destructor and registers none, so a handle destroyed during thread or process exit is safe too.
- Each thread looks first at its own word of the bitmap, on a cache line of its own. Threads share words, and so contend, in two cases: the 129th thread that a process starts, and every one after it, shares the word of an earlier one, because words are not handed back when a thread ends; and a thread that holds more than 512 unsampled spans takes slots on its neighbours' words. It returns to its own word as soon as a slot there is free. Clearing the bit is a release and claiming it an acquire, which orders one owner's use of a slot before the next's.
- The pool is zero-initialised storage: 4 MiB of address space, of which only slots that have been used become resident. A program that keeps few unsampled spans alive touches a few pages.
- After `fork()` the pool works in the child, because nothing in it can be held locked. Slots that the parent's other threads held are never released there, so the child's pool is smaller by that many. A process that forks from a fork loses more each time.

**When the pool is full**, `StartSpan` allocates the span, so its context is right all the same. The maintainer chose this on 2026-12-27, over keeping §8.1's guarantee without exception (see the alternatives).

- The handle's deleter deletes the span. It may run on any thread and during exit, as for a slot.
- If that allocation fails too, the handle refers to one shared span with an empty context. Nothing is injected then, and a child is a new root. `StartAsCurrentSpan` still installs the right context, because it does not read it from the handle. The shared span is constant-initialised and never destroyed, so it is safe to use before `main` and during exit.
- Finding the pool full means searching the whole bitmap, about 0.4 µs. A thread that has done so looks only at its own word for its next 64 spans, and then searches again. A span above the limit then takes about 40 ns to start and end on one thread, against 23 below it.
- So a thread that has just found the pool full can allocate for up to 64 spans although slots have come free elsewhere. The search is not a snapshot either: it can miss a slot that is freed behind it.
- A slot is taken until its handle is destroyed; `End()` does not give it back. Leaked handles therefore use the pool up, and after that every unsampled span costs an allocation.
- Nothing counts these spans or logs them. A counter needs a new public `DropReason`, and nothing is dropped.

**Cost.** On a Ryzen 5 5600G, starting and ending an unsampled span takes 22.3 ns instead of 20.1 on one thread, 23.6 instead of 21.1 on four, and 49.6 instead of 43.8 on twelve. These are local figures, not the official benchmark.

**`memory-model.md` §8.1 (LOCKED).** The guarantee that no method in the sequence calls `operator new` or `malloc` now holds while the pool has a slot for the span, that is, for up to 65,536 unsampled spans alive at once. Above that `StartSpan` allocates once per span and the other methods still do not allocate. In the implementation text, "points at a static no-op singleton" and "destruction does nothing" become the pool above, with the singleton left for a failed allocation.

**If a *sampled* span cannot be allocated**, nothing is recorded, so the handle, and the context that `StartAsCurrentSpan` installs, carry the ids with the sampled flag **off**. Before, the handle had no context and the installed one was still marked sampled. The span's children stay in its trace. Under a parent-based sampler they are dropped, here and in the next service, so one failed allocation drops the rest of that branch of the trace. Under any other sampler they are decided as usual and can be recorded with a parent that is missing.

### 3. What this touches

| Area | Effect |
|---|---|
| Other samplers | Decisions are unchanged for a given trace id. A child started from an unsampled span's context now shares its trace id, so a bare ratio sampler decides the same for both. With a bare always-on sampler nothing is unsampled. |
| No SDK | microtel has no no-op provider: `GetProvider()` returns null. Before `RegisterGlobally`, otel-cpp's own no-op tracer answers. Neither changes. |
| Shut-down provider | The sampler still runs. An unsampled span has a context as above, and a sampled one is dropped as `PostShutdown`. |
| Native logs | Unchanged: `CurrentSpanSource` correlates a log only with a sampled span. |
| Logs through the shim | A log written inside an unsampled span's `trace::Scope` now carries its trace and span ids with the sampled flag off, as with opentelemetry-cpp's SDK. |
| Exemplars | Unchanged: the filter needs a sampled span. |
| Shim, unsampled span in a `trace::Scope` | The active span's context is now valid, so a child inherits its trace and follows its decision under a parent-based sampler, and otel-cpp's propagators inject it. |
| Shim, non-empty `tracestate` | The shim converts a trace state by printing and parsing it. An unsampled span had none; now it does, as a sampled one always did, so this happens on more requests. `SpanShim` therefore converts it once, when it is created: `GetContext()` falls from 2.2 µs and 39 allocations to 13 ns and none. Starting a child still converts it once each way, 2.5 µs and 44 allocations instead of 4.7 µs and 83. Those run inside `noexcept` methods, where a failed allocation ends the process; that is [#636](https://github.com/microtel-org/microtel/issues/636). Without a `tracestate` nothing is converted. |

## Migration

No source change; relink. Two behaviours change:

- **Fewer spans with `MakeParentBasedSampler`**, because callers that chose not to sample are now obeyed. To get the old result:
  - with an always-on root, use `MakeAlwaysOnSampler()` alone. It is exactly equivalent;
  - with an always-off root, nothing changed;
  - with a ratio or rule root there is no exact equivalent. The nearest is that root on its own, which ignores the parent both ways.
- **`GetContext()` on an unsampled span is valid.** Code that tested `IsValid()` to learn whether a span is sampled must call `IsSampled()`. Outgoing requests carry `traceparent` with flags `00` where they carried nothing, so a parent-based service downstream now drops what it used to sample.

## Rationale and alternatives

| | Heap | Public type or ABI | Lifetime and threads | Cost at AlwaysOff |
|---|---|---|---|---|
| **Static pool, bitmap (chosen)** | none up to 65,536 alive at once, then one per span | unchanged | slot follows the handle; any thread may release it | two uncontended atomic operations and a 64-byte construct |
| Thread-local slots or freelist | none after setup; needs a thread-exit destructor to give slots back | unchanged | a handle released on another thread, or after its thread exits, needs a shared pool behind it anyway | lowest: no atomics |
| Heap freelist | on every new peak | unchanged | as the pool | as the pool |
| Context inside `SpanHandle`'s deleter | none | `SpanHandle` grows from 16 to 72 bytes | `handle->GetContext()` goes through the `Span*`, which cannot see the handle that points at it | copy on every move |
| Inline span in the handle | none | `SpanHandle` stops being a `unique_ptr`; a `Span*` from `get()` dangles when the handle moves | breaks code that keeps the pointer | copy on every move |

- **An empty context when the pool is full**, instead of allocating. §8.1's guarantee would hold without exception, but #644 would come back for every span above the limit: nothing injected, and children that are new roots and sample for themselves, so that more could be recorded just when the process is busiest. Through the shim a `trace::Scope` would lose its context too. A slow leak of handles would cause this for the rest of the process's life. Rejected at sign-off, so that the context is always right.
- **Thread-local slots in front of the pool** remain possible later without an ICP if the atomics ever show in a profile.
- **Give the shim its own fix** by keeping a context in `SpanShim`. Native `StartSpan` would stay broken.
- **Keep `root` for an unsampled *local* parent only.** It has no basis in the specification, and half-recorded traces are what #643 is about.
