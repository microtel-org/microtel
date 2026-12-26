# Developing microtel-leaf

For contributors working on `leaf/` itself: its sources, the backend contract,
tests, and the CI jobs that check it. Using the leaf in firmware is covered in
[`README.md`](README.md). The project-wide rules are in
[`CONTRIBUTING.md`](../.github/CONTRIBUTING.md).

Design: [`docs/leaf-concentrator-design.md`](../docs/leaf-concentrator-design.md)
§1 (API) and §2 (backends); metrics and the per-signal split:
[`docs/leaf-metrics-logs-design.md`](../docs/leaf-metrics-logs-design.md).

## Files

| File | What it is |
|---|---|
| `include/microtel/leaf.h` | the public header; valid C11 and C++ |
| `include/microtel/leaf_config.h` | the signal and metric-kind switches, their defaults and errors, `MICROTEL_LEAF_FEATURES` ([design](../docs/leaf-metrics-logs-design.md) §1.3) |
| `src/leaf_core.h` | what the core's files share: the state in `microtel_leaf_t`, cross-file helpers, the sinks; not installed |
| `src/leaf_core.c` | always: size guards, version and features, config, init / free, the Resource and scope, attribute packing |
| `src/leaf_time.c` | always: the clock, `clock_sync`, a payload's time mode and encode time |
| `src/leaf_payload.c` | always: the payload header of every signal's batch (reserved attributes, Resource cursor) and size bounds |
| `src/leaf_region.c` | metrics or logs: the append-only region, which holds the Resource and scope without traces |
| `src/leaf_attr_set.h` | metrics or logs: a record call's attribute set (validation, deduplication, packing) |
| `src/leaf_arena.h`, `src/leaf_arena.c` | traces: the record buffer's span table, chunk heap and compaction |
| `src/leaf_trace.c` | traces: the span API, ids, chunk lists, the trace batch cursors and the trace encode |
| `src/leaf_metrics.c` | metrics: attach, the series table on the append-only region, attribute matching and deduplication, the metric cursors and the metrics encode |
| `src/leaf_metrics_histogram.c` | the histogram kind: bounds validation, the integer bucket search, a series' aggregate (min, max, bucket counts) and the encode-time int64 / uint64 to double conversion, in integer arithmetic (the leaf does no floating point) |
| `src/leaf_logs.c` | logs: attach, the log buffer on the append-only region, body truncation, the log cursors and the logs encode |
| `src/leaf_internal.h` | the core / backend contract (§2.2), with a batch type per signal ([design](../docs/leaf-metrics-logs-design.md) §1.4); not installed |
| `src/backend_upb.h`, `src/backend_upb.c` | the upb backend's shared part: arena, KeyValue, Resource, scope, delivery. Only the upb backend's files include upb headers |
| `src/backend_upb_trace.c` | traces: the upb ExportTraceServiceRequest |
| `src/backend_upb_metrics.c` | metrics: the upb ExportMetricsServiceRequest |
| `src/backend_upb_logs.c` | logs: the upb ExportLogsServiceRequest |
| `src/backend_wire.h`, `src/backend_wire.c` | the wire backend's shared part (the default, [ICP 0051](../docs/icps/0051-leaf-wire-encoder-backend.md)): field writers and every attribute list; includes no third-party header |
| `src/backend_wire_trace.c` | traces: the wire ExportTraceServiceRequest |
| `src/backend_wire_metrics.c` | metrics: the wire ExportMetricsServiceRequest |
| `src/backend_wire_logs.c` | logs: the wire ExportLogsServiceRequest |

Each `.c` file is guarded by its signal's switch and compiles to nothing when
it is off, so every build compiles all of them ([ICP 0049](../docs/icps/0049-leaf-metrics-logs-scope-and-build-selection.md)
Decision 3). A signal's code reaches a call in another file only through a
`microtel_leaf_internal_` function. Splitting a hot helper across files costs
Cortex-M0+ flash, which the trace-only gate (≤ 6,700 bytes) watches: the
helpers each signal calls once stay `static inline` in the headers. What several
signals need takes one of two forms by the switches, from one source: a single
shared copy in a leaf with several of them (the all-on flash budget), compiled
into its one user otherwise (the single-signal ones). These are
`leaf_attr_set.h`, the wire backend's request writer (`WIRE_REQUEST` in
`backend_wire.h`) and the trace payload header in `leaf_payload.c`.
| `.clang-tidy` | the C static-analysis profile (§7.8) |

Both backends produce the same bytes for the same spans, metrics and logs (§2.3). The wire
backend sizes each message arithmetically and writes it in one flat,
non-recursive pass; it allocates nothing, streams a field at a time, and on a
buffer too small it writes nothing. The upb backend builds the payload in an
arena and calls `write` once. A change to the backend contract or the trace
message shape touches both backend files; the diff test catches one that is
missed. (nanopb was a third backend until phase 2.8, ICP 0051 Decision 7.)

## Test-only builds

With tests or fuzz harnesses on, the in-tree build also compiles test-only
archives that are never installed: the leaf with each other backend
(`microtel_leaf_upb` or `microtel_leaf_wire`), `microtel_leaf_dual`,
which links both behind a run-time switch
(`tests/leaf/dual/`) and is built with every signal and metric kind
whatever the configured switches, `microtel_leaf_no_traces`, the core with
`MICROTEL_LEAF_TRACES=0` and `MICROTEL_LEAF_METRICS=1`,
`microtel_leaf_metrics_wire` and `microtel_leaf_metrics_upb`, the metrics-only
profile with each backend, `microtel_leaf_metrics_histogram_wire` and
`_upb`, the same with the histogram kind, `microtel_leaf_logs_wire` and `_upb`,
the logs-only profile, and `microtel_leaf_all_on_wire` and `_upb`, every
signal. The in-tree tests use traces, so the in-tree build
refuses `MICROTEL_LEAF_TRACES=OFF` with tests on.

## Tests

`tests/unit/leaf/`: `microtel_leaf_upb_test` and `microtel_leaf_wire_test`
build from the same sources, one per backend: the C
API through the public header, every payload decoded with upb, plus the golden
vectors in `tests/leaf/vectors/`, which each must reproduce byte for byte.
`microtel_leaf_backend_diff_test` links `microtel_leaf_dual` and compares the
two backends' bytes (`wire == upb`) on the golden vectors and on
2,000 random builder programs; `tests/fuzz/leaf_backend_diff_fuzz` does the
same on fuzzed ones.
Regenerate the vectors after an intended wire change with
`MICROTEL_LEAF_WRITE_VECTORS=1 build/tests/unit/leaf/microtel_leaf_upb_test`.
`ci/scripts/symbol-scan.sh` checks the archives: no C++ runtime symbols,
every global starts with `microtel_leaf_`, a wire leaf references no heap
allocator, and a leaf with traces defines exactly v1.4.0's public globals
(`ci/scripts/leaf-public-symbols.txt`) plus `microtel_leaf_features`.
`microtel_leaf_encoder_nanopb_rejected` checks that
`MICROTEL_LEAF_ENCODER=nanopb` fails to configure and names `wire`.
`microtel_leaf_no_traces_test` links `microtel_leaf_no_traces`: no random
source, the Resource and scope at the start of the record buffer, and the
feature mask.

Metrics: `microtel_leaf_metrics_upb_test` and `microtel_leaf_metrics_wire_test`
run `leaf_metrics_test.cpp` against the metrics-only profile, and
`microtel_leaf_metrics_dual_test` against traces with metrics (for the
counters each signal's encode resets): each kind's aggregation, attribute
matching and deduplication, the caps and a full table, the reserved keys,
`seq`, cumulative values and a failed encode consuming nothing, with every
payload decoded with upb; `microtel_leaf_metrics_histogram_upb_test` and
`_wire_test` run the same source with the histogram kind, which adds the
histogram tests (bucket edges, empty buckets, min and max, a negative value,
the attach's bounds checks, packed fields, int64 bounds and values whose
doubles round, the series size), and the histogram's golden vector; without
the kind, the attach must refuse a histogram; `microtel_leaf_histogram_internal_test`
checks the integer-only conversions bit for bit against C's `(double)` (zero,
±1, the int64 limits, ±(2^53 − 1) to ±(2^53 + 3), ties to even both ways at
every exponent that rounds, carries into the next exponent, `UINT64_MAX`, and
a million random values) and the count summed from the buckets in 64 bits;
and the metrics golden vectors
(`tests/leaf/vectors/leaf_metrics_vectors.c`, `metrics_*.bin`), regenerated as
the trace ones with `MICROTEL_LEAF_WRITE_VECTORS=1
build/tests/unit/leaf/microtel_leaf_metrics_upb_test`. The diff test and
`leaf_backend_diff_fuzz` compare the backends on the metrics vectors and on
programs that mix measurements of every kind, histograms with int64 bounds
whose doubles round among them, with spans and log records. A leaf with metrics
may define, beyond the trace list, exactly the metrics API of the kinds it
has (`ci/scripts/leaf-public-symbols-metrics.txt`), and one with logs exactly
the logs API (`ci/scripts/leaf-public-symbols-logs.txt`), with
`microtel_leaf_log_emit_in_span` if and only if it has traces.

Logs: `microtel_leaf_logs_upb_test` and `microtel_leaf_logs_wire_test` run
`leaf_logs_test.cpp` against the logs-only profile, and
`microtel_leaf_logs_dual_test` against every signal (for
`log_emit_in_span` and the counters each encode resets): the attach's minimum
buffer, truncation at every offset of characters of one to four bytes and of
bodies that are not UTF-8, the severity filter, a full buffer, failed encodes,
an encode with nothing to report, and the logs golden vectors
(`tests/leaf/vectors/leaf_logs_vectors.c`, `logs_*.bin`), regenerated with
`MICROTEL_LEAF_WRITE_VECTORS=1 build/tests/unit/leaf/microtel_leaf_logs_dual_test`
(the dual one: `logs_in_span` needs traces).

`ci/scripts/leaf-config-matrix.sh` (the `leaf-config-matrix` CI job; runs
locally with a host C compiler, CMake and Ninja) builds the design's eight
covering configurations of the switches, five more so that every subset
of the counter, up-down counter and gauge kinds builds, two more with the
histogram beside the gauge and beside traces, and two more with logs beside
traces alone and metrics alone, with both backends, 34 builds, from
every file under `leaf/src/` with `-std=c11 -pedantic-errors -Werror`. Each
links `tests/leaf/config/leaf_config_probe.c`, which calls every enabled
function, and is archived and run through `ci/scripts/symbol-scan.sh`. Without
traces, the trace files' objects must define nothing and the probe must link
nothing they define; without metrics, the metrics files' objects must define
nothing and the probe must link no metrics mini-table, and likewise for logs; without the histogram
kind, its file's object must define nothing and the probe must link no
histogram symbol; and no probe may link a soft-float routine. One more build takes its switches from a header named by
`MICROTEL_LEAF_CONFIG_FILE`. Then each invalid selection, and a call to each
disabled signal and metric kind, must fail to compile with its message.

`tests/leaf/target/` runs the leaf away from the x86-64 host
(`ci/scripts/leaf-target.sh`, the `leaf-target` CI job): a C runner with no
test framework and no heap checks the golden vectors and a subset of the API
tests, with every buffer also at odd byte offsets, on bare-metal Cortex-M0+
and Cortex-M4 under `qemu-system-arm`; the gtest suite and the runner also run
under `qemu-aarch64` and as a 32-bit i686 process. The runner also measures
each entry point's stack. `--profile metrics` builds the leaf metrics-only:
the runner then checks the metrics golden vectors, odd-length keys and values
with repeated and reordered attributes at every buffer offset, a full series
table and a failed encode, and measures the metrics entry points (the gtest
suite runs with the traces profile only). `--profile metrics-histogram` adds
the histogram kind: its golden vector, histogram series in the odd-offset
and duplicate-attribute checks, the bucket edges and the bounds' doubles
against constant bit patterns (so the integer-only conversion is checked on
each core), and the attach's bounds checks. `--profile logs` builds the leaf
logs-only: the logs golden vectors, records with odd-length bodies, keys and
values at every buffer offset, a full buffer, truncation, and failed and empty
encodes. `--profile all` is every signal and kind; on the Cortex-M0 board,
whose 16 KiB of RAM cannot hold every test, it is one runner per signal, each
linked with the whole leaf.

`tests/conformance/leaf/` runs the [`examples/leaf/`](../examples/leaf/) path
against a real collector with each backend.

## Footprint

`ci/scripts/leaf-footprint.sh [--profile traces|metrics|metrics-histogram|logs|all] <cortex-m0plus|cortex-m4|aarch64> [wire|upb]`
cross-builds this directory with the toolchain files in `cmake/toolchains/`,
links `examples/leaf/size_probe.c`, and reports the leaf's `.text`, `.rodata`,
`.data` and `.bss` and the worst-case stack of every public entry point
(`ci/scripts/leaf-stack.py`, from GCC's `-fcallgraph-info=su` call graph); the
`leaf-footprint` CI job runs it for every backend on every target, for the
traces-only profile, the metrics-only one without and with the histogram, the
logs-only one and every signal together, on every PR, and [`docs/bench-results/leaf-footprint.md`](../docs/bench-results/leaf-footprint.md)
has the release figures. The job also fails if the probe links a libgcc
soft-float routine (`__aeabi_l2d`, `__aeabi_dadd`, ...: the target's `nm`) or
one is reachable from any entry point (`leaf-stack.py`, from the call graph),
in any profile: the leaf does no floating point. A histogram probe must link
the integer-only conversion, so the check is not vacuous.

## Style

C11, `-pedantic-errors`, no VLAs, no compiler extensions. Every external
symbol starts with `microtel_leaf_` (internal cross-file ones with
`microtel_leaf_internal_`), every macro in the public header with
`MICROTEL_LEAF_`. The caller owns all memory; every init has a free. Records in
the caller's buffer are read and written with `memcpy`, so the buffer needs no
alignment. Formatting is the project's `.clang-format`.
