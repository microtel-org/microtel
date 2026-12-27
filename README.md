# microtel

<p align="center">
  <img alt="microtel: 6.5 KB flash, 512 B RAM, no heap. OpenTelemetry for C++ that speaks OTLP/gRPC without linking gRPC. Tiny device, standard OTLP." src="site/assets/og.png" width="720">
</p>

An OpenTelemetry-compatible runtime and OTLP exporter for C++20, for traces,
metrics and logs. It speaks OTLP/gRPC and OTLP/HTTP-protobuf without linking
gRPC, abseil or the protobuf C++ runtime.

Website: <https://microtel-org.github.io/microtel/>

[![CI](https://github.com/microtel-org/microtel/actions/workflows/ci.yml/badge.svg)](https://github.com/microtel-org/microtel/actions)
[![release](https://img.shields.io/github/v/release/microtel-org/microtel)](https://github.com/microtel-org/microtel/releases/latest)
[![Quality Gate](https://sonarcloud.io/api/project_badges/measure?project=microtel-org_microtel&metric=alert_status)](https://sonarcloud.io/summary/new_code?id=microtel-org_microtel)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)](#install)
[![packages](https://img.shields.io/badge/packages-vcpkg%20port%20%7C%20Conan%20recipe%20%7C%20CPM-informational)](#install)
[![license](https://img.shields.io/badge/license-Apache%202.0-blue)](LICENSE)

microtel covers the part of the OpenTelemetry SDK that applications use day to
day. For traces: tracers, spans, context, W3C propagation, samplers, a batch
processor and resources. For metrics (supported from v1.3): all seven
instrument kinds, a periodic reader, both temporalities and views. For logs: a
`Logger`, trace correlation and bridges for spdlog, glog and log4cxx. One OTLP
exporter carries all three signals. Both OTLP protocols run over a
single nghttp2 HTTP/2 transport, with a serial HTTP/1.1 fallback for OTLP/HTTP
receivers that speak nothing else. The gRPC side is a small unary-RPC layer on
that transport, so picking gRPC over HTTP costs nothing extra in binary size.
In the project's benchmark against opentelemetry-cpp, a timed call that creates
and ends a span takes about **a third of the time** at the median;
[Performance](#performance) has the full comparison and its caveats.

**At a glance:** no gRPC, abseil or protobuf C++ runtime ·
OTLP/gRPC and OTLP/HTTP over one nghttp2 transport · an experimental C11
microcontroller client at about 6.5 KB of flash (Cortex-M4), 512 bytes of
caller-owned RAM and no heap · spans in about a third of opentelemetry-cpp's time
([caveats](#performance)).

```cpp
auto provider = microtel::SdkBuilder{}.WithEndpoint("http://localhost:4317")  // OTLP/gRPC
                    .WithProtocol(microtel::Protocol::Grpc)
                    .WithServiceName("checkout").Build().value();
auto tracer = provider->GetTracer("checkout.http", "1.0.0");
{
    auto span = tracer->StartSpan("GET /cart");
    span->SetAttribute("http.response.status_code", std::int64_t{200});
}  // ends here; exported in the background
(void)provider->Shutdown(std::chrono::seconds{5});
```

[Getting started](#getting-started) has the complete program with error
handling, and [How you use it](#how-you-use-it) and
[the leaf overview](#leaf-and-concentrator-tracing-for-microcontrollers) have
the architecture diagrams.

## Who is this for?

- **You're writing new C++ code.** Run the no-collector example in
  [Try it in five minutes](#try-it-in-five-minutes), then follow
  [Getting started](#getting-started) to install microtel and send your first
  span. [`examples/`](examples/README.md) has a runnable program per feature.
- **You're migrating from opentelemetry-cpp.** An experimental API shim routes
  existing `opentelemetry-cpp` call sites to microtel for a documented subset
  of the API. It is **not yet a drop-in replacement**: read the
  [shim caveats](#how-you-use-it) and the
  [migration guide](docs/migration-from-otel-cpp.md) before you start.
- **You're tracing microcontrollers or other constrained devices.**
  microtel-leaf (experimental) is a C11 library with no heap, and a microtel
  gateway running the experimental concentrator exports its spans to your
  collector. Start with
  [the leaf overview](#leaf-and-concentrator-tracing-for-microcontrollers),
  then [`leaf/README.md`](leaf/README.md) and the
  [`examples/leaf/`](examples/leaf/) and [`examples/leaf_mqtt/`](examples/leaf_mqtt/)
  examples.

**Documentation:** [docs/README.md](docs/README.md) is the index of every
document, grouped by audience. If something fails, start at
[troubleshooting](docs/troubleshooting.md).

## Try it in five minutes

The first path needs nothing running and prints its spans to the terminal.
The other two export to a local collector, Tempo and Grafana stack (Docker or
Podman) and end with a trace at <http://localhost:3000>. Tests are off, so the
build compiles only what the examples need. Start from a checkout:

```bash
git clone https://github.com/microtel-org/microtel.git && cd microtel
```

**No collector, no containers:**

```bash
cmake -S . -B build -DMICROTEL_BUILD_TESTS=OFF -DMICROTEL_BUILD_EXAMPLES=ON
cmake --build build -j"$(nproc)"
./build/examples/microtel_example_console_trace   # prints the spans it exported
```

An excerpt of what it prints (IDs and durations differ every run):

```
--- export request: 512 bytes of OTLP protobuf
resource service.name="microtel-console-example"
resource service.version="1.0.0"
scope microtel-console-example
  span example.db.query  kind=Internal  status=Unset  duration=3.062 ms
    …
  span example.request  kind=Server  status=Ok  duration=4.124 ms
    trace_id  78261a78b727de9cee8b30704a3d0032
    span_id   2c8a3578c5abc093
    attr      http.request.method="GET"
    attr      url.path="/api/widgets"
    attr      http.response.status_code=200
ForceFlush: Completed
batches_sent=1 batches_failed=0 rejected=0
```

[`examples/console_trace/`](examples/console_trace/) shows the full output and
how it works: the real pipeline, with the last hop swapped for a transport that
prints.

**C++ tracing:**

```bash
examples/stack/up.sh
cmake -S . -B build -DMICROTEL_BUILD_TESTS=OFF -DMICROTEL_BUILD_EXAMPLES=ON
cmake --build build -j"$(nproc)"
./build/examples/microtel_example_basic_trace     # prints the trace ID
```

**A leaf device and its gateway (experimental):**

```bash
examples/stack/up.sh
cmake -S . -B build -DMICROTEL_BUILD_TESTS=OFF -DMICROTEL_BUILD_EXAMPLES=ON \
      -DMICROTEL_BUILD_LEAF=ON -DMICROTEL_WITH_CONCENTRATOR=ON
cmake --build build -j"$(nproc)"
./build/examples/microtel_example_leaf_concentrator &   # the gateway, UDP :9310
./build/examples/microtel_example_leaf_udp_leaf         # a leaf; sends five payloads
```

You'll need a C++20 compiler, CMake 3.20+ and the OpenSSL, nghttp2 and zlib
development packages ([Getting started](#getting-started) has the install
lines). [`examples/`](examples/) explains each program and what to look for
in Grafana.

## Why it exists

`opentelemetry-cpp` with the OTLP/gRPC exporter brings in gRPC, abseil,
protobuf, c-ares and re2, which is megabytes of transitive dependencies and a
long build. For edge, embedded, air-gapped and CNF deployments that is often
enough to rule it out.

On the wire, gRPC is a thin layer over HTTP/2: a 5-byte length prefix, a few
headers, and a trailer carrying `grpc-status`. OTLP needs nothing else from
the gRPC library, so microtel implements just the wire protocol.

The runtime dependency closure is:

| Dependency | Purpose |
|---|---|
| nghttp2 | HTTP/2 transport for both OTLP protocols |
| OpenSSL | TLS and mTLS |
| zlib | gzip request compression and response decompression |
| upb (vendored, symbols renamed to `microtel_upb_*`) | OTLP protobuf encoding |
| spdlog (optional) | the opt-in `microtel_spdlog_bridge`, which forwards an application's spdlog messages into OTLP logs; microtel's own diagnostics go to stderr or a `SetLogSink` callback |

A CI symbol scan fails any PR whose shipped archives define or reference an
`absl::`, `grpc` or `google::protobuf::` symbol. Adding a runtime dependency
requires an [ICP](docs/icps/).

## Status

The current release is **v1.4.0**, and the project follows SemVer.
[SECURITY.md](.github/SECURITY.md) lists which versions get fixes.

| Area | Status |
|---|---|
| Traces | Supported. `Tracer` and `Span`; `StartAsCurrentSpan` with a thread-local context; W3C `traceparent`, `tracestate` and `baggage` inject/extract; head samplers (always on/off, trace-ID ratio, parent-based) and composable rule chains; batch span processor; process and host resource detectors; `HealthSnapshot` drop and queue counters. |
| Operations | Supported since v1.1. Runtime setters on `Provider` (`SetBatchOptions`, `SetSamplerRatio`, `SetMetricInterval`, `SetLogLevel`); several named providers in one process via `GetProvider(name)`; static headers and a `WithAuthProvider` callback; TLS, custom CA and mTLS; gzip; the `microtel::sugar` convenience layer. |
| Metrics | Supported from v1.3: all seven instruments, periodic reader, cumulative, delta and low-memory temporality presets mapped per instrument kind, cardinality limits, and views. Exemplars are not supported in v1.3 or v1.4 (see [Known limitations](#known-limitations)). Conformance-tested against the collector over both protocols. |
| Logs | Supported since v1.2: `Logger` and `LogRecord`, OTLP export over both protocols with retry, automatic trace/span correlation, conformance-tested against the collector, and bridges for spdlog, glog and log4cxx. |
| Leaf / concentrator | New in v1.2, experimental and off by default. A C11 leaf library for microcontrollers (about 6.5 KB of flash, no heap) and a `LeafReceiver` that turns a microtel process into a gateway for them; see [Leaf and concentrator](#leaf-and-concentrator-tracing-for-microcontrollers). Traces by default; metrics and logs, for v1.5, are compile-time switches. The C API may change in any 1.x minor. |
| Custom export transport | Experimental. `SdkBuilder::WithExportTransport` sends a full C++ Provider's OTLP requests through your own link (UART, CAN, UDP, MQTT…) instead of HTTP/2, for example to a concentrator. See [ICP 0036](docs/icps/0036-custom-export-transport.md). |
| opentelemetry-cpp API shim | Experimental, source-only and off by default. Routes existing `opentelemetry-cpp` API call sites to microtel for a documented subset of the API; **not yet a drop-in replacement** (see [How you use it](#how-you-use-it) and [migration-from-otel-cpp.md](docs/migration-from-otel-cpp.md)). |

Not supported: HTTP proxies, TLS below 1.2, and Windows. The [compatibility matrix](docs/compatibility-matrix.md) has
the full list, and [docs/roadmap.md](docs/roadmap.md) has what's next.

## Known limitations

- **Metric exemplars are not supported in v1.3 or v1.4.** The SDK does not capture
  them, and the OTLP encoder does not write them, so none reach the collector.
  Exemplars are outside the v1.3 compatibility promise: a later minor release
  that captures and exports them by default (#454) is not a breaking change
  ([ICP 0043](docs/icps/0043-exemplar-capture-off-in-v1.3.md)).

## How you use it

**New code: the microtel C++ API.** Build a `Provider` once at startup from
code, environment and an optional TOML file, then get tracers, meters and
loggers from it. Recording is `noexcept` and never waits on the network;
microtel's own threads batch, encode and send. [Getting started](#getting-started)
walks through it.

<p align="center">
  <img alt="Using microtel's C++ API: configuration feeds SdkBuilder, which builds a Provider once at startup; your code gets tracers, meters and loggers from it and records spans, metrics and logs on the hot path without blocking; microtel's background threads batch, encode and send them over OTLP gRPC or HTTP to a collector." src="docs/images/usage-cpp-api.svg" width="860">
</p>

**Existing opentelemetry-cpp code: the shim (experimental).** Call sites that
stay within the shim's supported subset of the `opentelemetry-cpp` API keep
working unchanged. You change one startup file to build a microtel `Provider`
and call `RegisterGlobally`, change your build to link the shim instead of
opentelemetry-cpp's SDK and exporters, and the gRPC, protobuf and abseil
dependencies leave your link.

> [!WARNING]
> **The shim is not yet a drop-in replacement for opentelemetry-cpp.** It
> covers traces, metrics and logs against the opentelemetry-cpp API (v1.28,
> ABI v1), but:
>
> - **Not available:** synchronous gauges (`CreateInt64Gauge` /
>   `CreateDoubleGauge`) and `Span::AddLink()` after start (both ABI v2),
>   bound instruments (`Counter::Bind()`), your own SDK subclasses such as a
>   `SpanProcessor`, custom histogram buckets, exporters other than OTLP
>   protobuf, HTTP proxies (ignored without a warning), opentelemetry-cpp's YAML
>   configuration file, and per-signal `OTEL_EXPORTER_OTLP_<SIGNAL>_*`
>   settings other than the endpoints (each is ignored with a warning; the
>   per-signal endpoints work when they share one host and port).
> - **Converted or dropped:** a `uint64` attribute above `INT64_MAX` becomes
>   a decimal string and a `uint64` measurement above it is dropped; byte-array
>   attributes become hex strings; `schema_url` on `GetTracer` and `GetLogger`,
>   logger attributes and numeric log event ids are dropped.
> - **Behaves differently:** an endpoint without a port means 4318 or 4317, not
>   80 or 443, so write the port; closing a tracer shuts down the whole provider,
>   and a plaintext `http://…:4318` endpoint is served over HTTP/1.1, one
>   request at a time.
> - **Build:** every target that includes an `opentelemetry/` header must link
>   `microtel_otelcpp_shim` so it is compiled with the same opentelemetry-cpp
>   ABI settings. A mismatch can link without an error and crash at run time.
>
> Four real applications run on it, compared with their originals
> ([results](docs/otelcpp-shim-applications.md)); ten, and a frozen API surface,
> are the gates for beta.
> [migration-from-otel-cpp.md](docs/migration-from-otel-cpp.md) has the steps,
> and lists every difference with the test behind it.

<p align="center">
  <img alt="Using microtel through the opentelemetry-cpp shim: existing call sites keep calling the header-only opentelemetry-cpp API; startup.cpp builds a microtel Provider and calls RegisterGlobally, so, within the supported subset of the API, the API's global providers resolve to the microtel shim, which exports through microtel over OTLP. The opentelemetry-cpp SDK, its exporters, gRPC, protobuf, abseil and libcurl are no longer linked." src="docs/images/usage-otelcpp-shim.svg" width="860">
</p>

## Install

Three ways to add microtel to a CMake project. Each one gives you the
`microtel::microtel` target. To build from source and `cmake --install`
instead, and for the system packages that FetchContent and CPM need (OpenSSL,
nghttp2, zlib, pkg-config), see [Getting started](#getting-started).

**vcpkg.** microtel isn't in the curated registry yet
([submission plan](docs/packaging/PR_VCPKG.md)). Use the overlay port from a
`master` checkout:

```bash
git clone https://github.com/microtel-org/microtel.git
vcpkg install microtel --overlay-ports=microtel/packaging/vcpkg/ports
```

```cmake
find_package(microtel CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE microtel::microtel)
```

**FetchContent.**

```cmake
include(FetchContent)
FetchContent_Declare(
    microtel
    GIT_REPOSITORY https://github.com/microtel-org/microtel.git
    GIT_TAG        v1.4.0
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(microtel)
target_link_libraries(my_app PRIVATE microtel::microtel)
```

**CPM.cmake.**

```cmake
CPMAddPackage("gh:microtel-org/microtel@1.4.0")
target_link_libraries(my_app PRIVATE microtel::microtel)
```

As a subproject, microtel builds only its libraries and `microtel-preflight`.
Tests, the header check and the spdlog bridge default to `OFF`, and configure
fetches only toml++. The usual options still apply: set them before
`FetchContent_MakeAvailable` (`set(MICROTEL_BUILD_LEAF ON)`), or pass
`OPTIONS "MICROTEL_BUILD_LEAF ON"` to `CPMAddPackage`.

## Getting started

microtel runs on Linux only (the I/O thread uses `epoll`); CI builds it as
C++20 and C++23 with GCC 13 and Clang 18 on Ubuntu x86_64. You need a C++20
compiler (GCC 13 or Clang 18 at minimum; older ones are not tested), CMake
3.20 or newer, `pkg-config`, and the OpenSSL, nghttp2 and zlib development
packages:

```bash
# Debian / Ubuntu
sudo apt-get install -y cmake ninja-build pkg-config libssl-dev libnghttp2-dev zlib1g-dev
# Fedora / RHEL
sudo dnf install -y cmake ninja-build pkgconf-pkg-config openssl-devel libnghttp2-devel zlib-devel
```

Get the latest release, then build and install it under your home directory,
which needs no `sudo`:

```bash
git clone --branch v1.4.0 https://github.com/microtel-org/microtel.git
cd microtel
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DMICROTEL_BUILD_TESTS=OFF
cmake --build build -j"$(nproc)"
cmake --install build --prefix "$HOME/.local/microtel"
```

Configuring fetches toml++ and spdlog (unless `-DMICROTEL_USE_SPDLOG=OFF`),
plus GoogleTest when tests are on. To use installed copies instead and build
offline, as a package manager does, add `-DMICROTEL_USE_SYSTEM_DEPS=ON`.
None of them end up in the installed package's link closure: toml++ is
always compiled header-only into microtel, even when the installed toml++ is
a library. The install puts the headers,
the static archives, the CMake package and the `microtel-preflight` tool under
the prefix. For a system-wide install, use a prefix such as `/opt/microtel`
and run that last command with `sudo`.

**Or install with vcpkg.** microtel isn't in vcpkg's curated registry yet; the
repository carries its own overlay port, so vcpkg needs a checkout to read it
from. Clone `master`, not a release tag: the port on `master` builds the
latest release, while a tag's own port still names the release before it,
because the port is bumped right after tagging. vcpkg then builds microtel and
its dependencies (OpenSSL, nghttp2, zlib, toml++, spdlog) from source, so the
development packages above aren't needed:

```bash
git clone https://github.com/microtel-org/microtel.git
vcpkg install microtel --overlay-ports=microtel/packaging/vcpkg/ports
```

Configure your application with vcpkg's toolchain file,
`-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`, in place of
the `CMAKE_PREFIX_PATH` below. Manifest mode, the experimental `leaf` and
`concentrator` features, and where `microtel-preflight` lands are in the
[port's README](packaging/vcpkg/ports/microtel/README.md).

For embedded Linux images built with the Yocto Project, add the
[`meta-microtel`](packaging/yocto/meta-microtel/README.md) layer and
`DEPENDS += "microtel"` in your recipe.

Then, in your application's directory, a `CMakeLists.txt` that finds the
installed package:

```cmake
cmake_minimum_required(VERSION 3.20)
project(my_app LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(microtel 1.1 REQUIRED CONFIG)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE microtel::microtel)
```

Point CMake at the install prefix when you configure:

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH="$HOME/.local/microtel"
cmake --build build
```

Link against `microtel::microtel` only. The per-layer targets
(`microtel::sdk`, `microtel::transport` and so on) are exported because a
static link needs them, but they can change without notice
([ICP 0020](docs/icps/0020-install-and-package-config.md)). Your link line
also needs zlib, OpenSSL and libnghttp2; `find_package(microtel)` locates
them (nghttp2 through pkg-config) as private dependencies, so they add no
include paths or definitions to your targets.

A minimal `main.cpp` that sends one span to a local collector:

```cpp
#include <microtel/provider.hpp>
#include <microtel/sdk_builder.hpp>
#include <microtel/span.hpp>
#include <microtel/tracer.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>

int main()
{
    // Build() returns microtel::Expected<std::shared_ptr<Provider>, ConfigError>.
    auto built = microtel::SdkBuilder{}
                     .WithEndpoint("http://localhost:4317")  // OTLP/gRPC, plaintext h2c
                     .WithProtocol(microtel::Protocol::Grpc)
                     .WithServiceName("checkout")
                     .WithServiceVersion("1.4.2")
                     .Build();
    if (!built)
    {
        std::cerr << "microtel: " << built.error().message << '\n';
        return 1;
    }
    const auto provider = *built;
    const auto tracer = provider->GetTracer("checkout.http", "1.4.2");

    {
        const auto span = tracer->StartSpan("GET /cart");
        span->SetAttribute("http.request.method", std::string{"GET"});
        span->SetAttribute("http.response.status_code", std::int64_t{200});
        span->SetStatus(microtel::StatusCode::Ok);
    }  // The span ends here and the batch processor exports it in the background.

    const microtel::Status flushed = provider->ForceFlush(std::chrono::seconds{5});
    // Completed means the queue drained; a batch the collector rejected also drains,
    // and a span it rejected via OTLP partial success is counted as a drop, not a failure.
    const microtel::HealthSnapshot health = provider->GetExporterHealth();
    const auto rejected = static_cast<std::size_t>(microtel::DropReason::PartialSuccessRejection);
    const bool delivered = flushed == microtel::Status::Completed && health.batches_failed == 0 &&
                           health.drop_counters[rejected] == 0;
    const microtel::Status shut = provider->Shutdown(std::chrono::seconds{5});
    return (delivered && shut == microtel::Status::Completed) ? 0 : 2;
}
```

The API does not throw. `StartSpan`, `SetAttribute`, `AddEvent` and `End` are
`noexcept`; on failure they drop the data and count the drop in
`Provider::GetExporterHealth()`. Initialization returns `microtel::Expected`
(`std::expected` on C++23, a vendored `tl::expected` on C++20), and
`ForceFlush`/`Shutdown` return a `microtel::Status` of `Completed`,
`TimedOut`, `AlreadyShutDown` or `Failed`. `Completed` is not a delivery
receipt: it means the queue drained, which is also true when the collector
rejected a batch. `GetExporterHealth().batches_failed` and
`last_error_message` say whether one was rejected. A collector can also
answer with OTLP partial success, accepting the request but rejecting some
or all of its spans: that batch counts as sent, and the rejected spans show
up only in the `DropReason::PartialSuccessRejection` entry of `drop_counters`.

Nothing touches the network until the first export. Call
`provider->Connect()` if you want a bad endpoint reported at startup. A span
without an explicit `StartSpanOptions{.parent = ...}` takes its parent from
the current context, which `StartAsCurrentSpan` sets for the lifetime of the
returned scope.

Metrics use the same provider. Attributes are a
`std::span<const microtel::KeyValue>`, and a braced list won't convert to one
in C++20, so keep them in a named container:

```cpp
#include <microtel/meter.hpp>
#include <array>

// SdkBuilder can also take .WithMetricInterval(std::chrono::seconds{60})
// and .WithMetricLimits({.max_cardinality = 2000}).
const auto meter = provider->GetMeter("checkout.http", "1.4.2");
const auto requests = meter->CreateCounter<std::int64_t>("http.server.requests");
const auto latency = meter->CreateHistogram<double>("http.server.duration", "", "ms");

const std::array<microtel::KeyValue, 2> attrs{{
    {.key = "http.request.method", .value = std::string{"GET"}},
    {.key = "http.response.status_code", .value = std::int64_t{200}},
}};
requests->Add(1, attrs);
latency->Record(4.2, attrs);
```

## Leaf and concentrator: tracing for microcontrollers

microtel also traces devices too small to run any OpenTelemetry SDK. Both parts
are experimental (see the note at the end of this section). **microtel-leaf**
is a C11 library that emits OTLP spans from a microcontroller. On a Cortex-M4
it adds about 6.5 KB of flash to the firmware image and needs 512 bytes of RAM
you allocate, about 0.8 KB of stack at its deepest call, and no heap. A
microtel **concentrator** on a nearby gateway exports the spans to your
collector.

A sensor node, a motor controller or a BLE tag usually can't run an
OpenTelemetry SDK. It has kilobytes of RAM, no heap, no threads, no TLS and
often no IP route to a collector, so its work never shows up in the traces of
the system around it. microtel splits the job in two:

<p align="center">
  <img alt="Devices running microtel-leaf send OTLP payload bytes over their own link (UART, CAN, BLE, UDP, MQTT) to a gateway, where LeafReceiver::Ingest feeds a microtel Provider that adds a per-device Resource, corrects clocks, and batches and exports over OTLP gRPC or HTTP to a collector or backend." src="docs/images/leaf-concentrator.svg" width="860">
</p>

The leaf builds spans in memory the caller owns and encodes them as a
standard OTLP `ExportTraceServiceRequest`. The concentrator is an ordinary
microtel `Provider` on the gateway: it ingests those bytes from whatever link
the devices already speak and exports every device's spans to your collector.
[How the leaf and concentrator fit together](leaf/README.md#how-the-leaf-and-concentrator-fit-together)
has the details.

Footprint of a minimal trace-only leaf (one span, one attribute, streamed),
as CI's `leaf-footprint` job measures it on every PR (release figures in
[docs/bench-results/leaf-footprint.md](docs/bench-results/leaf-footprint.md)):

| | wire backend (default) | upb backend |
|---|---|---|
| Flash, Cortex-M4 / Cortex-M0+ | **6.5 KB / 6.6 KB** | 14.3 KB / 14.6 KB |
| Leaf static RAM on Cortex-M | **0 bytes** | 65 bytes |
| Caller-owned RAM | **512 bytes** (256 state + 256 record buffer) | 2.5 KB (adds 2 KiB encode scratch) |
| Worst-case stack, encode, Cortex-M4 | **0.8 KB** | 2.9 KB |
| Heap | never (CI rejects any `malloc` reference) | only without `config.scratch` |
| Good fit for | microcontrollers | Linux-class boards |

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

[`leaf/README.md`](leaf/README.md) covers the rest: the gateway code,
per-device settings and time modes, building with just a C11 cross-compiler,
and choosing an encoder backend. [docs/leaf-concentrator-design.md](docs/leaf-concentrator-design.md)
has the design, and [`examples/leaf/`](examples/leaf/) (UDP) and
[`examples/leaf_mqtt/`](examples/leaf_mqtt/) (MQTT) run devices and a
concentrator into the bundled collector, Tempo and Grafana stack.

**The leaf and concentrator are experimental:** off by default, and the C API
may change in any 1.x minor. Traces came in v1.2; leaf metrics and logs, for
v1.5, are off until their switches are set
([`leaf/README.md`](leaf/README.md)). The roadmap stabilises the
API in v2.0 and adds reference ports for STM32 HAL, Zephyr and FreeRTOS in
v2.1.

## Examples

[`examples/`](examples/) has runnable programs and a collector, Tempo and
Grafana stack that runs under Docker or Podman; [Try it in five
minutes](#try-it-in-five-minutes) builds and runs them.
[`examples/README.md`](examples/README.md) lists every example and what it
shows, from basic tracing, context propagation and sampler chains to TLS,
auth, logs and the experimental leaf examples.

## Protocols and endpoints

Both protocols work against a stock OpenTelemetry Collector: OTLP/gRPC on
`:4317` (`grpc://`, `grpcs://`, or `http://` / `https://` with
`Protocol::Grpc`), and OTLP/HTTP on `:4318`, over TLS or plaintext.

OTLP/HTTP prefers HTTP/2. Over TLS it offers ALPN `h2,http/1.1`; over
plaintext it tries h2c first. Since v1.2.6 it falls back to HTTP/1.1 when the
receiver speaks only that, as the collector's plaintext `:4318` receiver does,
so `http://host:4318` works out of the box
([ICP 0042](docs/icps/0042-http1-fallback-for-otlp-http.md)). **HTTP/1.1 is
serial**: one keep-alive connection, one request at a time. For throughput,
use h2 (`https://host:4318` against a receiver that negotiates it) or OTLP/gRPC.
OTLP/gRPC needs HTTP/2 and never falls back.

Section 4 of the [compatibility matrix](docs/compatibility-matrix.md) has the
full table of endpoints and what each one speaks, and
[configuration.md](docs/configuration.md) §3.3 how each endpoint scheme
selects the protocol.

## Configuration

Each setting is resolved separately, highest precedence first: code
(`SdkBuilder::With*`), environment variables, a TOML file passed to
`SdkBuilder::FromFile(path)`, then built-in defaults. A value set in code can't
be overridden from the environment. microtel never searches for a config file
on its own. The standard `OTEL_EXPORTER_OTLP_*`, `OTEL_SERVICE_NAME` and
`OTEL_RESOURCE_ATTRIBUTES` variables work, and so do the per-signal endpoints
(`OTEL_EXPORTER_OTLP_TRACES_ENDPOINT` and the rest) when they share one host
and port, since every signal goes over one connection. Some `OTEL_*` variables
are ignored, including `OTEL_TRACES_SAMPLER`, `OTEL_BSP_*` and the other
per-signal exporter settings, which log a warning. [docs/configuration.md](docs/configuration.md) has every
setting with its environment variable, TOML key and default.

`microtel-preflight --preflight={connect|export} [config.toml]` resolves a
configuration the same way the SDK does and then attempts a real connection
or export, which is a quick way to check a deployment before it goes live.
`--preflight=export` exits 0 only if the span was exported and the collector
accepted it; a rejected batch exits 3 with the collector's error, and so does
a span the collector rejected via OTLP partial success.

## Build options

The defaults build the library and its tests. The options you are most likely
to set are `-DMICROTEL_BUILD_TESTS=OFF` for an install-only or cross build,
`-DMICROTEL_BUILD_EXAMPLES=ON`, `-DMICROTEL_USE_SYSTEM_DEPS=ON` for offline
and package-manager builds, and the experimental `MICROTEL_BUILD_LEAF`,
`MICROTEL_WITH_CONCENTRATOR` and `MICROTEL_BUILD_OTELCPP_SHIM`.
[docs/build-options.md](docs/build-options.md) lists every option with its
default and effect.

## Performance

In the project's benchmark of microtel v1.4.0 against opentelemetry-cpp v1.30.0
on the same host, with CPU frequency boost off:

- **Span emit time:** one timed call that creates and ends a span takes
  214 ns at the median against 716 ns over OTLP/HTTP, about **3× less**
  (472 ns against 3 269 ns, about 7×, at p95). Over OTLP/gRPC it is 211 ns
  against 564 ns, 2.7× less. The HTTP ratio, 3.35×, is up from 2.95× in the
  v1.2.6 snapshot because opentelemetry-cpp's HTTP SUT measured 13% slower
  for a reason not yet found; microtel's own time did not change.
  The timed call is the benchmark's whole `EmitSpan()`: `StartSpan`, `End()`
  and the harness's own overhead (a virtual call, a counter increment and two
  clock reads). The profile sets no attributes.
- **Size:** stripped, with Ubuntu 24.04 packages, the telemetry stack the
  benchmark loads is **1.3 MB** with microtel against **13.5 MB** (10.4×) with
  opentelemetry-cpp's OTLP/gRPC exporter (gRPC, protobuf, Abseil, c-ares, re2
  and its OTLP proto libraries), on top of the same **12.0 MB** of OpenSSL,
  zlib and the C/C++ runtime that both load.
  [docs/bench-results/sizes/](docs/bench-results/sizes/library-sizes.md) has
  the per-library breakdown and how it was measured.
- **Flush:** per 10,000 spans, microtel flushes in 1.9 ms over OTLP/gRPC
  against opentelemetry-cpp's 2.3 ms, and in 3.3 ms over OTLP/HTTP against
  its 2.2 ms. At its default queue size opentelemetry-cpp also drops 11–14% of
  the spans in each sample; microtel delivers all of them.

Those figures come from hot-loop traces exporting to a local blackhole sink
over a container network, on one host, `performance` governor, boost off. [docs/bench-results/](docs/bench-results/README.md) has the summary
table, the committed snapshot it is read off, the method and how to reproduce
it; the experimental leaf's flash, RAM and stack are in
[docs/bench-results/leaf-footprint.md](docs/bench-results/leaf-footprint.md).

## Documentation

**[Full documentation index](docs/README.md)**: every document, grouped into
using microtel, microcontrollers (the experimental leaf), and contributing and design.

**[Troubleshooting](docs/troubleshooting.md)**: an error message, warning,
health counter or exit code, and what to do about it.

Highlights for users: [configuration](docs/configuration.md),
[compatibility matrix](docs/compatibility-matrix.md),
[interop matrix](docs/interop-matrix.md) (tested collectors and backends),
[auth callback recipes](docs/auth-callback-recipes.md) (OAuth2 and AWS SigV4),
[migrating from opentelemetry-cpp](docs/migration-from-otel-cpp.md), the
[leaf library](leaf/README.md) and [leaf footprint](docs/bench-results/leaf-footprint.md), and the
[error](docs/error-model.md), [threading](docs/threading-model.md) and
[memory](docs/memory-model.md) models.

Highlights for contributors: the
[roadmap](docs/roadmap.md), [architecture](docs/architecture.md), the
locked [interface contracts](docs/interfaces.md),
[metrics design](docs/metrics-design.md),
[leaf / concentrator design](docs/leaf-concentrator-design.md), the [ICPs](docs/icps/) that record
design decisions, and the rest of [docs/](docs/README.md) (coding standards, sequence
diagrams).

## Contributing

Read [CONTRIBUTING.md](.github/CONTRIBUTING.md) first; it covers the TDD gates and
the interface-change process. [docs/development.md](docs/development.md) maps
each source directory to its owner. AI coding agents should also read
[CLAUDE.md](CLAUDE.md). To build and test from a checkout:

```bash
cmake -S . -B build -DMICROTEL_BUILD_TESTS=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

Report vulnerabilities privately as described in [SECURITY.md](.github/SECURITY.md).
The release procedure is in [docs/releasing.md](docs/releasing.md).

## License

Apache 2.0, the same as the OpenTelemetry ecosystem. It carries an explicit
patent grant, which matters for protocol-implementing code. See
[LICENSE](LICENSE), [NOTICE](NOTICE) and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
