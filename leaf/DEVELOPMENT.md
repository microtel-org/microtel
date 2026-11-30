# Developing microtel-leaf

For contributors working on `leaf/` itself: its sources, the backend contract,
tests, and the CI jobs that check it. Using the leaf in firmware is covered in
[`README.md`](README.md). The project-wide rules are in
[`CONTRIBUTING.md`](../.github/CONTRIBUTING.md).

Design: [`docs/leaf-concentrator-design.md`](../docs/leaf-concentrator-design.md)
§1 (API) and §2 (backends).

## Files

| File | What it is |
|---|---|
| `include/microtel/leaf.h` | the public header; valid C11 and C++ |
| `include/microtel/leaf_config.h` | the signal and metric-kind switches, their defaults and errors, `MICROTEL_LEAF_FEATURES` ([design](../docs/leaf-metrics-logs-design.md) §1.3) |
| `src/leaf_core.h` | what the core's files share: the state in `microtel_leaf_t`, cross-file helpers, the sinks; not installed |
| `src/leaf_core.c` | always: size guards, version and features, config, init / free, the Resource and scope, attribute packing |
| `src/leaf_time.c` | always: the clock, `clock_sync`, a payload's time mode and encode time |
| `src/leaf_payload.c` | always: the payload header (reserved attributes, Resource cursor) and size bounds |
| `src/leaf_region.c` | metrics or logs: the append-only region, which holds the Resource and scope without traces |
| `src/leaf_arena.h`, `src/leaf_arena.c` | traces: the record buffer's span table, chunk heap and compaction |
| `src/leaf_trace.c` | traces: the span API, ids, chunk lists, the trace batch cursors and the trace encode |
| `src/leaf_internal.h` | the core / backend contract (§2.2); not installed |
| `src/backend_upb.h`, `src/backend_upb.c` | the upb backend's shared part: arena, KeyValue, Resource, scope, delivery. Only the upb backend's files include upb headers |
| `src/backend_upb_trace.c` | traces: the upb ExportTraceServiceRequest |
| `src/backend_wire.h`, `src/backend_wire.c` | the wire backend's shared part (the default, [ICP 0051](../docs/icps/0051-leaf-wire-encoder-backend.md)): field writers and every attribute list; includes no third-party header |
| `src/backend_wire_trace.c` | traces: the wire ExportTraceServiceRequest |

Each `.c` file is guarded by its signal's switch and compiles to nothing when
it is off, so every build compiles all of them ([ICP 0049](../docs/icps/0049-leaf-metrics-logs-scope-and-build-selection.md)
Decision 3). A signal's code reaches a call in another file only through a
`microtel_leaf_internal_` function. Splitting a hot helper across files costs
Cortex-M0+ flash, which the trace-only gate (≤ 6,700 bytes) watches: the
helpers each signal calls once stay `static inline` in the headers.
| `.clang-tidy` | the C static-analysis profile (§7.8) |

Both backends produce the same bytes for the same spans (§2.3). The wire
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
(`tests/leaf/dual/`), and `microtel_leaf_no_traces`, the core with
`MICROTEL_LEAF_TRACES=0` and `MICROTEL_LEAF_METRICS=1`. The in-tree tests use
traces, so the in-tree build refuses `MICROTEL_LEAF_TRACES=OFF` with tests on.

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

`ci/scripts/leaf-config-matrix.sh` (the `leaf-config-matrix` CI job; runs
locally with a host C compiler, CMake and Ninja) builds the design's eight
covering configurations of the switches with both backends, 16 builds, from
every file under `leaf/src/` with `-std=c11 -pedantic-errors -Werror`. Each
links `tests/leaf/config/leaf_config_probe.c`, which calls every enabled
function, and is archived and run through `ci/scripts/symbol-scan.sh`. Without
traces, the trace files' objects must define nothing and the probe must link
nothing they define. One more build takes its switches from a header named by
`MICROTEL_LEAF_CONFIG_FILE`. Then each invalid selection must fail to compile
with its message.

`tests/leaf/target/` runs the leaf away from the x86-64 host
(`ci/scripts/leaf-target.sh`, the `leaf-target` CI job): a C runner with no
test framework and no heap checks the golden vectors and a subset of the API
tests, with every buffer also at odd byte offsets, on bare-metal Cortex-M0+
and Cortex-M4 under `qemu-system-arm`; the gtest suite and the runner also run
under `qemu-aarch64` and as a 32-bit i686 process. The runner also measures
each entry point's stack.

`tests/conformance/leaf/` runs the [`examples/leaf/`](../examples/leaf/) path
against a real collector with each backend.

## Footprint

`ci/scripts/leaf-footprint.sh [--profile traces] <cortex-m0plus|cortex-m4|aarch64> [wire|upb]`
cross-builds this directory with the toolchain files in `cmake/toolchains/`,
links `examples/leaf/size_probe.c`, and reports the leaf's `.text`, `.rodata`,
`.data` and `.bss` and the worst-case stack of every public entry point
(`ci/scripts/leaf-stack.py`, from GCC's `-fcallgraph-info=su` call graph); the
`leaf-footprint` CI job runs it for every backend on every target on every PR,
and [`docs/bench-results/leaf-footprint.md`](../docs/bench-results/leaf-footprint.md)
has the release figures.

## Style

C11, `-pedantic-errors`, no VLAs, no compiler extensions. Every external
symbol starts with `microtel_leaf_` (internal cross-file ones with
`microtel_leaf_internal_`), every macro in the public header with
`MICROTEL_LEAF_`. The caller owns all memory; every init has a free. Records in
the caller's buffer are read and written with `memcpy`, so the buffer needs no
alignment. Formatting is the project's `.clang-format`.
