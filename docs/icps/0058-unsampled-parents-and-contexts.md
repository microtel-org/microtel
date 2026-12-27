# ICP 0058 — Follow an unsampled parent, and give an unsampled span a context

**Status:** Draft
**Affected interfaces / docs:** `include/microtel/sampler.hpp`, `span.hpp` and `tracer.hpp` (comments only), [`memory-model.md`](../memory-model.md) §8.1 (LOCKED text), [`interfaces.md`](../interfaces.md) §4.5, [`configuration.md`](../configuration.md) §3.10, [`migration-from-otel-cpp.md`](../migration-from-otel-cpp.md). Amends [ICP 0003](0003-m0-deferred-decisions.md) §3.2 and closes the question [ICP 0025](0025-propagation-core.md) left open ("A non-recording span handle").
**Affected tracks:** A (trace SDK) and the otel-cpp shim. No public signature, type or layout changes.

## Summary

`MakeParentBasedSampler` drops a span whose parent is not sampled, and an unsampled span carries a real `SpanContext` taken from a fixed static pool, so it still allocates nothing.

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
- Each thread starts looking at its own part of the bitmap, so threads do not contend until they hold hundreds of spans each. Clearing the bit is a release and claiming it an acquire, which orders one owner's use of a slot before the next's.
- The pool is zero-initialised storage: 4 MiB of address space, of which only slots that have been used become resident. A program that keeps few unsampled spans alive touches a few pages.
- After `fork()` the pool works in the child, because nothing in it can be held locked. Slots held by threads that do not exist in the child stay taken there.

**When the pool is full**, `StartSpan` returns the old shared object with an empty context. It does not allocate. So past 65,536 unsampled spans alive at once in one process, #644's fault comes back for the spans above the limit. `StartAsCurrentSpan` installs the right context even then, because it does not read it from the handle. Finding the pool full costs a scan of the bitmap, about 0.4 µs a span. Nothing counts these spans: a counter needs a new public `DropReason`, which can follow if anyone reaches the limit.

**Cost.** On a Ryzen 5 5600G, starting and ending an unsampled span takes 22.3 ns instead of 19.5 on one thread, 23.4 instead of 20.5 on four, and 46.9 instead of 38.1 on twelve. These are local figures, not the official benchmark.

**`memory-model.md` §8.1 (LOCKED).** The guarantee stands word for word: no method in the sequence calls `operator new` or `malloc`. What changes is the implementation text: "points at a static no-op singleton" and "destruction does nothing" become the pool above, with the singleton as the fallback when it is full.

If `StartSpan` cannot allocate a *sampled* span, the handle it returns now carries the context too, so its children stay in the trace.

### 3. What this touches

| Area | Effect |
|---|---|
| Other samplers | Decisions are unchanged for a given trace id. A child started from an unsampled span's context now shares its trace id, so a bare ratio sampler decides the same for both. With a bare always-on sampler nothing is unsampled. |
| No SDK | microtel has no no-op provider: `GetProvider()` returns null. Before `RegisterGlobally`, otel-cpp's own no-op tracer answers. Neither changes. |
| Shut-down provider | The sampler still runs. An unsampled span has a context as above, and a sampled one is dropped as `PostShutdown`. |
| Native logs | Unchanged: `CurrentSpanSource` correlates a log only with a sampled span. |
| Logs through the shim | A log written inside an unsampled span's `trace::Scope` now carries its trace and span ids with the sampled flag off, as with opentelemetry-cpp's SDK. |
| Exemplars | Unchanged: the filter needs a sampled span. |
| Shim, unsampled span in a `trace::Scope` | The active span's context is now valid, so a child inherits its trace and follows its decision under a parent-based sampler, and otel-cpp's propagators inject it. No shim code changes. |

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
| **Static pool, bitmap (chosen)** | none | unchanged | slot follows the handle; any thread may release it | two uncontended atomic operations and a 64-byte construct |
| Thread-local slots or freelist | none after setup; needs a thread-exit destructor to give slots back | unchanged | a handle released on another thread, or after its thread exits, needs a shared pool behind it anyway | lowest: no atomics |
| Heap freelist | on every new peak | unchanged | as the pool | as the pool |
| Context inside `SpanHandle`'s deleter | none | `SpanHandle` grows from 16 to 72 bytes | `handle->GetContext()` goes through the `Span*`, which cannot see the handle that points at it | copy on every move |
| Inline span in the handle | none | `SpanHandle` stops being a `unique_ptr`; a `Span*` from `get()` dangles when the handle moves | breaks code that keeps the pointer | copy on every move |

- **Allocate when the pool is full** instead of returning an empty context. The context would then always be right, but §8.1's guarantee would become "none, up to a limit". This is the one real choice here, and it is a small change if the reviewer prefers it.
- **Thread-local slots in front of the pool** remain possible later without an ICP if the atomics ever show in a profile.
- **Give the shim its own fix** by keeping a context in `SpanShim`. Native `StartSpan` would stay broken.
- **Keep `root` for an unsampled *local* parent only.** It has no basis in the specification, and half-recorded traces are what #643 is about.
