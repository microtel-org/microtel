# `leaf/` — microtel-leaf

A C11 library that builds spans, metrics and log records in caller-owned memory
and encodes them as OTLP `ExportTraceServiceRequest`,
`ExportMetricsServiceRequest` and `ExportLogsServiceRequest` payloads, for devices too small for the C++ runtime.
The application sends the bytes to a concentrator (`LeafReceiver`); the leaf
starts no thread, does no I/O and never allocates. **Experimental**; metrics
and logs, for v1.5, are off until their switches are set.

This page is for firmware authors using the leaf. Working on the leaf itself
(its sources, tests, golden vectors, fuzzing and CI jobs) is covered in
[`DEVELOPMENT.md`](DEVELOPMENT.md).

Design: [`docs/leaf-concentrator-design.md`](../docs/leaf-concentrator-design.md)
§1 (API) and §2 (backends); metrics:
[`docs/leaf-metrics-logs-design.md`](../docs/leaf-metrics-logs-design.md) §2.

**The leaf and concentrator are experimental in v1.2:** traces only, off by
default, and the C API may change in any 1.x minor. The roadmap stabilises the
API in v2.0 and adds reference ports for STM32 HAL, Zephyr and FreeRTOS in
v2.1.

## How the leaf and concentrator fit together

<p align="center">
  <img alt="Devices running microtel-leaf send OTLP payload bytes over their own link (UART, CAN, BLE, UDP, MQTT) to a gateway, where LeafReceiver::Ingest feeds a microtel Provider that adds a per-device Resource, corrects clocks, and batches and exports over OTLP gRPC or HTTP to a collector or backend." src="../docs/images/leaf-concentrator.svg" width="860">
</p>

- **The leaf** builds spans in memory the caller owns and encodes them as a
  standard OTLP `ExportTraceServiceRequest`. It starts no thread, does no I/O
  and never allocates: your firmware sends the bytes over whatever link it
  already has.
- **The concentrator** is an ordinary microtel `Provider` built with
  `-DMICROTEL_WITH_CONCENTRATOR=ON`. Its `LeafReceiver` takes the bytes you
  read from that link, validates them, gives each device its own Resource
  (`device.id` is the transport id you pass in, which the payload can't
  override), converts device clocks to Unix time, and sends spans from every
  device through the normal sampling, batching and retry pipeline, many
  devices per export request.
- microtel opens no socket facing the devices: that link is whatever they
  already speak. The gateway's only connection is its outgoing OTLP export.

On the device, in C:

```c
static microtel_leaf_t g_leaf;        /* 256 bytes of opaque state */
static uint8_t g_records[256];        /* spans live here until encoded */

microtel_leaf_init(&g_leaf, sizeof g_leaf, &config, g_records, sizeof g_records);

microtel_leaf_span_t span;
microtel_leaf_span_start(&g_leaf, &span, "sensor.read", 11, MICROTEL_LEAF_SPAN_KIND_CLIENT, NULL);
microtel_leaf_span_set_attribute(&g_leaf, span, &reading);
microtel_leaf_span_end(&g_leaf, span);

microtel_leaf_encode(&g_leaf, frame, sizeof frame, &written);  /* or stream with encode_to */
uart_send(frame, written);                                     /* your link, not ours */
```

On the gateway, in C++:

```cpp
auto provider = *microtel::SdkBuilder{}
                     .FromFile("microtel.toml")   // [concentrator] enabled = true
                     .WithEndpoint("http://collector:4317")
                     .WithProtocol(microtel::Protocol::Grpc)
                     .Build();
const auto receiver = provider->GetLeafReceiver();

// For each frame read from the link:
const microtel::IngestResult result = receiver->Ingest({
    .leaf_id = "can0:0x1a4",                        // becomes device.id
    .payload = frame_bytes,
    .received_at = std::chrono::system_clock::now(),
});
```

Per-device settings live in the concentrator's config: a `service.name` per
device, Resource keys every device should carry, an allow-list of known
devices, and each device's time mode. A leaf's clock usually doesn't know the
time of day, so it can send timestamps stamped relative to the moment of
encoding, relative to the last clock sync, or relative to boot, and the
concentrator converts them. A Linux board next to the sensors can also run the
full C++ SDK and export through `SdkBuilder::WithExportTransport` onto the
same link and concentrator. The concentrator's settings are in
[`docs/configuration.md`](../docs/configuration.md) §3.14; the design is in
[`docs/leaf-concentrator-design.md`](../docs/leaf-concentrator-design.md) §3
(ingest), §4 (per-leaf identity and configuration) and §5 (time modes).

Both encoder backends produce byte-identical payloads, which CI checks
against golden vectors and a differential fuzzer. The leaf's tests run bare-metal on Cortex-M0+
and Cortex-M4 under QEMU, and under aarch64 and 32-bit x86 Linux.

## The header

`include/microtel/leaf.h` is the public header; valid C11 and C++. It includes
`include/microtel/leaf_config.h` first, which holds the signal switches below.
Every macro in them starts with `MICROTEL_LEAF_`, and every symbol the library
exports with `microtel_leaf_`.

## Choosing signals

Each signal, and each metric instrument kind, is chosen at compile time by a
plain C define, `0` or `1`
([ICP 0049](../docs/icps/0049-leaf-metrics-logs-scope-and-build-selection.md)
Decision 3; design:
[`docs/leaf-metrics-logs-design.md`](../docs/leaf-metrics-logs-design.md) §1):

| Define | Default |
|---|---|
| `MICROTEL_LEAF_TRACES` | `1` |
| `MICROTEL_LEAF_METRICS` | `0` |
| `MICROTEL_LEAF_LOGS` | `0` |
| `MICROTEL_LEAF_METRIC_COUNTER`, `_UPDOWN_COUNTER`, `_GAUGE` | `1` when metrics are on |
| `MICROTEL_LEAF_METRIC_HISTOGRAM` | `0` |

- **The defaults are today's leaf:** traces only, with the same API, bytes and
  footprint.
- **Set them** with `-D` flags, or in a header of your own named by
  `-DMICROTEL_LEAF_CONFIG_FILE='"my_leaf_config.h"'`. The library and every
  file that includes `leaf.h` must see the same values. The CMake options of
  the same names pass them on to the library and to everything that links it.
- **CMake or a config header for the signals, not both.** A CMake build always
  passes the three signal switches (`MICROTEL_LEAF_TRACES` defaults to `ON`,
  the other two to `OFF`). A header named by `MICROTEL_LEAF_CONFIG_FILE` can
  then set only the metric-kind switches. A signal switch defined in it too
  is a macro redefinition: GCC and Clang only warn (unless `-Werror`), and the
  header's value wins over the library's. To choose signals in a config
  header, build [without CMake](#without-cmake).
- **A disabled signal has no API.** With `MICROTEL_LEAF_TRACES=0` the span and
  encode functions are not declared, and a call to one fails to compile with an
  error naming `MICROTEL_LEAF_TRACES`. Its code is not compiled, and
  `random_bytes` may be NULL.
- **An invalid selection fails to compile** with a message naming the fix: no
  signal, metrics with every kind off, a kind on while metrics are off, or a
  value other than `0` or `1`.
- **At boot,** `microtel_leaf_features()` returns the library's selection as
  the bits of `MICROTEL_LEAF_FEATURES`; compare the two to catch an archive
  built with other switches than your headers.
- **Metrics have the counter, up-down counter and gauge** ([below](#metrics)),
  and with `MICROTEL_LEAF_METRIC_HISTOGRAM=1` the histogram
  ([below](#histograms)). `microtel_leaf_metrics_attach` refuses an instrument
  of a kind compiled out.
- **Logs** ([below](#logs)) need `MICROTEL_LEAF_LOGS=1`; tying a record to a
  span needs traces too.

## Metrics

**Experimental, off by default:** build with `MICROTEL_LEAF_METRICS=1`. The
instrument table is configuration, borrowed for the leaf's life, so declare it
`static const`; the series table lives in a buffer you attach once, after
init:

```c
static const microtel_leaf_instrument_desc_t k_instruments[] = {
    {"requests", 8, "1", 1, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64, NULL, 0},
    {"temperature", 11, "Cel", 3, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE, NULL, 0},
};
static uint8_t g_series[256];

microtel_leaf_metrics_config_t mc = {0};
mc.struct_size = sizeof(mc);
mc.instruments = k_instruments;
mc.instrument_count = 2;
microtel_leaf_metrics_attach(&leaf, &mc, g_series, sizeof(g_series));

microtel_leaf_kv_t room = {"room", 4, MICROTEL_LEAF_VALUE_STRING};
room.value.s.ptr = "kitchen";
room.value.s.len = 7;
microtel_leaf_counter_add(&leaf, 0, 1, NULL, 0);
microtel_leaf_gauge_set_f64(&leaf, 1, 21.5, &room, 1);
microtel_leaf_metrics_encode_to(&leaf, write, ctx, &written);
```

- **Aggregated on the leaf, cumulative since the attach.** One series per
  (instrument, attribute set). Counters and up-down counters are sent as
  cumulative Sums, gauges as the last value set. Series are never released
  during a boot, and every payload carries all of them, so a lost payload is
  made up by the next. Each point's start time is the attach time.
- **Attribute sets are unordered.** `{a=1, b=2}` and `{b=2, a=1}` are one
  series; a key given twice in a call keeps its last value. Values compare by
  type and bits (`1` and `1.0` are two series). At most
  `max_attributes_per_point` (default 4) distinct keys per call.
- **A call that creates a series copies its keys and string values** into the
  series buffer; a call that updates one only reads them. Stack strings are
  fine.
- **Sizing the series buffer.** It holds a header of at most 32 bytes and,
  per series, 16 bytes plus, per attribute, 24 bytes, its key and its string
  value. It needs no alignment.
- **What is dropped and counted** in `dropped_measurements` (sent as
  `microtel.leaf.dropped_measurements`): a new series that does not fit
  (`MICROTEL_LEAF_ERR_NO_SPACE`; existing series keep aggregating), too many
  attributes (`MICROTEL_LEAF_ERR_LIMIT`) and a negative counter increment
  (`MICROTEL_LEAF_ERR_ARG`). Other argument errors return
  `MICROTEL_LEAF_ERR_ARG` uncounted, as for spans.
- **Each signal's encode resets its own counters:** a metrics encode
  `dropped_measurements`, a trace encode the three trace counters, a logs
  encode `dropped_logs` and `truncated_bodies`. A failed encode
  resets nothing; `MICROTEL_LEAF_ERR_BUFFER_SMALL` consumes nothing.
- **On the wire** a metrics payload carries `microtel.leaf.proto = 2`,
  `microtel.leaf.signal = 1`, `microtel.leaf.seq` (successful metrics encodes
  since boot, from 1), the time keys of a trace payload, and
  `microtel.leaf.boot_id` whenever it is non-zero, in every time mode
  ([ICP 0050](../docs/icps/0050-leaf-metrics-logs-wire-and-ingest.md)). Trace
  payloads are unchanged.
- **Give the leaf a clock.** The concentrator fixes each series' start time
  from the time between the attach and each encode. Without a clock it can use
  only the arrival of the first payload it sees, so a lost first payload or a
  concentrator restart moves the start, and a backend may read that as a
  counter reset (design §4.3).
- **At the concentrator,** pass a metrics payload to `LeafReceiver::Ingest` with
  `.signal = microtel::LeafSignal::Metrics`.

### Histograms

Off by default even with metrics on: build with
`MICROTEL_LEAF_METRIC_HISTOGRAM=1`. A histogram has explicit bucket bounds,
fixed at build time as an `int64_t` table in its descriptor, borrowed like the
rest of it:

```c
static const int64_t k_latency_us[] = {100, 1000, 10000, 100000};
static const microtel_leaf_instrument_desc_t k_instruments[] = {
    {"latency", 7, "us", 2, MICROTEL_LEAF_METRIC_KIND_HISTOGRAM, MICROTEL_LEAF_VALUE_INT64,
     k_latency_us, 4},
};

microtel_leaf_histogram_record(&leaf, 0, elapsed_us, &room, 1);
```

- **Bounds:** 1 to 15 (2 to 16 buckets), strictly ascending, from 0 up; the
  attach refuses a table with bounds unsorted, repeated, negative, absent or
  more than 15 (`MICROTEL_LEAF_ERR_ARG`). They must ascend strictly as the
  doubles they are sent as too: above 2^53 distinct integers can be one
  double (2^53 and 2^53 + 1, or `INT64_MAX - 1` and `INT64_MAX`), and the
  attach refuses such a table. A value `v` falls in the first
  bucket `i` with `v <= bounds[i]`, or in the last bucket past every bound,
  as the OTel SDK does. A bound of 0 makes the first bucket hold the zeros.
- **Integers only.** Values are `int64_t` and at least 0: a negative value
  is dropped and counted in `dropped_measurements`
  (`MICROTEL_LEAF_ERR_ARG`). The bucket search is an integer comparison, and
  the sum, min and max are kept as integers. Each point's sum, min, max and
  the bounds become doubles only as a payload is encoded, rounded to nearest
  (ties to even) as C's conversion does: a value above 2^53 may not survive
  exactly.
- **On the wire** a histogram is a cumulative `Histogram`, its points with
  `count`, `sum`, `min`, `max`, and `bucket_counts` and `explicit_bounds`
  packed; no exemplars.
- **Overflow wraps,** as a counter's sum does: the sum, of values that are
  never negative, as a `uint64_t` (so a sum past 2^63 − 1 is sent as the
  positive double it is, and wraps only at 2^64), each bucket count past
  2^32 − 1. The count is the buckets' sum, in 64 bits, so it always agrees
  with them.
- **Sizing the series buffer:** a histogram series takes, beyond a counter's
  16 bytes and attributes, 16 bytes for its min and max and 4 per bucket:
  52 bytes with 4 bounds and no attribute.
- **No floating point, on any core.** The leaf builds each double's IEEE 754
  bit pattern in integer arithmetic, so a core with no FPU links no
  soft-float routine: on Cortex-M0+ the compiler's int64-to-double
  conversion (`__aeabi_l2d` and the double-precision add and multiply it
  calls) would be about 3.5 KB of flash. The `leaf-footprint` job checks that
  no profile links one
  ([footprint](../docs/bench-results/leaf-footprint.md)).

## Logs

**Experimental, off by default:** build with `MICROTEL_LEAF_LOGS=1`. Records go
into a buffer you attach once, after init, and an encode sends and removes all
of them:

```c
static uint8_t g_logs[512];

microtel_leaf_logs_config_t lc = {0};
lc.struct_size = sizeof(lc);
lc.min_severity = MICROTEL_LEAF_SEVERITY_INFO;
microtel_leaf_logs_attach(&leaf, &lc, g_logs, sizeof(g_logs));

microtel_leaf_kv_t bus = {"bus", 3, MICROTEL_LEAF_VALUE_INT64};
bus.value.i = 1;
microtel_leaf_log_emit(&leaf, MICROTEL_LEAF_SEVERITY_ERROR, "i2c timeout", 11, &bus, 1);

size_t written = 0;
if (microtel_leaf_logs_encode(&leaf, out, sizeof(out), &written) == MICROTEL_LEAF_OK && written > 0)
{
    send(out, written);
}
```

- **Do not send when `*written` is 0.** With no record, and none dropped, there
  is nothing to report: the encode succeeds, writes nothing, does not call
  `write` and does not use a sequence number. `microtel_leaf_logs_encoded_size`
  returns 0 then, so you can check before opening a transport frame.
- **A record** has the leaf clock's time, a severity (0 to 24, OTel's
  `SeverityNumber`), a string body and at most `max_attributes_per_log`
  (default 4) distinct attribute keys; a key given twice keeps its last value.
  Everything is copied, so stack strings are fine.
- **`min_severity`** discards records numerically below it, which includes
  `MICROTEL_LEAF_SEVERITY_UNSPECIFIED`. Such a call returns
  `MICROTEL_LEAF_OK`, counts nothing and checks nothing else.
- **Bodies** longer than `max_body_bytes` (default 128) are cut between UTF-8
  characters and counted in `truncated_bodies`.
- **Records tied to a span:** `microtel_leaf_log_emit_in_span` (traces and
  logs) copies the trace and span ids of an open span, or of an ended one not
  yet encoded, so either signal may be encoded first. Any other handle returns
  `MICROTEL_LEAF_ERR_STATE` and stores nothing.
- **When the buffer is full** the new record is dropped
  (`MICROTEL_LEAF_ERR_NO_SPACE`), not an older one. That, and a record with too
  many attributes (`MICROTEL_LEAF_ERR_LIMIT`), are counted in `dropped_logs`,
  which the next payload reports, on its own if need be.
- **A failed encode changes nothing:** the next one carries the same records and
  sequence number.
- **`write` must not call the leaf.** A record emitted from it, for instance to
  report a link error, is erased with the rest when the encode succeeds.
- **Sizing the log buffer.** It holds a 20-byte header and, per record, 24
  bytes, its body, 24 bytes more if it is tied to a span, and per attribute 24
  bytes, its key and its string value. The attach refuses a buffer without room
  for one record with a full body: 172 bytes with the default `max_body_bytes`,
  196 with traces compiled in. It needs no alignment.
- **On the wire** a logs payload carries the metrics payload's keys, with
  `microtel.leaf.signal = 2`, and `microtel.leaf.dropped_logs` and
  `microtel.leaf.truncated_bodies` when they are not 0.
- **At the concentrator,** pass a logs payload to `LeafReceiver::Ingest` with
  `.signal = microtel::LeafSignal::Logs`. Records are exported under the leaf's
  Resource through the Provider's log pipeline. A payload that arrives late is
  taken once, a repeated one is not, and one that never arrives is counted in
  `payloads_lost`: unlike metrics, a lost log does not come back.
- **Set a `boot_id`.** Without one, and without a clock, a repeated first
  payload reads as a reboot, and its records are exported twice (design §4.3).

## Building

Standalone, with only a C compiler (wire by default):

```bash
cmake -S leaf -B build-leaf [-DMICROTEL_LEAF_ENCODER=wire|upb] [-DMICROTEL_LEAF_TRACES=OFF -DMICROTEL_LEAF_METRICS=ON ...]
cmake --build build-leaf
```

The standalone build needs just a C11 cross-compiler; for a Cortex-M target,
add `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/arm-none-eabi.cmake`.

In-tree, as part of the main project (exported as `microtel::leaf`, never a
dependency of `microtel::microtel`):

```bash
cmake -S . -B build -DMICROTEL_BUILD_LEAF=ON [-DMICROTEL_LEAF_ENCODER=wire|upb]
```

`MICROTEL_LEAF_ENCODER=nanopb` was removed in v1.4
([ICP 0051](../docs/icps/0051-leaf-wire-encoder-backend.md) Decision 7) and is
now a configure error: use `wire`, which encodes the same bytes.

From an installed tree, ask for it as a component, so that configure fails
when the package was built without the leaf:

```cmake
find_package(microtel CONFIG REQUIRED COMPONENTS leaf)
target_link_libraries(firmware PRIVATE microtel::leaf)
```

### Without CMake

Compile as C11, with include paths `leaf/include` and `leaf/src`, every
`leaf/src/leaf_*.c` and `leaf/src/backend_<backend>*.c`, each with
`-DMICROTEL_LEAF_BACKEND_ENCODE=microtel_leaf_internal_encode_<backend>` and
your signal switches. Each file compiles to nothing when its signal is off, so
compiling all of them is always correct:

| File | Holds | Compiled to code when |
|---|---|---|
| `leaf_core.c`, `leaf_time.c`, `leaf_payload.c` | the core: state, init, clock, payload header | always |
| `leaf_region.c` | the append-only region | metrics or logs |
| `leaf_arena.c`, `leaf_trace.c` | spans and their record buffer | traces |
| `leaf_metrics.c` | the instrument and series tables | metrics |
| `leaf_metrics_histogram.c` | histogram bounds, buckets and conversion | the histogram kind |
| `leaf_logs.c` | the log buffer | logs |
| `backend_<backend>.c` | the backend's shared writers | always |
| `backend_<backend>_trace.c` | the backend's trace request | traces |
| `backend_<backend>_metrics.c` | the backend's metrics request | metrics |
| `backend_<backend>_logs.c` | the backend's logs request | logs |

wire: `leaf/src/backend_wire.c`, `leaf/src/backend_wire_trace.c`,
`leaf/src/backend_wire_metrics.c` and `leaf/src/backend_wire_logs.c`, and
nothing else.

upb: `leaf/src/backend_upb.c`, `leaf/src/backend_upb_trace.c`,
`leaf/src/backend_upb_metrics.c` and `leaf/src/backend_upb_logs.c` with
`-include third_party/upb/microtel_upb_rename.h`, and the sources of
`third_party/utf8_range/`, `third_party/upb/` and the trace, metrics and logs
protos under `gen/` listed in their `CMakeLists.txt`, each with the same `-include`;
include paths `gen`, `third_party/upb` and `third_party/utf8_range`. A
firmware without a signal links none of its mini-tables when it links the
generated code from an archive or with `--gc-sections`.

## Dependencies and memory

libc (`memcpy`, `memmove`, `memset`, `memcmp`) and, for upb, the project's
vendored, renamed upb (`microtel_upb_*`). The wire backend writes protobuf
itself and needs nothing beyond libc. The wire leaf never uses the heap; the
upb backend uses it only when `config.scratch` is NULL.

The caller owns all memory; every init has a free. Records in the caller's
buffer are read and written with `memcpy`, so the buffer needs no alignment.

## Choosing a backend

Both backends produce the same bytes for the same spans (§2.3). The wire
backend ([ICP 0051](../docs/icps/0051-leaf-wire-encoder-backend.md)), the
default, writes protobuf itself, with no encoder runtime or descriptors, and
allocates nothing; `microtel_leaf_encode_to` hands each field to `write` as it
is produced, and a buffer encode that does not fit writes nothing to the
buffer. The upb backend builds the payload in an arena and calls `write` once.

The probe (`examples/leaf/size_probe.c`: one span, one attribute, streamed),
bytes ²:

| | wire (default) | upb |
|---|---|---|
| Flash, Cortex-M0+ / Cortex-M4 / aarch64 | 6,629 / 6,455 / 11,205 | 14,590 ¹ / 14,284 / 23,618 |
| Leaf static RAM (`.data` + `.bss`), Cortex-M / aarch64 | 0 / 0 | 65 / 769 |
| Caller RAM | 512: `microtel_leaf_t` 256 + record buffer 256 | 2,560: the same + 2 KiB encode scratch (or the heap) |
| Worst-case stack, encode (static), Cortex-M4 / aarch64 | 792 / 1,344 | 2,944 / 5,296 |
| Heap | never | only with no `config.scratch` |
| `encode_to` | streams each field as it is written; no payload buffer | builds the payload in the arena, one `write` |
| Choose it for | microcontrollers: the smallest flash and stack, no heap | Linux-class devices, or a firmware that already links upb |

¹ ARMv6-M (Cortex-M0 / M0+) needs an `__atomic_compare_exchange_4`, which
newlib lacks, for upb's arena; see the footprint results.

² Measured with the CI toolchains (`arm-none-eabi-gcc` 13.2.1,
`aarch64-linux-gnu-gcc` 13.3.0); the v1.4.0 release figures are in
[`leaf-footprint.md`](../docs/bench-results/leaf-footprint.md). nanopb, the
default through v1.3, measured 2026-11-28: 9,430 / 9,190 / 16,018 bytes of
flash, encode stack 3,552 on Cortex-M0+, where wire's is 808.

## Footprint

[`docs/bench-results/leaf-footprint.md`](../docs/bench-results/leaf-footprint.md)
has the release figures: `.text`, `.rodata`, `.data` and `.bss` and the
worst-case stack of every public entry point, for each backend on every
target, and the metrics-only profile's (about 4.7 KB of flash and 512 bytes
of caller RAM with `wire` on a Cortex-M0+, for three series), without and with
the histogram kind; the logs-only profile's (about 3.9 KB and 480 bytes); and
every signal's together. To measure on your own toolchain, see
[`DEVELOPMENT.md`](DEVELOPMENT.md#footprint).

## Examples

- [`examples/leaf/`](../examples/leaf/) runs devices and a concentrator over
  UDP into the bundled collector, Tempo and Grafana stack.
- [`examples/leaf_mqtt/`](../examples/leaf_mqtt/) does the same over MQTT,
  with coreMQTT on the device side.
