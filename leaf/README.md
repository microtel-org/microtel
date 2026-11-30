# `leaf/` — microtel-leaf

A C11 library that builds spans in caller-owned memory and encodes them as an
OTLP `ExportTraceServiceRequest`, for devices too small for the C++ runtime.
The application sends the bytes to a concentrator (`LeafReceiver`); the leaf
starts no thread, does no I/O and never allocates. **Experimental in v1.2.**

This page is for firmware authors using the leaf. Working on the leaf itself
(its sources, tests, golden vectors, fuzzing and CI jobs) is covered in
[`DEVELOPMENT.md`](DEVELOPMENT.md).

Design: [`docs/leaf-concentrator-design.md`](../docs/leaf-concentrator-design.md)
§1 (API) and §2 (backends).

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
- **Metrics and logs have no functions yet.** Their switches are in place;
  their APIs arrive with leaf metrics (#566) and leaf logs (#569). Until then
  a leaf without traces has only the core: init, `clock_sync`, the counters
  and free.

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
`leaf/src/leaf_*.c` and the two files of your backend, each with
`-DMICROTEL_LEAF_BACKEND_ENCODE=microtel_leaf_internal_encode_<backend>` and
your signal switches. Each file compiles to nothing when its signal is off, so
compiling all of them is always correct:

| File | Holds | Compiled to code when |
|---|---|---|
| `leaf_core.c`, `leaf_time.c`, `leaf_payload.c` | the core: state, init, clock, payload header | always |
| `leaf_region.c` | the append-only region | metrics or logs |
| `leaf_arena.c`, `leaf_trace.c` | spans and their record buffer | traces |
| `backend_<backend>.c` | the backend's shared writers | always |
| `backend_<backend>_trace.c` | the backend's trace request | traces |

wire: `leaf/src/backend_wire.c` and `leaf/src/backend_wire_trace.c`, and
nothing else.

upb: `leaf/src/backend_upb.c` and `leaf/src/backend_upb_trace.c` with
`-include third_party/upb/microtel_upb_rename.h`, and the sources of
`third_party/utf8_range/`, `third_party/upb/` and the trace protos under
`gen/` listed in their `CMakeLists.txt`, each with the same `-include`;
include paths `gen`, `third_party/upb` and `third_party/utf8_range`. A
firmware without traces links no trace mini-table when it links the generated
code from an archive or with `--gc-sections`.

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
target. To measure on your own toolchain, see
[`DEVELOPMENT.md`](DEVELOPMENT.md#footprint).

## Examples

- [`examples/leaf/`](../examples/leaf/) runs devices and a concentrator over
  UDP into the bundled collector, Tempo and Grafana stack.
- [`examples/leaf_mqtt/`](../examples/leaf_mqtt/) does the same over MQTT,
  with coreMQTT on the device side.
