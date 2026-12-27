# microtel Leaf Metrics and Logs Design

**Status:** Accepted — signed off 2026-11-29 (first draft 2026-11-27), with ICPs 0049 and 0050.
**Issues:** #542 (metrics), #543 (logs); implementation #565–#570. Milestone "v1.5 — Adoption" (was "Leaf: metrics and logs (after v1.3)"; [ICP 0053](icps/0053-control-plane-on-ice-v1.5-is-adoption.md)).
**ICPs:** [ICP 0049](icps/0049-leaf-metrics-logs-scope-and-build-selection.md) (order, milestone, compile-time selection), [ICP 0050](icps/0050-leaf-metrics-logs-wire-and-ingest.md) (wire contract, concentrator ingest).
**Extends:** [`leaf-concentrator-design.md`](leaf-concentrator-design.md), the signed-off trace design. Section references below without a file name (§1.4, §1.7, §2.2, §3.4, §3.7, §3.8, §4.5, §5, §6.4, §7.2) are to that document.

This is the one design pass for both new leaf signals. It decides *what* and *why*; signatures are concrete enough to implement against, and the headers written in the first packet must match them. Every flash, RAM and stack figure in §5 is an **estimate until measured**.

**What the 2026-11-29 revision changed**, after a review against the v1.4.0 code on `master`:
- **The leaf.** It plans on `wire` and `upb`; nanopb was retired by [ICP 0051](icps/0051-leaf-wire-encoder-backend.md). §5's budgets are re-estimated for `wire`.
- **The backend contract.** Each signal gets its own internal batch type, so the trace encode's stack and bytes don't change (§1.4).
- **Leaf buffers.**
  - Metrics and logs use append-only buffers, not the trace chunk arena, read and written through `memcpy` (§1.2).
  - Attribute matching, duplicate keys and lifetimes are specified (§2.1).
- **The concentrator owns every start time** (§4.3).
- **Reboots and reordered payloads are told apart** (§4.3).
- **Leaf logs carry their own Resource** through an internal `ILogRecordProcessor` overload, with a fast path that leaves SDK logging untouched (§4.1).
- **Leaf metrics reach the reader** through a composite producer and a coalescing queue (§4.2).
- **The open questions are decided** (§8).

## Decisions already made

Recorded in ICP 0049 and ICP 0053, not re-decided here:

- One design pass; **metrics are implemented first, then logs** (reverses §1.3). Both ship in **v1.5** ([ICP 0053](icps/0053-control-plane-on-ice-v1.5-is-adoption.md)).
- Every signal, and every metric instrument kind, is selected at compile time by plain C defines.
  - A disabled one has no API and is not linked.
  - Selecting nothing is a compile error.
  - Trace-only users see no change in API, bytes or footprint.

---

## 1. Shared core and per-signal code

### 1.1 What is shared and what is per signal

Today `leaf_core.c` (1,879 lines) holds everything. It splits along what a signal-free leaf still needs:

| Part | File | Compiled when |
|---|---|---|
| state, size guards, version, config validation, init / free | `leaf_core.c` | always |
| Resource and scope persistence, `kv` validation and packing | `leaf_core.c` | always |
| clocks: `now_ns`, `clock_sync`, the three time modes, encode time `E` | `leaf_time.c` | always |
| reserved attributes and the payload header (Resource, reserved keys, scope) shared by every request type | `leaf_payload.c` | always |
| encode driver: buffer and streaming sinks, size bounds | `leaf_payload.c` | always |
| append-only region: bump allocation, `memcpy` field access (§1.2) | `leaf_region.c` | metrics or logs |
| chunk arena: slot table, chunk heap, compaction (§1.4 "Record buffer layout") | `leaf_arena.c` | traces |
| span API, events, status, id derivation (§1.6.1), trace batch cursors | `leaf_trace.c` | `MICROTEL_LEAF_TRACES` |
| instrument table, series table, aggregation, metrics cursors | `leaf_metrics.c` | `MICROTEL_LEAF_METRICS` |
| histogram buckets | `leaf_metrics_histogram.c` | `MICROTEL_LEAF_METRIC_HISTOGRAM` |
| log buffer, log cursors | `leaf_logs.c` | `MICROTEL_LEAF_LOGS` |
| per backend: `KeyValue` / `AnyValue` / Resource / scope writers | `backend_<b>.c` | always |
| per backend, per signal | `backend_<b>_{trace,metrics,logs}.c` | that signal |

Notes:

- **Resource and scope storage.** With traces off they are stored in the init record buffer by the append-only region, not the chunk arena. They are written once and never freed. The chunk arena (about 1 KB of flash on Cortex-M0+) is then not linked.
- **Id derivation is trace-only.** With traces off, `random_bytes` is not required and the device key is not computed. `config` validation changes to match: `random_bytes` may be NULL when traces are compiled out.
  - `boot_id` stays in the core. It is mixed into ids when traces are on, and sent on metrics and logs payloads (§2.3).
- **Struct layouts do not depend on a switch.** `microtel_leaf_t` (`MICROTEL_LEAF_STATE_WORDS`, 32 words), `microtel_leaf_config_t` and `microtel_leaf_counters_t` keep every field in every build.
  - Per-signal state lives at the head of that signal's own buffer (§1.2), so the 256-byte state does not grow.
  - `microtel_leaf_counters_t` gains fields only by appending (§2.1).
- **The rule of §1.1 widens.** "Only one source file per backend includes that encoder's headers" becomes "only the backend's own files" (ICP 0049 Decision 4).
- **Static archives already select by object file.** A firmware that links `libmicrotel_leaf.a` pulls only the object files it references, and the guarded source files make the same true for a firmware that compiles the sources directly.
  - The upb backend is the exception: its generated mini-tables come from the shared `microtel_upb_gen` archive. Unreferenced signals' tables are not pulled from the archive, and a source build needs `--gc-sections` or the per-signal file list in `leaf/README.md` (§8, Q9).

### 1.2 Memory: one buffer per signal

Each signal gets its own caller-owned buffer, attached after init:

| Signal | Buffer | Layout | Freed |
|---|---|---|---|
| traces | the record buffer of `microtel_leaf_init` (unchanged); also holds Resource and scope | chunk arena with compaction | per span, at encode |
| metrics | the series table | append-only region | never during a boot (series are cumulative, §2.2) |
| logs | the log buffer | append-only region | whole, at each successful logs encode |

With traces off, `microtel_leaf_init` still takes a record buffer, sized for the Resource and scope only.

Why separate buffers:
- a burst of logs or spans cannot evict metric series, whose state must persist (§2.2);
- each signal is sized on its own;
- a disabled signal's attach function does not exist, so its memory cannot be passed by mistake.

*Alternative considered:* one shared record buffer with a record-type tag. One sizing knob, but signals compete for space, and metrics series that must live for the whole boot would fragment the span arena.

**Why append-only.** Neither metrics nor logs need compaction:
- a series is never freed during a boot;
- the log buffer empties all at once.

A bump allocator is smaller than the chunk arena and has a shallower call path, which matters for flash and record-call stack on Cortex-M0+ (§5).

**Alignment.**
- **Every multi-byte field is read and written with `memcpy`**: the per-signal header at the start of each buffer, series values (`int64_t`, `double`), bucket counts, lengths and offsets. No field is accessed through a cast pointer.
- **Caller buffers need no alignment.** This matches the existing record buffer (`leaf/README.md`), and it removes ARMv6-M's unaligned-access HardFault: Cortex-M0 and M0+ have no unaligned word access and no `LDRD`.
- The QEMU runner (`leaf_target_test.c`) already places buffers at offsets 1 to 3. It gains attribute keys and string values of odd lengths (1, 3, 5, 7 bytes), so a packed field after them is misaligned on every target.

### 1.3 The configuration header

`leaf.h` includes `microtel/leaf_config.h` first. That header:

1. includes `MICROTEL_LEAF_CONFIG_FILE` if it is defined (`-DMICROTEL_LEAF_CONFIG_FILE='"my_leaf_config.h"'`);
2. applies the defaults in ICP 0049 Decision 3 to each switch not yet defined;
3. fails with `#error` on an invalid selection:
   - `#error "microtel-leaf: no signal selected: set MICROTEL_LEAF_TRACES, MICROTEL_LEAF_METRICS or MICROTEL_LEAF_LOGS to 1"`
   - metrics on and every kind off;
   - a kind defined to `1` with metrics off, checked before defaults are applied;
   - any switch not `0` or `1`.
4. defines `MICROTEL_LEAF_FEATURES`, a bit mask of what was selected. `leaf.h` declares `uint32_t microtel_leaf_features(void)`, which returns the mask the library was built with, so firmware can check a header against a prebuilt archive at boot.

For a disabled function, `leaf.h` defines a function-like macro of the same name that expands to an undeclared identifier naming the switch:

```c
#if !MICROTEL_LEAF_METRIC_COUNTER
#define microtel_leaf_counter_add(...) \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_COUNTER_to_1)
#endif
```

A use of an undeclared identifier is an error in every C compiler (unlike an implicit function declaration, which GCC before 14 only warns about), and the message names the switch to set.

### 1.4 The backend contract, per signal

§2.2's contract is trace-shaped: one `microtel_leaf_internal_batch` with a span count, span cursors and a reserved-attribute array of `MICROTEL_LEAF_INTERNAL_MAX_RESERVED` (7) entries. A metrics payload needs 8 reserved keys and a logs payload 9 (§2.3).

**Each signal gets its own batch type and entry point:**

| Signal | Batch | Reserved capacity | Entry points (per backend `b`) |
|---|---|---:|---|
| traces | `microtel_leaf_internal_batch` (unchanged) | 7 | `microtel_leaf_internal_encode_<b>` (unchanged) |
| metrics | `microtel_leaf_internal_metrics_batch` | 8 | `microtel_leaf_internal_encode_<b>_metrics` |
| logs | `microtel_leaf_internal_logs_batch` | 9 | `microtel_leaf_internal_encode_<b>_logs` |

- **The new batch types share the header part:** the Resource cursor, the scope, and the reserved-attribute writer, which takes a capacity.
- **Each has its own item cursors:**
  - metrics: `next_metric`, `next_point`, `next_point_attr`; a histogram point adds `point_histogram`, which locates its aggregate, and indexed accessors for its count, min, max and each bucket (`histogram_bucket(h, i)`), not a cursor;
  - logs: `next_log`, `next_log_attr`.
- **Why not raise the shared capacity?** The batch lives on the encode caller's stack, and one more `microtel_leaf_kv_t` is 24 bytes on a 32-bit target. Raising the shared capacity to 9 would add 48 bytes to the trace encode's stack, which ICP 0049 promises not to change.
- **The test-only `dual` backend** gets the same two entry points, for byte identity (§6).

---

## 2. Metrics

### 2.1 API

```c
typedef enum microtel_leaf_metric_kind
{
    MICROTEL_LEAF_METRIC_KIND_COUNTER = 0,
    MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER = 1,
    MICROTEL_LEAF_METRIC_KIND_GAUGE = 2,
    MICROTEL_LEAF_METRIC_KIND_HISTOGRAM = 3
} microtel_leaf_metric_kind_t;

/* One instrument. The table and everything it points to (name, unit,
 * bounds) are borrowed for the leaf's lifetime: declare them static const. */
typedef struct microtel_leaf_instrument_desc
{
    const char *name;
    size_t name_len;
    const char *unit;              /* may be NULL */
    size_t unit_len;
    microtel_leaf_metric_kind_t kind;
    microtel_leaf_value_type_t value_type; /* INT64, or DOUBLE for a gauge */
    const int64_t *bounds;         /* histogram: strictly ascending explicit bounds */
    size_t bound_count;            /* histogram: 1 to 15 */
} microtel_leaf_instrument_desc_t;

typedef uint16_t microtel_leaf_instrument_t; /* index into the table */

typedef struct microtel_leaf_metrics_config
{
    uint32_t struct_size;
    const microtel_leaf_instrument_desc_t *instruments;
    size_t instrument_count;
    uint16_t max_attributes_per_point; /* 0 selects [4] */
} microtel_leaf_metrics_config_t;

microtel_leaf_status_t microtel_leaf_metrics_attach(microtel_leaf_t *leaf,
                                                    const microtel_leaf_metrics_config_t *config,
                                                    void *series_buffer, size_t series_buffer_size);

/* MICROTEL_LEAF_METRIC_COUNTER */
microtel_leaf_status_t microtel_leaf_counter_add(microtel_leaf_t *leaf, microtel_leaf_instrument_t inst,
                                                 int64_t increment,   /* >= 0 */
                                                 const microtel_leaf_kv_t *attrs, size_t attr_count);
/* MICROTEL_LEAF_METRIC_UPDOWN_COUNTER */
microtel_leaf_status_t microtel_leaf_updown_counter_add(microtel_leaf_t *leaf, microtel_leaf_instrument_t inst,
                                                        int64_t delta,
                                                        const microtel_leaf_kv_t *attrs, size_t attr_count);
/* MICROTEL_LEAF_METRIC_GAUGE */
microtel_leaf_status_t microtel_leaf_gauge_set_i64(microtel_leaf_t *leaf, microtel_leaf_instrument_t inst,
                                                   int64_t value,
                                                   const microtel_leaf_kv_t *attrs, size_t attr_count);
microtel_leaf_status_t microtel_leaf_gauge_set_f64(microtel_leaf_t *leaf, microtel_leaf_instrument_t inst,
                                                   double value,
                                                   const microtel_leaf_kv_t *attrs, size_t attr_count);
/* MICROTEL_LEAF_METRIC_HISTOGRAM */
microtel_leaf_status_t microtel_leaf_histogram_record(microtel_leaf_t *leaf, microtel_leaf_instrument_t inst,
                                                      int64_t value,   /* >= 0 */
                                                      const microtel_leaf_kv_t *attrs, size_t attr_count);

/* One ExportMetricsServiceRequest with every series. Series are not released
 * (they are cumulative, §2.2 question 9). */
microtel_leaf_status_t microtel_leaf_metrics_encode(microtel_leaf_t *leaf, uint8_t *out, size_t out_size,
                                                    size_t *written);
microtel_leaf_status_t microtel_leaf_metrics_encode_to(microtel_leaf_t *leaf,
                                                       int (*write)(void *, const uint8_t *, size_t),
                                                       void *write_ctx, size_t *written);
size_t microtel_leaf_metrics_encoded_size(const microtel_leaf_t *leaf);
```

The hot-path rule of §1.7 holds: a failed record call drops the measurement, counts it and returns an error the caller may ignore. `attach` rejects with `MICROTEL_LEAF_ERR_ARG`:
- a descriptor whose kind is compiled out;
- a histogram with bounds absent (`NULL` or none), unsorted, repeated, negative, more than 15, or two of them one double (strictly ascending as `int64_t` but not as the doubles they are sent as, §2.2 question 2);
- a `DOUBLE` value type on anything but a gauge.

**Attribute lifetime.**
- **Borrowed:** the instrument table, including its names, units and bounds, is configuration. It is borrowed, by the exception to §1.4's copy rule that §2.2 question 1 records.
- **Copied:** the attributes passed to a record call are copied, keys and string values, into the series buffer when they create a series. A caller may pass stack strings.
- **Read only for the call:** a call that updates an existing series reads its attributes only to find the series.

**Series identity.** A series is (instrument, attribute set). The set is unordered: `{a=1, b=2}` and `{b=2, a=1}` are one series.
- **Duplicate keys** in one call keep the last value, as the OTel SDK does. They are removed before matching or storing, so a stored set never holds one twice. This runs in place, without copying the array.
- **Matching** is then one-directional and exact: equal counts, and every incoming key present in the stored set with an equal type and value. Because both sides are free of duplicates, `{a, a}` cannot match `{a, b}`.
- **Bounds:** with `max_attributes_per_point` at most 4 by default, the comparison is at most 16 key compares, and it reads the stored attributes through `memcpy` with no stack copy (§1.2).
- **Too many attributes:** a call whose set, after duplicates are removed, exceeds `max_attributes_per_point` is dropped and counted (`dropped_measurements`).

**Counters.** `microtel_leaf_counters_t` gains fields by appending only, so a caller built against an older header still gets the fields it knows (`microtel_leaf_get_counters` copies at most `out_size` bytes):

```c
typedef struct microtel_leaf_counters
{
    uint32_t dropped_spans;
    uint32_t dropped_attributes;
    uint32_t dropped_events;
    uint32_t dropped_measurements; /* metrics: new series refused, or a bad value */
    uint32_t dropped_logs;         /* logs: records refused for space or limits */
    uint32_t truncated_bodies;     /* logs: bodies cut to max_body_bytes */
} microtel_leaf_counters_t;
```

**Each signal's successful encode resets only that signal's counters:**
- traces: the first three;
- metrics: `dropped_measurements`;
- logs: `dropped_logs` and `truncated_bodies`.

A failed encode resets none.

### 2.2 #542's nine questions

**1. Aggregation on the leaf, or raw measurements?** *Answer: aggregate on the leaf*, in a series table in the metrics buffer. Raw measurements are too heavy for slow links.
- **A series record holds:** its instrument index, its attribute count, its packed attributes, and its aggregate.
  - A sum or gauge: 8 bytes (plus a type byte for a gauge).
  - A histogram: `4 × (bounds + 1) + 8 + 16` bytes (bucket counts, sum, min, max). The count is the buckets' sum, in 64 bits, so it is not stored and always agrees with them.
- **When the table is full,** a measurement for a new series is dropped and counted (`dropped_measurements`), exactly as a span is at start. Existing series keep aggregating.
- **There is no overflow series.** An `otel.metric.overflow` series per instrument would cost a reserved slot per instrument on a leaf that is sized for a known set of series.
- **The instrument table is borrowed, not copied** (§2.1), a deliberate exception to §1.4's copy rule. It is configuration, written once as a `static const` array, and copying names into RAM would cost the scarcest resource for no safety gain. The header says so.

**2. Histograms.** *Answer: in scope as an optional kind* (`MICROTEL_LEAF_METRIC_HISTOGRAM`, default off).
- **Bounds:** bucket boundaries are a build-time table per instrument, an `int64_t` array in the descriptor, in flash, at most 15 bounds (16 buckets), strictly ascending and none negative (0 is a bound), and strictly ascending as doubles too, checked at attach. A negative value is dropped, so a negative bound could only bound empty buckets. OTLP's `explicit_bounds` must increase strictly, and above 2^53 distinct integers can be one double (2^53 and 2^53 + 1; `INT64_MAX - 1` and `INT64_MAX`), so the attach also compares the converted bounds.
- **Integers only.** Values and bounds are integers, so a Cortex-M0+ (no FPU) does no soft-float arithmetic, on the hot path or at encode:
  - bucket search is a linear integer comparison;
  - min and max are `int64_t` and the sum a `uint64_t` (the values are not negative, so it wraps only at 2^64), converted to `double` once per point at encode.
- **The conversion is integer-only.** The leaf builds each double's IEEE 754 bit pattern itself (sign, leading-bit search, round to nearest, ties to even, bit for bit what C's `(double)` gives), so it links no soft-float routine on any core, which CI checks. PR 3 measured the alternative: on Cortex-M0+ the compiler's conversion links `__aeabi_l2d`, libgcc's generic `__floatdidf` on ARMv6-M, which pulls in the double-precision add and multiply, 3,540 bytes, not the 300–500 estimated. The integer conversion is 132 bytes there, and the `wire` histogram profile is 5,918 bytes instead of 9,300 (§5), the attach's check of the bounds as doubles included.
- **Negative values** are dropped and counted, as ICP 0047 does for the SDK.
- **Exponential histograms are excluded** from the leaf. They need `log2` and scale arithmetic in floating point and a downscale path, which is flash and soft-float the leaf cannot afford. A leaf that wants distribution data uses explicit buckets.

**3. Start time across restarts.** *Answer: the concentrator owns it* (ICP 0050 Decision 2, §4.3 here).
- **The leaf sends,** for every point, `start_time_unix_nano` = its metrics attach time and `time_unix_nano` = the encode time `E`. Both are on the leaf's clock, in the same frame as its other timestamps.
- **The concentrator computes the series start once per (leaf, boot)** from the interval `E − attach`, which does not depend on the leaf's clock offset, and caches it.
- **The leaf keeps no frozen Unix start.** It needs no 8 bytes for one, and a re-sync cannot move the start.

**4. Concentrator: forward or re-aggregate?** *Answer: forward as received* (ICP 0050 Decision 6). Re-aggregating across leaves loses device identity and needs per-series state.

**5. Cardinality.** *Answer:*
- **On the leaf,** cardinality is the series table, sized by the caller's buffer, with `max_attributes_per_point` (default 4) bounding each series. Overflow is `dropped_measurements`, reported on the next payload (§2.3) and summed into `LeafReceiverStats::leaf_reported_drops`.
- **At the concentrator,** `max_metric_points_per_payload` (default 512) bounds a payload; over it, the payload is `TooLarge`. There is no per-series limit because the concentrator holds no per-series state, and the backend's own limits apply downstream.

**6. Footprint budget.** *Answer:* `MICROTEL_LEAF_METRICS`, off by default (ICP 0049), with the per-profile budgets in §5. Each implementation PR measures before it merges.

**7. Ordering with leaf logs.** *Decided: metrics first* (ICP 0049 Decision 1). Both ship in v1.5 (§8 Q1).

**8. Release.** v1.5 ([ICP 0053](icps/0053-control-plane-on-ice-v1.5-is-adoption.md)). Code starts once this design and ICPs 0049 and 0050 are signed off.

**9. Loss on unreliable links.** Two candidates:

| | Delta + sequence number | Cumulative since boot |
|---|---|---|
| A lost payload | its increments are lost; the gap is counted | the next payload makes it up |
| Leaf state | one accumulator per series, freed after each encode | one accumulator per series, kept for the whole boot |
| Leaf memory | only the series touched since the last encode | every series seen since boot |
| Concentrator state | last sequence number per leaf | last sequence number and a cached start time per leaf |
| Up-down counters | non-monotonic deltas, which many backends handle badly (Prometheus needs `deltatocumulative`) | cumulative, which every backend handles |
| Start-time stability | windows may overlap or gap by the link latency; harmless | must be cached per leaf boot (question 3) |
| §6.4 | as decided | reversed |

*Decided: cumulative since boot*, plus the sequence number.
- **Why:** cumulative heals, which is the property that matters on UDP and BLE.
- **Its cost:** series persist, but a leaf's series are a fixed, small set sized at build time.
- **§6.4's two objections are met without per-series state:**
  - start-time jitter, by caching the start per leaf boot (question 3);
  - the concentrator's memory, by forwarding as received.
- **The sequence number is kept** (4 bytes of state, about 6 on the wire). Logs cannot heal, so their loss should be visible, and it helps detect a reboot when `boot_id` is not configured (§4.3).
- **Gauges are unaffected:** each payload carries the last value set, with the encode time as its timestamp, as the SDK reports a synchronous gauge.

### 2.3 Wire

**The request:** one `ExportMetricsServiceRequest` with one `ResourceMetrics` and one `ScopeMetrics` (the leaf's scope, as for spans).
- One `Metric` per instrument that has at least one series, in table order.
- Points in series-creation order.

**Point types:**

| Instrument | Point |
|---|---|
| counter | `Sum{is_monotonic=true}`, cumulative |
| up-down counter | `Sum{is_monotonic=false}`, cumulative |
| gauge | `Gauge` |
| histogram | `Histogram`, cumulative, with `explicit_bounds` converted from the table |

**Fields:**
- `description` is never sent: it costs link bytes on every payload. `unit` is sent only when set.
- Integer values use `as_int`.
- Every point's `start_time_unix_nano` is the attach time, and its `time_unix_nano` is the encode time (§2.2 question 3).

**Reserved Resource attributes, per payload type.** Trace payloads are unchanged, byte for byte. The new keys appear only on metrics and logs payloads (ICP 0050):

| Key | Traces (unchanged) | Metrics | Logs | Meaning |
|---|---|---|---|---|
| `microtel.leaf.proto` | `1` | `2` | `2` | wire contract version |
| `microtel.leaf.signal` | — | `1` | `2` | the payload's signal |
| `microtel.leaf.seq` | — | always | always | successful encodes of this signal that produced a payload since boot, from 1; a logs encode with nothing to report produces none (§3.1) |
| `microtel.leaf.time_mode` | always | always | always | as §3.8 |
| `microtel.leaf.encode_time` | with a clock | with a clock | with a clock | as §3.8 |
| `microtel.leaf.sync_age` | sync-relative | sync-relative | sync-relative | as §3.8 |
| `microtel.leaf.boot_id` | boot-relative | **when non-zero, every mode** | **when non-zero, every mode** | as §3.8 |
| `microtel.leaf.dropped_spans`, `dropped_items` | when non-zero | — | — | as §1.7 |
| `microtel.leaf.dropped_measurements` | — | when non-zero | — | since the last successful metrics encode |
| `microtel.leaf.dropped_logs`, `truncated_bodies` | — | — | when non-zero | since the last successful logs encode |

**Clarified 2026-12-26** (#569, user-approved; ICP 0050 Decision 3): `seq` counts payloads, so an encode that succeeds without producing one does not advance it.

At most 8 keys on a metrics payload and 9 on a logs payload (§1.4). The concentrator strips every `microtel.leaf.*` key, known or not, before it exports the leaf's Resource. It already does for trace payloads (`src/sdk/leaf_resource.cpp`, `IsReserved`).

**Packed repeated fields, single-pass.** `bucket_counts` (`repeated fixed64`) and `explicit_bounds` (`repeated double`) are written packed, which both backends must do and the golden vectors pin.
- **`wire` writes each in one pass with no temporary buffer:** the tag, then `varint(n × 8)`, which is known from the bound count, then the `n` elements streamed as 8 little-endian bytes each.
  - A bucket count widens from the series' `uint32_t` to 64 bits.
  - A bound converts from `int64_t` to a double's bit pattern, in integer arithmetic, and is copied out bit for bit. The point's min and max convert the same way, and its sum, a `uint64_t`, through the unsigned entry point, so a sum past `INT64_MAX` stays positive.
- **The sizing pass** computes the same lengths without writing.

The §2.3 byte-identity rules otherwise apply unchanged.

---

## 3. Logs

### 3.1 Record shape

| Field | Leaf API | On the wire |
|---|---|---|
| timestamp | read from `now_ns` at emit | `time_unix_nano`, corrected by the time mode (§5) |
| observed time | — | `observed_time_unix_nano`, set by the concentrator to the receipt time |
| severity | `microtel_leaf_severity_t`: `0` (unspecified) or the OTel numbers 1–24 | `severity_number`; `severity_text` is not sent |
| body | a string with a length | `body` as `AnyValue.string_value`; no structured bodies |
| attributes | `microtel_leaf_kv_t`, at most `max_attributes_per_log` (default 4), copied at emit | `attributes` |
| trace correlation | only through `microtel_leaf_log_emit_in_span`, present when traces are compiled in | `trace_id`, `span_id`, copied at emit |

```c
/* The OTel SeverityNumber values. 0 is UNSPECIFIED and is allowed; a value
 * above 24 is MICROTEL_LEAF_ERR_ARG. */
typedef enum microtel_leaf_severity
{
    MICROTEL_LEAF_SEVERITY_UNSPECIFIED = 0,
    MICROTEL_LEAF_SEVERITY_TRACE = 1,  /* TRACE2..4 = 2..4 */
    MICROTEL_LEAF_SEVERITY_DEBUG = 5,  /* DEBUG2..4 = 6..8 */
    MICROTEL_LEAF_SEVERITY_INFO = 9,   /* INFO2..4  = 10..12 */
    MICROTEL_LEAF_SEVERITY_WARN = 13,  /* WARN2..4  = 14..16 */
    MICROTEL_LEAF_SEVERITY_ERROR = 17, /* ERROR2..4 = 18..20 */
    MICROTEL_LEAF_SEVERITY_FATAL = 21  /* FATAL2..4 = 22..24 */
} microtel_leaf_severity_t;

typedef struct microtel_leaf_logs_config
{
    uint32_t struct_size;
    uint16_t max_body_bytes;         /* 0 selects [128] */
    uint16_t max_attributes_per_log; /* 0 selects [4] */
    uint8_t min_severity;            /* records below are discarded uncounted; 0 keeps all */
} microtel_leaf_logs_config_t;

microtel_leaf_status_t microtel_leaf_logs_attach(microtel_leaf_t *leaf, const microtel_leaf_logs_config_t *config,
                                                 void *log_buffer, size_t log_buffer_size);
microtel_leaf_status_t microtel_leaf_log_emit(microtel_leaf_t *leaf, microtel_leaf_severity_t severity,
                                              const char *body, size_t body_len,
                                              const microtel_leaf_kv_t *attrs, size_t attr_count);
/* MICROTEL_LEAF_TRACES && MICROTEL_LEAF_LOGS */
microtel_leaf_status_t microtel_leaf_log_emit_in_span(microtel_leaf_t *leaf, microtel_leaf_span_t span,
                                                      microtel_leaf_severity_t severity,
                                                      const char *body, size_t body_len,
                                                      const microtel_leaf_kv_t *attrs, size_t attr_count);
/* encode, encode_to, encoded_size: as for metrics, prefixed microtel_leaf_logs_ */
```

- **`min_severity` compares numerically.** A non-zero `min_severity` therefore also discards `UNSPECIFIED` records, uncounted. A discarded call returns `MICROTEL_LEAF_OK` and is not looked at further: its body, attributes and span are not checked. A `min_severity` above 24 would discard everything, so `attach` rejects it (`MICROTEL_LEAF_ERR_ARG`).
- **An encode with nothing to report writes nothing** (user-approved 2026-12-26). With no record and `dropped_logs` at 0, `logs_encode` and `logs_encode_to` return `MICROTEL_LEAF_OK` with `*written = 0`, `write` is not called, and `seq` and the counters do not change; `logs_encoded_size` returns 0. The caller sends nothing. A header-only payload is one the concentrator rejects (§4.1), and a skipped sequence number would read there as a lost payload. Argument and state errors still come first. Drops alone are something to report: that payload is sent.
- **Attributes are a set, as for metrics** (§2.1): a key given twice keeps its last value, and `max_attributes_per_log` applies to the distinct keys. A record over it is dropped whole, `MICROTEL_LEAF_ERR_LIMIT`, and counted in `dropped_logs`.
- **An empty body** (`NULL` with length 0 included) is a record with an empty string body. `flags`, `dropped_attributes_count` and `event_name` are never sent.
- **A separate `_in_span` function** keeps `microtel_leaf_log_emit`'s signature the same whether or not traces are compiled in, so switching traces off never breaks log call sites.
- **`_in_span` takes an open span, or an ended one not yet encoded.** Any other handle is `MICROTEL_LEAF_ERR_STATE`: nothing is stored or counted.
- **The span's ids are copied** at emit (24 bytes per record): the span may be encoded and released before the record is.
- **Correlation is explicit.** The leaf has no "current span": it has no threads and no context (§1.1).
- **Copied at emit:** the body (after truncation, §3.2) and the attributes' keys and string values, so a caller may pass stack strings.

### 3.2 Body size and the caller's buffer

- **A body longer than `max_body_bytes` is truncated on a UTF-8 boundary**, table-free:
  - start with `cut = max_body_bytes`;
  - while `cut > 0`, `body[cut]` is a continuation byte (`(b & 0xC0) == 0x80`), and fewer than three bytes have been stepped back, decrement `cut`;
  - if the step-back stopped on a lead byte, it was the start of the character that did not fit, so the record keeps `body[0..cut)`.

  The leaf therefore never splits a character, and never emits a partial one the concentrator would reject as invalid UTF-8 (§2.3).
  - If it stopped anywhere else, the body is not valid UTF-8 there, and the record keeps all `max_body_bytes` bytes. Stepping back would gain nothing, and could split a complete character that a stray continuation byte follows.
  - This is not validation: a body that was already invalid stays invalid.
  - Each truncation counts `truncated_bodies`, once its record is stored: a record that is refused counts only as dropped.
- **`attach` rejects a buffer that cannot hold one record with a body of `max_body_bytes`** (`MICROTEL_LEAF_ERR_NO_SPACE`), so a configuration that can never log fails at attach, not silently. The minimum is the buffer's 20-byte header, a 24-byte record header, 24 bytes of ids when traces are compiled in, and `max_body_bytes`. Attributes are not part of it: a record need have none, their keys and strings have no bound, and a generous `max_attributes_per_log` must not reject a buffer that can log.

### 3.3 When the buffer is full

Records are immutable once emitted, so the log buffer is append-only (§1.2): a record is appended, and a successful logs encode empties the buffer. No compaction is needed.

**When a record does not fit, the new record is dropped** and counted in `dropped_logs`, as a span is refused at start. Severity filtering below `min_severity` is not a drop and is not counted.

*Alternative considered:* evict the oldest record (a ring), on the view that the latest logs matter most. It needs ring wrap-around in both backends' cursors and makes a payload's contents depend on timing; and a crash loses an MCU's RAM buffer either way. *Decided* against (§8 Q6).

---

## 4. Concentrator

### 4.1 Ingest per signal

| | Metrics | Logs |
|---|---|---|
| decoder | `IOtlpMetricsDecoder` (new internal interface), upb, in `src/wire/encoder/` | `IOtlpLogsDecoder` (new), same |
| envelope | `IngestRequest::signal`, the payload's `microtel.leaf.signal`, and the decoded request type must all agree; any disagreement is `Malformed` | same |
| validation (whole payload, as §3.4) | at least one ResourceMetrics, each checked before any is accepted; from a leaf: proto 2, exactly one ResourceMetrics, Sum, Gauge and Histogram only, cumulative, `start <= time`, histogram bucket count = bounds + 1 | proto 2; severity 0–24; `trace_id` empty or 16 bytes, `span_id` empty or 8; at least one record or a positive `dropped_logs`; from a leaf: one ResourceLogs, and every body a string; the notes below say what else a full node may send |
| sequence and boot | §4.3 | §4.3 |
| Resource | §4.4, unchanged; every `microtel.leaf.*` key stripped | same |
| time | `time_unix_nano` by the leaf's mode; `start_time_unix_nano` from the per-boot cache (§4.3) | `time_unix_nano` by the leaf's mode; `observed_time_unix_nano` = receipt. A full node's times are its own (ICP 0036), and only an unset observed time becomes the receipt time |
| limits | point attributes are never truncated or dropped, which would merge two series: an attribute `AttributeValue` cannot hold makes the payload `Malformed`; `max_metric_points_per_payload` bounds the payload | the Provider's log limit, 128 attributes per record (`LogAttributeLimit`); there is no body limit; `max_log_records_per_payload` |
| into | the leaf metrics queue (§4.2), drained by a composite producer on the reader's next collection; never re-aggregated, no temporality applied | the `BatchLogRecordProcessor` queue, with the leaf's Resource (below) |
| when the signal is not configured on the Provider | `IngestStatus::Disabled` | `IngestStatus::Disabled` |

- **A full node may send several ResourceMetrics.** Its exporter joins a drain into one request with one ResourceMetrics per batch: per meter scope or, from a chained concentrator, per leaf (ICP 0054). None may carry a `microtel.leaf.*` key: an empty payload, or one with a leaf's ResourceMetrics among several, is `Malformed`. They stay one payload, which the queue (§4.2) takes whole or not at all.
- **`max_metric_points_per_payload` bounds two numbers**: the points across the whole payload, and its ResourceMetrics. An empty ResourceMetrics is two bytes on the wire but far more decoded, so the count is checked before any is stored; over it is `TooLarge`. Metrics with no point (an idle instrument's) and scopes left with none are checked but not stored, so points bound those. An idle meter scope still sends a ResourceMetrics, so the limit must also exceed the number of meter scopes a node uses.
- **Out of memory.** A payload the concentrator has no memory for is counted in `payloads_out_of_memory` and nowhere else (but for a resolver answer's keys over the Resource budget, counted when the leaf's settings are resolved), and leaves the leaf's sequence unchanged, so the same payload handed in again is accepted. That holds until it reaches the queue: one the queue has no memory for is dropped and counted `queue_full`, and a leaf's is then a duplicate if handed in again.
- **To keep a chained concentrator's leaves apart**, set `leaf_id_attribute = ""` on the receiving side: by default one id is written over every ResourceMetrics, and series of two leaves can merge ([`leaf-concentrator-design.md`](leaf-concentrator-design.md) §4.1).
- **From a sender configured `unix`** (a full node, ICP 0036), any valid point type is forwarded, exponential histograms included. `Summary` points are dropped and counted, and so are histogram and exponential-histogram points with no `sum`, which `HistogramPoint` cannot hold; the rest of the payload is forwarded. A leaf always sends a histogram's `sum`, so from a leaf a point without one makes the payload `Malformed`.
- **Logs from a full node** (settled with #570, PR 6b):
  - **Several ResourceLogs**, up to `max_log_records_per_payload` of them and all without a leaf header: a concentrator joins its leaves' batches into one request ([ICP 0036](icps/0036-custom-export-transport.md) puts it on the wire as a full node's). A payload that mixes headers, or has a leaf's ResourceLogs beside another, is `Malformed`.
  - **Every record has a time or an observed time**, or the payload is `Malformed`. No field of a Span or a Metric can fill either, so this is what tells a request of another signal apart when nothing is declared. OTLP itself allows such a record; the SDK always stamps the observed time.
  - **A body `LogRecord` cannot hold** (a `kvlist_value`, or an array that is nested, mixed or of bytes) drops its record, counted in `IngestResult::log_records_dropped`, as a `Summary` point is. The record still has to pass every other rule.
  - **What is lost on the way:** `flags` above the low eight bits; `flags` and `span_id` of a record with no `trace_id`; a `bytes_value` body becomes a hex string; a body of `false` is exported as no body, which is what the encoder takes it for; `schema_url` and the scope's attributes. A record with a `trace_id` and no `span_id` is exported with an all-zero one.
- **An empty AnyValue body is no body**, as an absent one is, since OTLP calls it "empty". A full node's record is kept without one; a leaf always sends a string, so from a leaf either is `Malformed`.
- **`truncated_bodies`** of an accepted payload is added to `LeafReceiverStats::leaf_truncated_bodies` (ICP 0050 Decision 7), not to `leaf_reported_drops`: the records are delivered.
- **`max_log_records_per_payload` bounds two numbers**, as the metrics limit does: the records across the whole payload, skipped ones included, and its ResourceLogs, checked before any is stored. A ScopeLogs with no record kept is not stored.
- **Out of memory, for logs too:** a payload there is no memory for hands nothing on, counts as nothing else and uses no sequence number, so it may be handed in again.
- **The decode-arena factor** (§3.7) is re-measured per schema against the new golden vectors and fuzz corpora, and pinned by each decoder's test. Logs need their own: a record costs upb about 200 bytes however small it is, and a leaf's smallest is six, so the cap adds 256 bytes for each record the payload may hold to the shared 16 × `max_payload_bytes` + 16 KiB ([measurements](bench-results/concentrator-logs.md)).

**Leaf logs carry their own Resource.** Today `ILogRecordProcessor::OnEmit(LogRecord&&, const InstrumentationScope&)` takes no Resource, `LogRecord` has no Resource field, and `BatchLogRecordProcessor` stamps every batch with the Provider's one Resource. Leaf spans have no such problem, because a span carries its Resource. So:

- **The interface is internal.** `ILogRecordProcessor` is in `include/microtel/internal/`, which no public header includes. It is installed, but outside the supported API (ICP 0020 Decision 2), so this changes no public API or ABI.
- **It gains an overload** (ICP 0050 Decision 6):

  ```cpp
  virtual void OnEmit(LogRecord&& record, const InstrumentationScope& scope,
                      std::shared_ptr<const Resource> resource) noexcept;
  ```

  - Its default implementation forwards to the two-argument `OnEmit`, so `SimpleLogRecordProcessor` and test fakes are unchanged.
  - `BatchLogRecordProcessor` overrides it.
  - Only `LeafReceiver` calls it, and only as a fallback. It prefers `BatchLogRecordProcessor::Enqueue`, which takes the same arguments and returns whether the record was queued, so `IngestResult` can count accepted and dropped logs. Spans work the same way (`BatchSpanProcessor::Enqueue`).
- **SDK logging keeps a zero-refcount fast path:**
  - `BatchLogRecordProcessor`'s queued item (`QueuedLog`) gains a `std::shared_ptr<const Resource> resource` member.
  - `Logger::Emit` still calls the two-argument `OnEmit`, which leaves that member empty. Building and moving an empty `shared_ptr` performs no atomic operation, so the caller's hot path does no refcount work. One case is outside that: under `DropOldest` (not the default), an SDK record that evicts a leaf's record releases that record's reference on the caller's thread, after the queue's lock is released. When a lowered `max_queue_size` makes one record evict several, only the last of them is destroyed off the lock.
  - The worker substitutes the Provider's Resource for an empty one when it groups the drained records by `(Resource, InstrumentationScope)`. Before PR 6a it grouped by scope alone; it now uses the span processor's group index, which compares a Resource by pointer.
- **The processor is built with the Provider** when a leaf receiver, a log exporter and the logs decoder are all there, not by the first `GetLogger`: a concentrator may have no logger of its own, and `SetBatchOptions` and the destructor must see the processor from the start. The receiver shares its ownership, so it may outlive the Provider.
- **Leaf batches leave through their own exporter**, joined into few requests ([ICP 0056](icps/0056-leaf-log-requests-join.md)).
- **Gate:** PR 6a merges only if `hot-loop-logs` shows no regression in microtel's emit p50 against its base, on a quiet host.

### 4.2 The leaf metrics queue

`PeriodicExportingMetricReader` takes exactly one `IMetricProducer&`.
- **The composite producer.** When a `LeafReceiver` and a metric exporter are configured, the Provider builds its reader at construction, not on the first `GetMeter`, and gives it a new `CompositeMetricProducer`. It implements `IMetricProducer` and, on each `Collect`, returns the SDK producer's batches followed by the leaf queue's. This is additive: no interface changes.
- **No temporality conversion.** `CollectRequest::selector` applies to the SDK producer only. Leaf points keep the temporality they arrived with (ICP 0050 Decision 6).

**The queue between collections.** Leaves typically send faster than the reader collects (default every 60 s).

| Payload | Held as | Replaced by |
|---|---|---|
| from a leaf (`proto = 2`, cumulative) | **one snapshot per (leaf, boot epoch)**: the payload's decoded points | a newer accepted payload of the same leaf and epoch (§4.3), which supersedes it completely (cumulative values, and gauges' last value) |
| from a full node (`unix`, ICP 0036) | **FIFO**, one entry per payload | never: its points may be delta and are kept in order |

- **Why one snapshot per leaf is lossless.** A leaf's series are never released and every payload carries all of them, so a later payload of the same boot contains every series of an earlier one.
- **A reboot keeps the old snapshot.** The previous epoch's last snapshot stays until the next collection drains it, so the increments before the reboot are not lost. That makes at most two snapshots per leaf: a third boot before the next collection drops the oldest one, counted `queue_full`.
- **An evicted leaf's late payload.** A payload accepted by a leaf-table entry that was evicted before it reached the queue is refused, counted `queue_full`, as is one of an entry older than the newest already offered: held, it would be exported after the leaf's next entry's. The queue remembers an evicted leaf for that, and forgets such memories first when it holds twice `max_leaves` leaves; it never forgets a live leaf's sequence.
- **A payload overtaken on its way to the queue** (two `Ingest` calls of one leaf racing) is superseded, whether the newer one is still held or was already drained, so a cumulative value never goes backwards at the collector.
- **Cap.** `max_queued_leaf_metric_points` (default 8192) bounds the points held across all snapshots and FIFO entries. Replacing a snapshot frees its points first.
  - A payload that still does not fit is dropped whole. Its points are counted `queue_full` (unit: points) and in `IngestResult::metric_points_dropped`.
  - Snapshots are also bounded by `2 × max_leaves`. Evicting a leaf (§4.5) drops its undrained snapshots, counted the same way.
- **Drain.** Every `Collect` drains the whole queue into one `MetricBatchHandle` per leaf Resource, and one per scope of each ResourceMetrics in a full-node payload, under that ResourceMetrics' own Resource. That includes the periodic tick, the collection `ForceFlush` runs, and the final collection `Shutdown` runs, so `ForceFlush()` and `Shutdown()` export everything accepted before the call.
  - The metric exporter joins each drain into one request, up to 512 points, in queue order ([`leaf-concentrator-design.md`](leaf-concentrator-design.md) §3.6.1, metrics), so a collection of a fleet is a few requests, not one per leaf.
  - After `Shutdown` begins, `Ingest` returns `ShutDown` and is counted in `payloads_post_shutdown` (ICP 0035), and the queue is closed before the final collection, so nothing enters it after the final drain: an `Ingest` already past the first check has its points counted `post_shutdown`.

### 4.3 Sequence numbers, reboots and reordering

The concentrator keeps, in each leaf-table entry (§4.5):
- a **boot epoch**: a counter that increments each time it decides the leaf rebooted;
- the current `boot_id` and one `prev_boot_id` slot, the `boot_id` it replaced;
- the highest uptime seen;
- per signal (metrics, logs): the highest `seq` accepted and whether `seq = 1` has been seen this epoch;
- for logs, a `uint64_t` bitmask over the `W` sequence numbers below the highest: bit `i` is set when `highest − 1 − i` was accepted, and the mask shifts as the highest advances. Fixed O(1) state per leaf;
- the cached metrics start (below).

The reorder window is `W = 64` payloads, a constant.

**A reboot is decided, before anything else, when any of these hold:**

| Trigger | When it applies |
|---|---|
| `microtel.leaf.boot_id` is present, non-zero, and differs from both the current one and `prev_boot_id` | always; the strongest signal, and when present the only one |
| the payload's `seq` is 1, `seq = 1` was already accepted for this signal this epoch, and it is not an exact duplicate (same `encode_time`) | no `boot_id` |
| `seq < highest − W` for this signal | no `boot_id`: the new boot's payload 1 was lost or late |
| the uptime (`encode_time` in boot-relative mode, or concentrator-stamped with a clock) is more than 60 s below the highest seen | no `boot_id` |

**A reboot is a property of the leaf, not of one signal.** It increments the epoch and resets every signal's sequence state and the cached start. It is counted once in `leaf_restarts`. A trace payload carrying a new `boot_id` is a reboot too. The payload that triggered it is then handled as the first of the new epoch.

**Without a `boot_id`, two delivery faults read as a reboot.** A leaf that sends one has neither:
- **A repeated `seq = 1` from a leaf that also has no clock.** There is no `encode_time` to tell the copy from a new boot's first payload, so a retransmitted one is accepted again, and a logs payload's records are exported twice.
- **A payload more than 60 s of uptime behind the newest one,** of either signal. The uptime trigger comes before the window, so this holds even when its `seq` is inside it. The leaf's metrics state is reset with the rest: its sequence and its cached start.

**A delayed payload from the previous boot is stale, not a reboot.** A payload of any signal whose `boot_id` equals `prev_boot_id` arrived after the leaf had already moved to its new boot. It does not trigger a reboot back, and it changes no state, the cached Resource included for metrics and logs:
- **metrics and logs** are dropped and counted in `payloads_stale`. Metrics are older cumulative values; logs can no longer be checked against the previous boot's window, which was reset, so dropping them keeps "accepted once";
- **traces** are forwarded as before, since they carry no sequence state.

Only one previous boot is remembered. A payload from two boots back looks like a new boot, the case the slot does not cover; a leaf must also never reuse its previous boot's `boot_id`.

**Otherwise, the payload's `seq` against the signal's highest:**

| Case | Metrics | Logs |
|---|---|---|
| `seq > highest` | accepted; the gap `seq − highest − 1` is added to `payloads_lost` | same |
| `seq == highest` | duplicate: dropped, `payloads_duplicate` | same |
| `highest − W ≤ seq < highest` | late: dropped, `payloads_stale` (its cumulative values are older than what was already accepted) | accepted unless its bit in the window is set (then a duplicate); `payloads_lost` decreases by one, if the payload was counted in it: the gap below a leaf's first payload seen never was |
| `seq < highest − W`, with a `boot_id` (without one it is a reboot) | late, as above | dropped, `payloads_stale`: it cannot be told from a duplicate |

Late payloads never re-anchor anything. An accepted late logs payload is corrected with the leaf's boot-relative anchor as it stands, and adds no sample to it. A refused payload changes none of the state above, and its Resource is not cached. It is still a sighting of the leaf: it restarts the leaf's idle timeout, and counts in `leaf_id_conflicts` if it declares another id.

**The start time** (ICP 0050 Decision 2) is computed from the first accepted metrics payload of each epoch, and cached until the epoch ends. The payload carries the attach time `A` and the encode time `E` on the leaf's clock, so `Δ = E − A` is the time since attach:

| Mode | `start_time_unix_nano` | Survives a lost `seq = 1` | Survives a concentrator restart |
|---|---|---|---|
| sync-relative (synced) | `encode_time − Δ`; `encode_time` is already Unix | yes | yes, exactly |
| boot-relative | `arrival − Δ`: the arrival time minus the leaf's uptime since attach | yes | yes, within the link latency of the first payload after the restart |
| concentrator-stamped, with a clock | `arrival − Δ` | yes | same |
| concentrator-stamped, no clock | `arrival` of the first accepted payload | **no** | **no** |

- **Accepted limitation.** In the last row the start is only as good as the first payload the concentrator saw. If it was lost, or the concentrator restarted (its leaf table is soft state), the start moves, and a backend may read that as a counter reset. A leaf that wants stable cumulative metrics has a clock; `leaf/README.md` says so.
- **No more `start == time` spikes.** `start_time_unix_nano` never equals `time_unix_nano` except when the payload was encoded at the attach instant. The start is reconstructed from `Δ` on any payload, not from a `seq = 1` that may be lost.
- **Pre-sync payloads.** A sync-relative leaf that has not synced is sent as concentrator-stamped (the leaf already does this for spans, `leaf_core.c`). Its start is cached then and is not moved by a later sync.
- **Eviction** of the leaf-table entry (§4.5) loses all of this. The next payload starts a new epoch, counted `metric_starts_remapped`, so `max_leaves` should exceed the fleet.

### 4.4 Counters

- Payload-level failures reuse `leaf_payload_malformed`, `leaf_payload_too_large` and `leaf_unknown`, whose unit is payloads of any signal (`error-model.md` §3 says so).
- A full leaf metrics queue drops points, counted `queue_full` (unit: points); a full log queue, `queue_full` as today.
- `IngestResult` gains `metric_points_accepted`, `metric_points_dropped`, `log_records_accepted` and `log_records_dropped`.
- `LeafReceiverStats` gains `payloads_lost` (sequence gaps), `payloads_duplicate`, `payloads_stale`, `leaf_restarts` (boots seen), `metric_starts_remapped` (cache lost to eviction), `leaf_truncated_bodies` (log bodies cut on the leaf), and per-signal `payloads_accepted`.
- No new `DropReason`: payloads lost on the link were never microtel's to drop.

---

## 5. Footprint

**Re-estimated for `wire`, on Cortex-M0+, from the v1.4.0 code.**
- **The trace-only baseline is measured:** 6,629 bytes of flash and an 808-byte worst-case encode stack ([`leaf-footprint.md`](bench-results/leaf-footprint.md)).
- **The rest are estimates.** They come from per-function sizes of today's `leaf_core.c` and `backend_wire.c` at `-Os`. Before link-time garbage collection, those two are 6,694 and 1,411 bytes, and about 3 KB of the core is trace-only.
- **Each profile's probe:** one span with one attribute; three instruments with one series each (four with a 4-bound histogram); two log records with 32-byte bodies.

| Profile | Flash, `wire`, M0+ (est.) | Caller RAM (est.) | Encode stack, M0+ (est.) | **Budget** (flash / caller RAM) |
|---|---:|---:|---:|---|
| traces only | 6,629 (measured) | 512 | 808 (measured) | **≤ 6,700 / 512**: a gate from PR 1 (ICP 0049 promises no change) |
| metrics only (counter, up-down, gauge) | 4,800–5,400 | 512–640 | about 800 | **≤ 6,000 / 640** |
| metrics only, with histogram | 5,800–6,400; 5,918 measured (no soft float) | 640–768 | about 800 | **≤ 7,000 / 768** |
| logs only | 4,300–4,700; 3,927 measured | 512–640; 480 measured | about 750; 616 measured | **≤ 5,500 / 640** |
| all on, histogram included | 10,400–11,500; 12,490 measured | 1,280; 1,000 measured | about 850; 904 measured | **≤ 12,500 / 1,536** |

- **Caller RAM** is `microtel_leaf_t` (256 bytes) plus each signal's buffer as the probe sizes it.
- **What a leaf with several signals shares.** The attribute set (metrics with logs), the payload header and the wire backend's request writer have one copy there. A leaf with one signal compiles each into its one user instead, because a call into another file, or through a pointer, costs it flash and stack: so its size is what it was before the signals shared anything.
- **Record-call stack.** The append-only path (§1.2) has no compaction, so a metrics or log record call should use less stack than `span_set_attribute` (528 bytes static on M0+). Each PR measures it.
- **No `__aeabi_l2d`.** The int64-to-double conversion (histograms only) was estimated at 300–500 bytes on M0+. PR 3 measured libgcc's at 3,540 (9,300 bytes for the histogram profile), so the leaf converts in integer arithmetic instead (132 bytes) and links no soft-float routine: the profile measures 5,918 bytes, 1,252 more than without the kind (4,666), with 592 of caller RAM ([`leaf-footprint.md`](bench-results/leaf-footprint.md)).
- **The upb backend's** budgets per profile on Cortex-M4 are set from PR 2's and PR 5's first measurements. Trace-only upb is 14,284 bytes today.
- **The 7,500-byte target is trace-only.** ICP 0051's `wire` target on Cortex-M0+ (roadmap §6, a gate from v2.1) applies to traces only. "All on" exceeds it, and its budget says so.
- **Targets, not gates.** Budgets are checked by the `leaf-footprint` job per profile and are targets until v2.1, as the trace target is today. The trace-only budget is the exception: it is a gate from PR 1.

---

## 6. Test plan

**Four profiles, end to end, on every PR**, each with both backends:

| Check | traces only | metrics only (all kinds) | logs only | all on |
|---|:-:|:-:|:-:|:-:|
| leaf unit tests | ✓ | ✓ | ✓ | ✓ |
| golden vectors and byte identity (§7.2), `leaf_backend_diff_fuzz` per signal | ✓ | ✓ | ✓ | ✓ |
| ingest fuzz targets (`leaf_ingest_fuzz` and one per new decoder) in `fuzz.yml` and `corpus-check` | ✓ | ✓ | ✓ | ✓ |
| collector conformance: leaf → in-memory link → concentrator → pinned collector, both protocols, per backend | ✓ | ✓ | ✓ | ✓ |
| Cortex-M0+ and Cortex-M4 under QEMU (`leaf-target`) | ✓ | ✓ | ✓ | ✓ |
| footprint (`leaf-footprint`), per target and backend | ✓ | ✓ | ✓ | ✓ |

**The QEMU board's 16 KiB of RAM.** The Cortex-M0 board (micro:bit) has 16 KiB of RAM, and the trace runner already uses most of it. An all-on runner does not fit, so on that board the all-on profile is three runners, one per signal, each linked with the whole leaf, and each leaves the 4,608 bytes of stack its linker script requires.

**A covering compile matrix, not every combination.** A new compile-only job, `leaf-config-matrix`, builds each configuration below, and nine more pairings of kinds and signals (`ci/scripts/leaf-config-matrix.sh`), with both backends: 34 builds, `-std=c11 -pedantic-errors -Werror` on the host compiler. Each is linked against a probe that calls every enabled function.

| # | Traces | Metrics kinds | Logs |
|---|:-:|---|:-:|
| 1 | ✓ | — | — |
| 2 | — | counter, up-down, gauge (the default) | — |
| 3 | — | all four, histogram included | — |
| 4 | — | counter only | — |
| 5 | — | histogram only | — |
| 6 | — | — | ✓ |
| 7 | ✓ | default | ✓ (`_in_span`) |
| 8 | ✓ | all four | ✓ |

Together these switch each kind on alone and off alone, each signal off on its own, and pair each signal with every other.

**Negative compile tests.** Each build must fail, with the expected message:
- no signal selected (all off);
- `MICROTEL_LEAF_METRIC_HISTOGRAM=1` with `MICROTEL_LEAF_METRICS=0`;
- metrics on with every kind off;
- a switch set to `2`;
- a call to a disabled function (the undeclared-identifier message names the switch).

**Trace-only invariance, from PR 1:**
- the golden vectors are unchanged;
- the trace-only build's global symbols are exactly v1.4.0's (`symbol-scan` against a committed list);
- the trace-only footprint and static stack are within their gate.

**Alignment and attributes:**
- the M0+ QEMU runner uses odd-length keys and string values and buffers at offsets 1 to 3 (§1.2);
- unit tests cover order-insensitive series matching, duplicate keys (last wins; `{a, a}` never matches `{a, b}`), and too many attributes after deduplication.

**Collector conformance for logs** landed with their ingest, in PR 6b: `leaf_logs_e2e_test.cpp`, for the logs-only and all-on profiles.

**UTF-8 truncation:** one-, two-, three- and four-byte characters straddling `max_body_bytes`, and an already-invalid body left as it is.

**Concentrator tests, per signal:**
- decoder unit tests and the arena cap;
- validation: every rule in §4.1 rejects;
- **envelope mismatch:** `IngestRequest::signal`, `microtel.leaf.signal` and the decoded request type disagreeing, in every combination, each `Malformed`. The new fuzz targets in PRs 4a and 6b mutate the signal key and the request type independently;
- per-boot start caching: stable across 100 payloads in each time mode, re-mapped on each reboot trigger of §4.3, counted on eviction;
- sequence handling: one lost payload counts one; duplicates and late payloads within `W` are handled as §4.3 says, and never re-anchor; a late logs payload is accepted once;
- **boot flip-flop:** after a `boot_id` change, a delayed payload of each signal carrying the previous `boot_id` is stale (metrics and logs dropped, traces forwarded), and neither `leaf_restarts` nor the cached start moves;
- a lost metrics payload is repaired by the next: the collector sees the right cumulative value;
- the leaf metrics queue: one snapshot per leaf replaced by newer payloads, the pre-reboot snapshot kept, FIFO for full nodes, the cap and its counts, and the drain on every collection, `ForceFlush` and `Shutdown`;
- logs share the log queue and its limits, each leaf's records exported under that leaf's Resource;
- **hot path:** `Logger::Emit` performs no `shared_ptr` refcount operation. A TSAN run and the `hot-loop-logs` gate cover PR 6a (§4.1).

---

## 7. Implementation PRs, in order

Each lands as its own PR with its acceptance tests and a footprint measurement. Metrics (PRs 1–4b) are implemented before logs (PRs 5–6b), and both ship in v1.5.

0. **This design and ICPs 0049 and 0050, signed off.** No code.
1. **Shared-core split, traces made optional** (#565): §1.1's file split, the append-only region, `leaf_config.h`, the switches and their errors, the disabled-function macros, `microtel_leaf_features()`, the per-signal backend contract (§1.4), the `leaf-config-matrix` job and the negative compile tests, and the four-profile plumbing in the footprint and target jobs.
   - *Accepts when:* the trace-only golden vectors, symbols, footprint and static stack are unchanged; a no-signal build fails with its message; the matrix compiles.
2. **Metrics: counter, up-down counter, gauge** (#566): the leaf API, the series table on the append-only region, attribute matching and deduplication, both backends (the wire metrics encoder and upb metrics generation), golden vectors, the new reserved attributes and the sequence number, the appended counters, unit and QEMU tests, and the metrics-only footprint.
3. **Histogram** (#567): integer bounds, bucket search, single-pass packed encoding in both backends, golden vectors, the int64-to-double conversion measured with and without the kind (libgcc's `__aeabi_l2d`, 3,540 bytes on M0+, replaced by an integer-only conversion: no soft float linked), and the kind-off compile check.
4. **Concentrator metrics ingest** (#568), in two PRs:
   - **4a:** `IngestRequest::signal`, the metrics decoder, envelope and payload validation, the leaf-table sequence and boot state with the start cache (§4.3), stats, config keys, and a fuzz target including envelope mismatches.
   - **4b:** the composite producer and the leaf metrics queue (§4.2), and collector conformance per backend and protocol, including the lost-payload repair test.
5. **Logs** (#569): the leaf API and severity enum, the log buffer on the append-only region, table-free UTF-8 truncation, `_in_span`, both backends, golden vectors, unit and QEMU tests, and the logs-only and all-on footprints.
6. **Concentrator logs ingest** (#570), in two PRs:
   - **6a:** the `ILogRecordProcessor` overload and `BatchLogRecordProcessor`'s per-record Resource with the empty fast path (§4.1). Gated on `hot-loop-logs` showing no regression, plus a TSAN run.
   - **6b:** the logs decoder and validation, observed time, sequence handling for logs, stats, a fuzz target including envelope mismatches, and collector conformance per backend and protocol.

---

## 8. Decisions on the review questions

Signed off with this design; each was a question in the first draft.

- **Q1. Release split.** *Decided:* metrics and logs both ship in v1.5 ([ICP 0053](icps/0053-control-plane-on-ice-v1.5-is-adoption.md)), metrics implemented first.
- **Q2. Reverse §6.4?** *Decided:* yes. Cumulative since boot, with a start cached per boot and a sequence number (§2.2 question 9, ICP 0050).
- **Q3. Borrow the instrument table** instead of copying it. *Decided:* borrow (§2.1), an exception to §1.4's copy rule. Record-call attributes are copied.
- **Q4. Integer-only counters and histograms.** *Decided:* yes for v1.5; `double` gauges only. A `double` variant can be added later behind its own function.
- **Q5. Kind defaults.** *Decided:* counter, up-down counter and gauge on, histogram off, when `MICROTEL_LEAF_METRICS=1`.
- **Q6. Log buffer full.** *Decided:* drop the newest record (§3.3).
- **Q7. Self-describing payloads.** *Decided:* `microtel.leaf.signal` on the wire and `IngestRequest::signal`, with the decoded request type, all three agreeing or `Malformed`.
- **Q8. Budgets.** *Decided:* §5's `wire` budgets, re-baselined for v1.4.0. The trace-only gate is ≤ 6,700 bytes on Cortex-M0+, and "all on" may exceed the trace-only 7,500-byte target.
- **Q9. upb source builds.** *Decided:* for the upb backend, the "not linked" guarantee relies on static-archive object selection or `--gc-sections`, not on per-signal generated archives.
- **Q10. Leaf metrics stay cumulative** whatever the concentrator Provider's temporality preference. *Decided:* yes. Converting would need per-series state, which §4.5 exists to prevent.
