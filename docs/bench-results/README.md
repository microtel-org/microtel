# Committed benchmark snapshot

These files are one benchmark snapshot, committed so the numbers in the
root [`README.md`](../../README.md) can be checked from a clone. The build
doesn't produce them. A local `cd bench && ./bench.sh` writes to
`bench/results/`, which is gitignored, so the README used to link a path that
only existed for people who had run the harness themselves.

The snapshot was measured on 2026-11-29: microtel **v1.4.0** against
opentelemetry-cpp **v1.30.0**. All four images were built from `master` at
`19f9d39`, whose `src/` is identical to `ad2031f`, the base of the v1.4.0
release PR (`images_built_from` and `source_commit` in `results.json`). The
runs used the harness at `ad2031f`. Every image ran from one image ID in every
run, and a `--no-cache` rebuild of the microtel image at `ad2031f` produced a
byte-identical `/emit_app`.

**Same host and host state as the v1.2.6 snapshot**, so this one is a
like-for-like refresh ([`docs/releasing.md`](../releasing.md) §5): the same
Ryzen 5 5600G, kernel 7.2.9-201.fc44, podman 5.8.9, the `performance`
governor and CPU frequency boost off. The environment block records the
governor but not boost; `interleaved_runs` in `results.json` now records both
for each run.

**The snapshot merges five runs.** Each run is the full `hot-loop-traces`
profile: four SUTs, 10 samples each. `results.json` holds the 50 samples per
SUT, with each run's start time, load, governor, boost and sample counts in
`interleaved_runs`. `results.md` and `plots.html` are rendered from it by the
driver's own writers; the CPU rows sum the five runs' CPU windows, and the
one sentence under them that said "one run" was edited to say so. Every run
started below host load 0.2, and all five started had all four SUTs:
[#499](https://github.com/microtel-org/microtel/issues/499), which lost 9 of
14 runs for the v1.2.6 snapshot, is fixed by #600 (below).

## Host state of each table

Boost and the governor move every SUT, so no figure here is compared across
host states, and each table says which state it ran in.

| Table | Governor | Boost | Runs |
|---|---|---|---|
| [Summary](#summary), `results.json`, `results.md`, `plots.html` | `performance` | **off** | five `hot-loop-traces` runs, 2026-11-29 |
| v1.2.6 snapshot, compared in [Changes](#changes-since-the-previous-snapshot) | `performance` | off | five `hot-loop-traces` runs, 2026-11-22 |
| [The refactor round, boost on](#the-refactor-round-boost-on) | `performance` | **on** | one run of each other profile, and five more `hot-loop-traces` runs, 2026-11-29; not committed |
| The round's baseline, `d55aa51`, in the same table | **`powersave`** | on | one run per profile, 2026-11-28; not committed |

Switching from `powersave` to `performance`, with boost on, is worth about
−9% on microtel's span emit (−7% over gRPC) and −24% on opentelemetry-cpp's
over gRPC, from one `hot-loop-traces` run at `19f9d39` under `powersave`
against the five boost-on runs. Part of every delta against `d55aa51` is that.

## Summary

This is the table the root README's performance claims are read off.
Hot-loop traces, 10 000 spans per sample, 50 samples per SUT from five
runs, each SDK exporting to a local
blackhole sink over a container network, one host (Podman; AMD Ryzen 5 5600G,
`performance` governor, boost off, SMT on). Medians:

| Metric | microtel (HTTP) | microtel (gRPC) | otelcpp (gRPC) | otelcpp (HTTP) |
|---|---|---|---|---|
| Span emit p50 | **214 ns** | **211 ns** | 564 ns | 716 ns |
| Span emit p95 | **472 ns** | **470 ns** | 3 444 ns | 3 269 ns |
| Spans / sec | **1 473 349** | **1 811 637** | 744 304 | 775 492 |
| Flush p50 | 3.3 ms | **1.9 ms** | 2.3 ms | 2.2 ms |
| Delivery rate | **100%** | **100%** | 86.5% | 89.4% |
| Wire bytes / span | 68.2 | 68.2 | 68.3 | 68.3 |
| CPU per span delivered | **790 ns** | **757 ns** | 1 744 ns | 1 739 ns |

opentelemetry-cpp takes **about 3×** microtel's span emit time: 3.35× over
OTLP/HTTP (716 against 214 ns) and 2.67× over OTLP/gRPC (564 against 211 ns).
Per run, the HTTP ratio ranged 3.28–3.43× and the gRPC ratio 2.42–2.94×.

**The HTTP ratio rose from 2.95× because opentelemetry-cpp's HTTP SUT got
slower, not because microtel got faster.** See
[Changes](#changes-since-the-previous-snapshot): microtel's emit time is
unchanged, and the cause of the otelcpp-http shift is not known.

**Delivery rate** is what the sink received. opentelemetry-cpp runs with its
default `BatchSpanProcessor` queue of 2,048 spans, which overflows during a
10,000-span sample, and it drops the overflow. The harness has no drop counter
for opentelemetry-cpp, so `results.md`'s "Spans dropped" row reads 0 for it.

**CPU per span** is the SUT container's whole CPU (cgroup `cpu.stat`, every
thread) over the five runs' sample windows, per span the sink received (#537).
`results.md` splits it into the emitting thread and the exporter's threads.

**Span emit** times one whole `EmitSpan()` call of the benchmark app
([`control_socket.cpp`](../../bench/emit-app/src/control_socket.cpp), the
`WorkerThread` loop). That is `StartSpan` and `End()` plus the harness's own
overhead: a virtual call, a relaxed counter increment and two
`steady_clock` reads. This profile sets no attributes. It is not the latency
of `StartSpan` alone, although the harness and [results.md](results.md) label
the row "StartSpan".

**Size** is measured separately, in [`sizes/library-sizes.md`](sizes/library-sizes.md):
the stripped benchmark executable plus every shared library it loads, Ubuntu
24.04 packages, split per library with bloaty. The telemetry stack is
**13.5 MB** for opentelemetry-cpp v1.30.0 with its OTLP/gRPC exporter (gRPC, protobuf,
Abseil, c-ares, re2 and the OTLP proto libraries) against **1.3 MB** for
microtel (with nghttp2, upb and toml++), 10.4×, on top of the same **12.0 MB**
shared base of OpenSSL, zlib and the C/C++ runtime that both load. Both images
are this snapshot's.

The methodology is in [docs/bench-spec.md](../bench-spec.md), and
[plots.html](plots.html) has interactive plots and the raw
per-sample data. To reproduce with Docker or Podman:

```bash
cd bench && ./bench.sh              # hot-loop-traces profile
./bench.sh --profile hot-loop-metrics
./bench.sh --profile hot-loop-logs
./bench.sh --flamegraph             # adds per-SUT SVG flame graphs
```

The leaf's flash, RAM and stack on Cortex-M0+, Cortex-M4 and aarch64 are in
[leaf-footprint.md](leaf-footprint.md).

## Changes since the previous snapshot

Against the v1.2.6 snapshot (2026-11-22), same host, same host state; medians:

| Metric | v1.2.6 | v1.4.0 | Change |
|---|---:|---:|---:|
| microtel (HTTP) span emit p50 | 215 ns | 214 ns | flat |
| microtel (gRPC) span emit p50 | 210 ns | 211 ns | flat |
| microtel (HTTP) spans / sec | 1 439 519 | 1 473 349 | +2% |
| microtel (gRPC) spans / sec | 1 038 099 | 1 811 637 | **+75%** |
| microtel (HTTP) flush p50 | 3.1 ms | 3.3 ms | +6% |
| microtel (gRPC) flush p50 | 6.0 ms | 1.9 ms | **−68%** |
| otelcpp (gRPC) span emit p50 | 588 ns | 564 ns | −4% |
| otelcpp (HTTP) span emit p50 | 634 ns | 716 ns | **+13%, unexplained** |

- **microtel's span hot path is unchanged.** v1.4.0's work is in the export
  path, and the emit time shows it: 214 and 211 ns against 215 and 210.
- **microtel over gRPC flushes in a third of the time and sends 75% more spans
  per second.** The gRPC transport now sends a whole I/O drain in one call
  (refactor phase 2.2), and the batch processors queue into a ring and wake
  their worker once per batch (phase 2.3). Over gRPC microtel now flushes
  faster than opentelemetry-cpp (1.9 against 2.3 ms); over HTTP it is still
  slower (3.3 against 2.2 ms).
- **opentelemetry-cpp over OTLP/gRPC moved −4%**, inside its run-to-run
  spread (per-run gRPC ratios 2.64–3.03× then, 2.42–2.94× now).
- **opentelemetry-cpp over OTLP/HTTP moved +13%, 634 → 716 ns, and the cause
  is not known.** Its code, version and build flags did not change, and
  microtel, measured in the same runs, did not move. Every one of the five runs
  shows it (per-run HTTP ratio 3.28–3.43×, against 2.80–3.13× for v1.2.6), so
  it is not noise. What was ruled out:
  - **The log driver (#600).** otelcpp-http alone, three runs per driver,
    alternating: 712, 728 and 706 ns with journald against 710, 721 and
    708 ns with `json-file`.
  - **The harness changes since v1.2.6 (#537, #598).** They apply to every
    SUT, and microtel's emit time did not move.

  The v1.2.6 images were not kept, so the old and new images can't be run
  side by side. The SUT images build from the floating `ubuntu:24.04` tag
  and install unpinned apt packages, so a package update between 2026-11-22
  and 2026-11-29 is possible but unproven (for example libcurl, which only
  that SUT loads, is 8.5.0-2ubuntu10.16 now). [`packages/`](packages/) records
  every package version in each of this snapshot's four images, so the next
  snapshot can tell. Since this snapshot, every SUT Dockerfile pins its base image
  by digest, and `results.json` records it per SUT (`base_images`). This
  snapshot's images were built from `ubuntu:24.04` at index digest
  `sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b`,
  the digest the Dockerfiles now pin; its `results.json` predates the field.

**Harness changes since v1.2.6.** None changes what the Summary measures, but
they are listed so a reader can tell a measurement change from a code change:

- **#537:** CPU per span, measured outside the timed span; the emitting
  thread is named `emit`; a pacer replaces the token bucket for fixed-rate
  profiles (`hot-loop-traces` is uncapped and does not use it).
- **#598:** "Emit + flush" per sample, a new row in `results.md`.
- **#600:** SUT containers log to a file (`--log-driver json-file`), not to
  journald, whose rate limit is shared by every rootless container. That was
  [#499](https://github.com/microtel-org/microtel/issues/499): opentelemetry-cpp
  logs one warning per dropped span, which exhausted it and suppressed the
  next SUT's "ready" line. Verified neutral on emit time by the A/B above.

## The refactor round, boost on

The other profiles were run once each for v1.4.0, with the `performance`
governor and **boost on**, and are not committed. They are compared here with
the refactor round's baseline, `d55aa51` (2026-11-28), which ran under
**`powersave`** with boost on. The governor alone is worth about −9% on
microtel's emit time (see [Host state](#host-state-of-each-table)); the flush
deltas, and most of the logs and metrics emit deltas, are far larger than that. microtel SUTs only; the baseline
did not run opentelemetry-cpp. Medians:

| Profile, SUT | `d55aa51` emit p50 | v1.4.0 emit p50 | `d55aa51` flush p50 | v1.4.0 flush p50 |
|---|---:|---:|---:|---:|
| `hot-loop-traces`, HTTP | 230 ns | 212 ns | 2.9 ms | 2.9 ms |
| `hot-loop-traces`, gRPC | 230 ns | 209 ns | 5.6 ms | **1.7 ms** |
| `hot-loop-logs`, HTTP | 163 ns | **103 ns** | 3.1 ms | 3.3 ms |
| `hot-loop-logs`, gRPC | 158 ns | **114 ns** | 6.7 ms | **2.4 ms** |
| `hot-loop-metrics`, HTTP | 96 ns | **50 ns** | 0.33 ms | 0.24 ms |
| `hot-loop-metrics`, gRPC | 96 ns | **68 ns** | 0.32 ms | 0.27 ms |
| `concurrent-emitters`, HTTP | 230 ns | 211 ns | 2.9 ms | 3.1 ms |
| `concurrent-emitters`, gRPC | 230 ns | 201 ns | 5.9 ms | **2.1 ms** |
| `fixed-rate-10k`, HTTP | 1 598 ns | 1 078 ns | 0.76 ms | 0.60 ms |
| `leaf-fanin`, 1 / 10 / 100 / 1 000 leaves | | | 17.6 / 19.6 / 23.6 / 22.8 ms | **4.1 / 4.3 / 5.1 / 4.7 ms** |

`hot-loop-traces` here is the five boost-on runs merged the same way as the
Summary. Its ratios, **with boost on**, are 2.56× over OTLP/HTTP (544 against
212 ns) and 2.31× over OTLP/gRPC (484 against 209 ns): boost speeds
opentelemetry-cpp up more than microtel, so these are not comparable with the
Summary's boost-off ratios, and the README quotes the boost-off ones.

`realistic-request` and `compression` were rerun too, boost on:
`realistic-request` delivers 100% for both SUTs, and `compression` sends
348.2 B/span uncompressed against 39.2 B/span gzip'd (8.9×) over either
protocol.

## Files

| File | What it is |
|---|---|
| [`results.md`](results.md) | Generated summary: environment, profile, warnings, results table. Start here. |
| [`results.json`](results.json) | Raw per-sample data, schema version 1.0. What the plots and the summary are rendered from. |
| [`plots.html`](plots.html) | Interactive charts. Loads plotly from a CDN, so it needs network to render. |
| [`packages/`](packages/) | `dpkg-query -W` of each of the four SUT images: every package and version they ran with. |
| [`leaf-footprint.md`](leaf-footprint.md) | Not part of the benchmark run: the experimental leaf's flash and RAM for both encoder backends, as the `leaf-footprint` CI job measures them. Refreshed for a release when `leaf/` changed. |

## This snapshot

| Field | Value |
|---|---|
| Profile | `hot-loop-traces` — 10 000 spans/sample, 10 samples per run × 5 runs, 1 000 warmup spans, blackhole sink |
| SUTs | `microtel`, `microtel-grpc`, `otelcpp-grpc`, `otelcpp-http` |
| Generated | 2026-11-29 (images built from `master` at `19f9d39`, runs from `ad2031f`, the v1.4.0 release PR's base) |
| Versions | microtel v1.4.0 code (its release literals still read 1.3.0 at `19f9d39`); opentelemetry-cpp v1.30.0, built with clang 18.1.3 for the HTTP SUT and GCC 13.3 for the gRPC SUT (emit-app: clang 18.1.3 in all four) |
| Host | AMD Ryzen 5 5600G, 6 physical cores / 12 threads, Fedora, kernel 7.2.9-201.fc44, podman 5.8.9, `performance` governor, boost off, load below 0.2 at every run's start |

The snapshot carries one warning, left in `results.md` and `results.json`:
SMT was enabled, which widens the spread.
`results.md`'s profile table shows the profile's 10 samples per run; the
summary rows are over all five runs.

## Refreshing it

```bash
cd bench && ./bench.sh                     # writes bench/results/
cp bench/results/{plots.html,results.json,results.md} docs/bench-results/
```

Then update the [Summary](#summary) table above, and the ratio claims in the
root `README.md`, so they agree with the new run.

For v1.2.4 and v1.2.5 the five runs were made with `./bench.sh --no-build --out <dir>`,
retagging the `bench-sut-*` images between the old and new sets. For v1.2.6
and v1.4.0 they were made the same way, all with one image set; for v1.4.0
each run also wrote the governor and boost state beside its results, which
`interleaved_runs` carries. Check boost (`/sys/devices/system/cpu/cpufreq/boost`)
as well as the governor before a run: the environment block records only the
governor. Each time the runs were merged by concatenating each SUT's samples in run
order and rendering with `driver.report.build_results`, `write_json`,
`write_markdown` and `driver.plots.write_plots`.

**Diff the `environment` block against the outgoing snapshot before you
commit** ([`docs/releasing.md`](../releasing.md) §5). A run from a different
machine makes every delta unreadable. The v1.1.0 attempt from CI's 4-core
`ubuntu-24.04` runner showed a ~45% throughput drop on SUTs whose code hadn't
changed; an unchanged SUT that moves is the giveaway. Until
[#277](https://github.com/microtel-org/microtel/issues/277) settles on a
reference host, refresh this directory from a local run on the host above,
not from a `benchmark.yml` artifact.

This snapshot is documentation only. The weekly perf-regression check reads a
separate file, `bench/baseline/results.json` (see
[`bench/baseline/README.md`](../../bench/baseline/README.md)).
