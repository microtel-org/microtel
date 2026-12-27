# Migrating from opentelemetry-cpp

You have C++ code that calls the `opentelemetry-cpp` API, and you want microtel
underneath it instead of opentelemetry-cpp's SDK and exporters, without gRPC,
protobuf, abseil and libcurl in your build. microtel's **shim** does that: it
implements the opentelemetry-cpp API on top of microtel.

**What you change:** the code that builds the SDK at startup, and your build
files. **What you keep:** every call that starts a span, records a measurement or
writes a log.

<p align="center">
  <img alt="Using microtel through the opentelemetry-cpp shim: existing call sites keep calling the header-only opentelemetry-cpp API; startup.cpp builds a microtel Provider and calls RegisterGlobally, so the API's global providers resolve to the microtel shim, which exports through microtel over OTLP. The opentelemetry-cpp SDK, its exporters, gRPC, protobuf, abseil and libcurl are no longer linked." src="images/usage-otelcpp-shim.svg" width="860">
</p>

> [!WARNING]
> **The shim is experimental** ([Tier 3](compatibility-matrix.md)). It covers a
> documented part of the API, and some things behave differently. Read [Before you
> start](#before-you-start), and [compare the two builds at your
> collector](#4-check-it-at-the-collector) before production.

This guide describes **v1.5.0**. The shim in v1.4.0 and earlier has faults that
v1.5.0 fixes: logs written inside a span carried no trace id, `Logger::Enabled`
was always false, a short-lived process lost its metrics and logs, and sampling was
wrong with a parent-based sampler or a ratio below 1.

- [Before you start](#before-you-start)
- [1. Change the startup code](#1-change-the-startup-code)
- [2. Change the build](#2-change-the-build)
- [3. Check your configuration](#3-check-your-configuration)
- [4. Check it at the collector](#4-check-it-at-the-collector)
- [What the shim covers](#what-the-shim-covers)
- [What is converted, dropped or different](#what-is-converted-dropped-or-different)
- [Known gaps](#known-gaps)
- [Worked examples](#worked-examples)
- [If the build fails, or the program crashes](#if-the-build-fails-or-the-program-crashes)
- [Reference: every difference, with its test](#reference-every-difference-with-its-test)

## Before you start

You need Linux, C++20, and GCC 13 or Clang 18 with libstdc++ 13 or newer. An older
compiler fails on `<format>`
([#647](https://github.com/microtel-org/microtel/issues/647)).

The shim is **not for you yet** if you depend on any of these:

| You use | Why it stops you |
|---|---|
| opentelemetry-cpp's ABI v2, synchronous gauges (`CreateInt64Gauge`, `CreateDoubleGauge`) or `Span::AddLink()` | The shim implements ABI v1 only. For a gauge, an observable gauge works |
| Bound instruments (`Counter::Bind()`) | Not implemented |
| Histogram buckets, an aggregation or a description set with a **view** | `WithView` can rename a metric, keep only some attributes, or drop it, nothing more ([#661](https://github.com/microtel-org/microtel/issues/661), [#298](https://github.com/microtel-org/microtel/issues/298)). Every histogram gets OpenTelemetry's 15 default boundaries, 0 to 10,000, which suit milliseconds and not seconds |
| An HTTP proxy to reach the collector | `HTTP_PROXY`, `HTTPS_PROXY` and `NO_PROXY` are **ignored without a warning**. opentelemetry-cpp honours them |
| OTLP as JSON (`http/json`) | microtel sends protobuf only, and `Build()` fails |
| Your own `SpanProcessor`, `SpanExporter`, `LogRecordProcessor`, `MetricReader` or other SDK subclass | They belong to the SDK that you are removing |
| The Prometheus, ostream, file, Zipkin or Elasticsearch exporter | microtel exports OTLP only. A collector can convert it |
| opentelemetry-cpp's YAML configuration file | Not read. Use `SdkBuilder`, environment variables or [`microtel.toml`](configuration.md) |
| Different collectors for different signals from one provider | One provider sends everything over one connection |

## 1. Change the startup code

Find the code that builds your `TracerProvider`, `MeterProvider` and
`LoggerProvider`. Replace all of it with one microtel `Provider`, and register that:

```cpp
// startup.cpp: the one source file that changes.
#include "adapters/otelcpp/global_registration.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"

#include <chrono>
#include <iostream>
#include <memory>

void RunApplication();  // your code, unchanged

int main()
{
    auto provider = microtel::SdkBuilder()
                        .WithEndpoint("http://localhost:4318")  // no /v1/traces
                        .WithServiceName("my-service")
                        .Build();
    if (!provider)
    {
        std::cerr << "telemetry is off: " << provider.error().message << '\n';
    }
    else
    {
        microtel::adapters::otelcpp::RegisterGlobally(*provider);
    }

    RunApplication();

    if (provider)
    {
        // Sends what is still queued, for all three signals.
        (void)(*provider)->Shutdown(std::chrono::seconds(5));
    }
}
```

After `RegisterGlobally`, the API's global tracer, meter and logger providers are
microtel's, in every translation unit. If `Build()` fails, the API keeps its own
no-op providers and the application runs without telemetry.

Leave out `WithEndpoint` and `WithServiceName` to use `OTEL_EXPORTER_OTLP_ENDPOINT`
and `OTEL_SERVICE_NAME`; a value set in code wins over the environment. **One
endpoint is required**: opentelemetry-cpp falls back to `http://localhost:4318`,
and microtel's `Build()` fails instead.

> [!CAUTION]
> **Always write the port.** Without one, microtel connects to **4318** (OTLP/HTTP)
> or **4317** (OTLP/gRPC), even for `https://`, where opentelemetry-cpp uses 443 or
> 80. If your collector is behind a load balancer or is a hosted service, turn
> `https://otlp.example.com` into `https://otlp.example.com:443`. `Build()` accepts
> either, and microtel **logs no failed export**: look at
> `GetExporterHealth().last_error_message`, such as `connection refused`, which does
> not name the port. To fail at startup instead, call `Connect()` and check its result.
> ([#659](https://github.com/microtel-org/microtel/issues/659))

`RegisterGlobally` keeps the provider alive until the process ends. To build another
one, in a test or a reload, shut the first one down, call `UnregisterGlobally()` and
let go of your own pointers, cached tracers included; otherwise `Build()` fails with `a live provider is
already registered`.

### What your old setup becomes

| opentelemetry-cpp SDK | microtel |
|---|---|
| `OtlpHttpExporterOptions::url`, `OtlpHttpMetricExporterOptions::url` | `WithEndpoint`, with the base URL only: remove `/v1/traces` or `/v1/metrics`, and write the port. Code cannot give one signal's full URL; the environment can ([#649](https://github.com/microtel-org/microtel/issues/649)) |
| `OtlpGrpcExporterOptions` with `endpoint = "collector:4317"` | `WithEndpoint("http://collector:4317")`, or `https://` if `use_ssl_credentials` was set, **and** `WithProtocol(microtel::Protocol::Grpc)`. A URL without a scheme fails; without the protocol, microtel speaks OTLP/HTTP to that port |
| Exporter headers, TLS files, timeout | `WithHeaders`, `WithTls`, `WithTimeouts`. Certificates come from files, not from strings in memory |
| `Resource::Create` | `WithServiceName`, `WithServiceVersion`, `WithResource` |
| `BatchSpanProcessorOptions`, `BatchLogRecordProcessorOptions` | `WithBatch`, for both |
| `PeriodicExportingMetricReaderOptions::export_interval_millis` | `WithMetricInterval` |
| `ParentBasedSampler`, `TraceIdRatioBasedSampler` and so on | `WithSampler(microtel::MakeParentBasedSampler(microtel::MakeTraceIdRatioSampler(0.1)))` |
| `MeterProvider::AddView` | `WithView`, only to rename, filter attributes or drop. [No buckets, aggregation or description](#before-you-start) |
| `SetGlobalPropagator(...)` | **Keep it.** Propagators, baggage, context and the semantic-convention constants are part of the API |
| `ForceFlush` or `Shutdown` on each SDK provider, or a cast of the global provider to the SDK's class | One `ForceFlush` or `Shutdown` on the microtel `Provider` |
| `OPENTELEMETRY_SDK_VERSION` | `OPENTELEMETRY_VERSION` |
| Two SDKs with different resources, such as one for traces and one for metrics | Two microtel providers, each with its own `WithProfileName`. Register each signal yourself with `MakeTracerProvider`, `MakeMeterProvider` or `MakeLoggerProvider` |

`WithTls`, `WithTimeouts` and `WithBatch` each replace a whole group of settings: a
field that you leave out gets its default, not the value from the environment or
`microtel.toml`.

Also remove `#include` lines for `opentelemetry/sdk/...` and
`opentelemetry/exporters/...` everywhere. Those headers are no longer there.

## 2. Change the build

Remove `find_package(opentelemetry-cpp)` and every `opentelemetry-cpp::...`
library. Then add microtel in one of the four ways below. Each gives you the same two
targets, and there are two rules:

> 1. **Every target with a source file that includes an `opentelemetry/` header links
>    `microtel_otelcpp_shim`.** It brings headers and settings, and no library.
> 2. **The target with the startup code also links `microtel::microtel`**, and only
>    that one. In a second shared library it would be a second copy of the SDK.

The settings are two definitions that change the API's types:
`OPENTELEMETRY_STL_VERSION=2020` and `OPENTELEMETRY_ABI_VERSION_NO=1`.
**A target built with other values can link without an error and then crash**, for
example one that still finds the headers of an installed opentelemetry-cpp
([#657](https://github.com/microtel-org/microtel/issues/657)).

> [!NOTE]
> v1.5.0 is not released yet. Until it is, use FetchContent with `GIT_TAG master`;
> the vcpkg port and the Conan recipe build v1.4.0.

The examples have an application `my_app` and a library `my_library` that both
include `opentelemetry/` headers. The startup code is in `my_app`. If yours is in a
library, link `microtel::microtel` there instead.

### FetchContent

You need the development packages of OpenSSL, nghttp2 and zlib, and `pkg-config`.

```cmake
include(FetchContent)
FetchContent_Declare(
    microtel
    GIT_REPOSITORY https://github.com/microtel-org/microtel.git
    GIT_TAG        v1.5.0
    GIT_SHALLOW    TRUE)
set(MICROTEL_BUILD_OTELCPP_SHIM ON CACHE BOOL "" FORCE)
set(MICROTEL_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(microtel)

target_link_libraries(my_library PRIVATE microtel_otelcpp_shim)
target_link_libraries(my_app     PRIVATE microtel_otelcpp_shim microtel::microtel my_library)
```

`MICROTEL_BUILD_OTELCPP_SHIM` makes microtel fetch opentelemetry-cpp's header-only
API, v1.28.0, and nothing else of it. `MICROTEL_WARNINGS_AS_ERRORS` is on by default
even in your build, and GCC 15 stops on a false warning
([#630](https://github.com/microtel-org/microtel/issues/630)). If microtel goes into
a shared library, also set `CMAKE_POSITION_INDEPENDENT_CODE` to `ON` first.

### CPM

The same packages are needed.

```cmake
CPMAddPackage(
    URI "gh:microtel-org/microtel@1.5.0"
    OPTIONS "MICROTEL_BUILD_OTELCPP_SHIM ON" "MICROTEL_WARNINGS_AS_ERRORS OFF")

target_link_libraries(my_library PRIVATE microtel_otelcpp_shim)
target_link_libraries(my_app     PRIVATE microtel_otelcpp_shim microtel::microtel my_library)
```

### vcpkg and Conan: define the shim target once

A package has microtel's libraries and the shim's headers, but **no shim target**
([#662](https://github.com/microtel-org/microtel/issues/662)): the shim has to be compiled in your build, against your settings
([ICP 0014](icps/0014-otelcpp-shim-and-rule-13.md)). Save this as
`cmake/MicrotelOtelcppShim.cmake`. It defines the target that the other two ways give
you:

```cmake
# cmake/MicrotelOtelcppShim.cmake
find_package(microtel CONFIG REQUIRED)

# opentelemetry-cpp's header-only API. SOURCE_SUBDIR names a directory without a
# CMakeLists.txt, so none of its SDK or exporters is configured or built.
include(FetchContent)
FetchContent_Declare(
    opentelemetry_cpp_api
    GIT_REPOSITORY https://github.com/open-telemetry/opentelemetry-cpp.git
    GIT_TAG        v1.28.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  api/include)
FetchContent_MakeAvailable(opentelemetry_cpp_api)

find_path(MICROTEL_SHIM_INCLUDE_DIR adapters/otelcpp/global_registration.hpp
    PATH_SUFFIXES microtel-shim REQUIRED)

add_library(microtel_otelcpp_shim INTERFACE)
# microtel's headers, but not its libraries.
target_include_directories(microtel_otelcpp_shim SYSTEM INTERFACE
    ${opentelemetry_cpp_api_SOURCE_DIR}/api/include
    ${MICROTEL_SHIM_INCLUDE_DIR}
    $<TARGET_PROPERTY:microtel::microtel,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(microtel_otelcpp_shim INTERFACE
    OPENTELEMETRY_STL_VERSION=2020
    OPENTELEMETRY_ABI_VERSION_NO=1)
target_compile_features(microtel_otelcpp_shim INTERFACE cxx_std_20)
```

And in your `CMakeLists.txt`:

```cmake
include(cmake/MicrotelOtelcppShim.cmake)

target_link_libraries(my_library PRIVATE microtel_otelcpp_shim)
target_link_libraries(my_app     PRIVATE microtel_otelcpp_shim microtel::microtel my_library)
```

Without network access at configure time, point
`FETCHCONTENT_SOURCE_DIR_OPENTELEMETRY_CPP_API` at a checkout of opentelemetry-cpp
v1.28.0. You also need `pkg-config`, which microtel's package uses to find nghttp2.

Do not take the API from vcpkg's or Conan's `opentelemetry-cpp` package: it brings
the SDK and its dependencies back, and may be built with other settings.

### vcpkg

microtel is not in vcpkg's registry yet, so point vcpkg at the port in a checkout of
`master`:

```bash
git clone https://github.com/microtel-org/microtel.git
vcpkg install microtel --overlay-ports=microtel/packaging/vcpkg/ports
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build build
```

For a `vcpkg.json` manifest, see the [port's README](../packaging/vcpkg/ports/microtel/README.md).

### Conan

microtel is not in Conan Center yet either. Build the recipe from a checkout of
`master` into your local cache:

```bash
git clone https://github.com/microtel-org/microtel.git
conan create microtel/packaging/conan/recipes/microtel/all --version=1.5.0 \
      -s compiler.cppstd=20 --build=missing
```

Add it to your `conanfile.txt`:

```ini
[requires]
microtel/1.5.0

[generators]
CMakeDeps
CMakeToolchain
```

```bash
conan install . --output-folder=build -s compiler.cppstd=20 --build=missing
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### What leaves your build

| | opentelemetry-cpp SDK and OTLP exporter | microtel and the shim |
|---|---|---|
| gRPC library | Needed for OTLP/gRPC | Never |
| protobuf C++ runtime | Needed | Never: microtel encodes with a vendored, renamed upb |
| libcurl | Needed for OTLP/HTTP | Never: nghttp2 for both protocols |
| abseil | In the API's own headers by default (`WITH_STL=OFF`): 30 headers | None, with the shim target's `OPENTELEMETRY_STL_VERSION=2020` |

gRPC or protobuf that your application uses for its own purposes stays, of course.

## 3. Check your configuration

microtel reads the environment variables that most deployments set. The full list,
with the matching `SdkBuilder` calls and `microtel.toml` keys, is in
[`configuration.md`](configuration.md).

| Variable | With microtel |
|---|---|
| `OTEL_SERVICE_NAME`, `OTEL_RESOURCE_ATTRIBUTES` | Same |
| `OTEL_EXPORTER_OTLP_ENDPOINT` | Same, but **write the port** ([why](#1-change-the-startup-code)), and there is no default |
| `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT`, `_METRICS_ENDPOINT`, `_LOGS_ENDPOINT` | Same, if all endpoints share one scheme, host and port, and you write the port. Otherwise `Build()` fails |
| `OTEL_EXPORTER_OTLP_PROTOCOL` | `grpc` or `http/protobuf`, for all signals at once. `http/json` fails |
| `OTEL_EXPORTER_OTLP_HEADERS`, `_TIMEOUT`, `_COMPRESSION`, `_CERTIFICATE` | Read, for all signals at once |
| The same settings for one signal, such as `OTEL_EXPORTER_OTLP_TRACES_HEADERS` | **Ignored**, with one warning each |
| `OTEL_METRIC_EXPORT_INTERVAL` | Same |
| `OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE` | Read. opentelemetry-cpp 1.28 and 1.30 ignore it, so a value that you already set starts to work |
| `OTEL_BSP_*`, `OTEL_BLRP_*` | **Not read.** Use `WithBatch` |
| `OTEL_EXPORTER_OTLP_CLIENT_CERTIFICATE`, `_CLIENT_KEY` | **Not read.** Use `WithTls` |
| `OTEL_EXPORTER_OTLP_INSECURE` | **Not read.** `http://` or `https://` in the endpoint decides |
| `HTTP_PROXY`, `HTTPS_PROXY`, `NO_PROXY` | **Not read** |
| `OTEL_SDK_DISABLED`, `OTEL_CONFIG_FILE`, `OTEL_METRIC_EXPORT_TIMEOUT`, `OTEL_CPP_*` | **Not read** |
| `OTEL_TRACES_SAMPLER` | Not read. opentelemetry-cpp does not read it either |

**Values are strict.** Write them in lower case: `GRPC` or `DELTA` makes `Build()`
fail, and `GZIP` sends uncompressed without a warning
([#660](https://github.com/microtel-org/microtel/issues/660)). A list with a broken entry, such as
`OTEL_RESOURCE_ATTRIBUTES=a=1,b`, or a header that microtel sets itself, such as
`host`, also makes `Build()` fail. Print the error, as the startup code above does:
otherwise all telemetry is gone without a trace.

`http://collector:4318` works as before. microtel tries HTTP/2 first and falls back
to HTTP/1.1, which it uses for **one request at a time**. For high volume use
`http://collector:4317` with `OTEL_EXPORTER_OTLP_PROTOCOL=grpc`, or `https://`.

## 4. Check it at the collector

Run the old and the new build with the same input, and compare what a collector
receives. Save this as `collector.yaml`:

```yaml
receivers:
  otlp:
    protocols:
      http:
        endpoint: 0.0.0.0:4318
      grpc:
        endpoint: 0.0.0.0:4317
exporters:
  file/traces:
    path: /out/traces.jsonl
  file/metrics:
    path: /out/metrics.jsonl
  file/logs:
    path: /out/logs.jsonl
service:
  pipelines:
    traces:
      receivers: [otlp]
      exporters: [file/traces]
    metrics:
      receivers: [otlp]
      exporters: [file/metrics]
    logs:
      receivers: [otlp]
      exporters: [file/logs]
```

Start it, run the old build against `http://localhost:4318`, and stop it with Ctrl-C.
Then do the same for the new build with `after` in place of `before`. (With Docker,
use `docker` for `podman`.)

```bash
mkdir -p before after
podman run --rm --user 0:0 -p 127.0.0.1:4318:4318 -p 127.0.0.1:4317:4317 \
    -v "$PWD/collector.yaml:/etc/collector.yaml:ro,Z" -v "$PWD/before:/out:Z" \
    docker.io/otel/opentelemetry-collector-contrib:0.160.0 --config=/etc/collector.yaml
```

Each file has one JSON object per request.

| Compare | Expect |
|---|---|
| Number of spans, log records, and the total of each counter | Equal. **Check this first**: a missing signal looks like a clean comparison |
| Span names, kinds, attributes, events, links and status | Equal, apart from the [conversions](#what-is-converted-dropped-or-different) |
| Trace and parent ids for a request with a `traceparent` header | Equal trace id; the parent is the caller's span |
| Which requests are recorded, and the headers of calls that your application makes | The same decision for a sampled and an unsampled caller |
| Log records written inside a span | They carry that span's ids |
| Metric names, units, temporality, histogram boundaries, and the attributes of each series | Equal, unless a view set them |
| Resource attributes | Equal, without `telemetry.sdk.*` ([#631](https://github.com/microtel-org/microtel/issues/631)) |
| Instrumentation scope name and version | Equal, unless you passed `OPENTELEMETRY_SDK_VERSION` |
| A run that ends quickly | Everything arrived. Call `Shutdown` before `main` returns |

These differences are harmless: microtel's spans say in their OTLP flags whether the
parent is remote, and it does not set the W3C flag for a random trace id
([#632](https://github.com/microtel-org/microtel/issues/632)).

The scripts in [`examples/otel-demo-currency`](../examples/otel-demo-currency/) and
[`examples/otelcpp-apps`](../examples/otelcpp-apps/) do this comparison field by
field, and fail on an empty or incomplete capture. Copy one as a start.

**If something is missing**, ask the process:

- `Provider::GetExporterHealth()` has batches sent and failed, drop counters and the
  last error message. microtel prints nothing when a collector cannot be reached.
  `connection refused` or a timeout with a correct host often means a [missing
  port](#1-change-the-startup-code).
- `microtel::adapters::otelcpp::GetShimDiagnostics()` counts what the shim itself
  left out.
- [`troubleshooting.md`](troubleshooting.md) explains the messages.

## What the shim covers

The opentelemetry-cpp API v1.28, ABI v1.

| Part of the API | Covered |
|---|---|
| Traces | `GetTracer`, `StartSpan` with attributes, links, kind, parent and start time; `Scope` and `WithActiveSpan`; every ABI v1 method of `Span` |
| Metrics | All 12 ABI v1 instruments: counters, histograms and up-down counters, and their observable forms with observable gauges |
| Logs | `GetLogger`, `CreateLogRecord` and `EmitLogRecord`, the `Info`, `Error` and similar helpers, and `Enabled` |
| Propagation, baggage, context, semantic conventions | The API's own code, unchanged |

[Not available](#before-you-start): what ABI v2 adds, bound instruments, and
opentelemetry-cpp's YAML configuration.

## What is converted, dropped or different

The rule is to **preserve or omit, never invent**: a converted value is exact, or it
is absent.

| You send | What arrives |
|---|---|
| A `uint64_t` attribute above `INT64_MAX` | Its exact decimal digits, as a string. If one element of an array is that large, every element becomes a string |
| A byte-array attribute | A lowercase hex string. One over 2048 bytes is left out and counted |
| A `uint64_t` measurement above `INT64_MAX` | Dropped and counted |
| A numeric log event id | Dropped. The event name arrives |
| `schema_url` for a tracer or logger, and logger attributes | Dropped. A meter's `schema_url` arrives |
| The context argument of `Add` and `Record` | Ignored: microtel has no exemplars |

| You do | What happens |
|---|---|
| `Tracer::Close` | Shuts down the **whole provider**: traces, metrics and logs. opentelemetry-cpp only flushes spans |
| `Tracer::ForceFlush` | Flushes all three signals, not only spans |
| Flush or close with a timeout of 0 | Does not wait. opentelemetry-cpp waits without limit |
| `RemoveCallback`, or destroy an observable instrument | Waits for a callback that is running, as opentelemetry-cpp does. **Do not hold a lock that the callback takes**: both would wait forever |
| Flush or shut down from inside an observable callback | Hangs, or ends the process ([#663](https://github.com/microtel-org/microtel/issues/663)). Do it elsewhere |
| Use a parent-based sampler | It follows the caller's decision, and asks the root sampler only when there is no caller, as opentelemetry-cpp does by default. Separate samplers for each parent case are not available |
| Sample fewer than all traces | A span that is not sampled still has ids and passes its context on, marked as not sampled. Such a span costs no allocation until 65,536 of them are alive at once |
| Give a sampler or a span limit | Set it on `SdkBuilder`. A log record keeps at most 128 attributes, which cannot be changed. If you change `attribute_value_length_limit`, pass the same value to `RegisterGlobally` |
| Throw from an observable callback | Caught and counted; the other callbacks still run |

[The reference](#reference-every-difference-with-its-test) has the details.

## Known gaps

Open issues that a migration can meet:

| Gap | What to do |
|---|---|
| [#630](https://github.com/microtel-org/microtel/issues/630): microtel's `-Werror` is on in your build | Set `MICROTEL_WARNINGS_AS_ERRORS` to `OFF`, as above. The vcpkg port and the Conan recipe do |
| [#631](https://github.com/microtel-org/microtel/issues/631): no `telemetry.sdk.name`, `.language` or `.version` | If a dashboard needs them, add them with `WithResource` |
| [#632](https://github.com/microtel-org/microtel/issues/632): the W3C random trace-id flag is not set | Nothing, in most cases |
| [#636](https://github.com/microtel-org/microtel/issues/636): running out of memory inside a shim call ends the process | Nothing |
| [#645](https://github.com/microtel-org/microtel/issues/645): setting an attribute twice sends the key twice | Set it once. opentelemetry-cpp 1.27 does the same |
| [#646](https://github.com/microtel-org/microtel/issues/646): an instrument that recorded nothing is sent without data points | Nothing. Prometheus logs a warning and drops it |
| [#647](https://github.com/microtel-org/microtel/issues/647): GCC 11 fails on `<format>`, without a clear message | Use GCC 13 or Clang 18 |
| [#648](https://github.com/microtel-org/microtel/issues/648): after `Shutdown` times out, destroying the provider waits for the export in flight, up to 10 seconds. After `RegisterGlobally` that is when the process exits, after `main` | Lower `TimeoutOptions::per_export` for a command-line tool |
| [#649](https://github.com/microtel-org/microtel/issues/649): code cannot give one signal's full URL | Give `WithEndpoint` the base URL, or use the environment variable |
| [#655](https://github.com/microtel-org/microtel/issues/655): if a process starts a span and then forks, its children all generate the same trace and span ids | Fork before the first span |
| [#666](https://github.com/microtel-org/microtel/issues/666): in a forked child, destroying the provider inherited from the parent hangs. After `RegisterGlobally` that includes a normal exit | Fork before you build a provider. Otherwise build a new one in the child, keep the old one alive, and leave with `_exit` ([how](sequences/fork-survival.md)) |
| [#663](https://github.com/microtel-org/microtel/issues/663): a flush or shutdown from inside an observable callback hangs or ends the process | Do it elsewhere |
| [#664](https://github.com/microtel-org/microtel/issues/664): calling `Observe` on an `ObserverResult` kept after its callback returned is a use after free | Do not keep it |
| [#659](https://github.com/microtel-org/microtel/issues/659), [#660](https://github.com/microtel-org/microtel/issues/660): a URL without a port, and values not in lower case | Write the port; use lower case |

## Worked examples

Real applications, each built both ways and compared field by field. None needed a
change to a call that starts a span, records a measurement or writes a log.
[`otelcpp-shim-applications.md`](otelcpp-shim-applications.md) has the results.

| Application | Signals | What it needed besides the startup code and the build | Patch |
|---|---|---|---|
| [OpenTelemetry Demo](../examples/otel-demo-currency/), currency service (gRPC server) | Traces, metrics, logs | `OPENTELEMETRY_VERSION` for `OPENTELEMETRY_SDK_VERSION`; `MICROTEL_WARNINGS_AS_ERRORS=OFF` for GCC 15 | [`currency.patch`](../examples/otel-demo-currency/currency.patch) |
| [hermes](otelcpp-shim-applications.md#hermes) (HTTP/2 load generator) | Traces, metrics | Base URLs; two named providers, because it had two SDKs; API headers in place of one SDK header; the shim linked to every library | [`hermes.patch`](../examples/otelcpp-apps/hermes/hermes.patch) |
| [`clp-s`](otelcpp-shim-applications.md#clp-s) (command-line search tool) | Traces | GCC 13 in place of 11; a base URL and a default endpoint; its option to print spans is off | [`clp.patch`](../examples/otelcpp-apps/clp/clp.patch) |
| [Traffic Server's `otel_tracer`](otelcpp-shim-applications.md#traffic-servers-otel_tracer-plugin) (plugin in a shared object) | Traces | Position-independent code; a base URL; its sampler set with `SdkBuilder::WithSampler` | [`trafficserver.patch`](../examples/otelcpp-apps/trafficserver/trafficserver.patch) |

## If the build fails, or the program crashes

| Message | Cause |
|---|---|
| `opentelemetry/sdk/...: No such file or directory` | A leftover SDK include. Remove it, or use the API header that it stood for |
| Undefined references to `microtel::...` | The target with the startup code does not link `microtel::microtel` |
| `opentelemetry/...: No such file or directory` | That target does not link `microtel_otelcpp_shim` |
| Undefined references to your own functions that take `opentelemetry::nostd` types, or **a crash in the first API call** | Two targets disagree on `OPENTELEMETRY_STL_VERSION`. Link the shim to both, and uninstall opentelemetry-cpp's headers |
| `The microtel otelcpp shim supports OPENTELEMETRY_ABI_VERSION_NO=1 only` | Something defines ABI v2 |
| `format: No such file or directory` | GCC older than 13 |
| `error: ... [-Werror=free-nonheap-object]` in microtel's sources | `MICROTEL_WARNINGS_AS_ERRORS` is on, with GCC 15 |
| `recompile with -fPIC` | The startup code is in a shared library, so microtel goes into it: set `CMAKE_POSITION_INDEPENDENT_CODE` |

## Reference: every difference, with its test

The last column names the test, or the source file, behind each row. ICP 0015 is
[the rule for values that microtel cannot represent](icps/0015-unrepresentable-attribute-policy.md):
preserve or omit, never invent.

| Area | Behavior | Why | Reference |
|---|---|---|---|
| No endpoint configured | **`Build()` fails** with `EndpointMalformed`. opentelemetry-cpp's OTLP exporters fall back to `http://localhost:4318`. Set `OTEL_EXPORTER_OTLP_ENDPOINT` or call `WithEndpoint`. | [`configuration.md`](configuration.md) §3.3 | `sdk_builder_test.cpp` (`Build_EmptyEndpoint_ReturnsEndpointMalformed`) |
| Parent-based sampling | `MakeParentBasedSampler(root)` follows the parent, sampled or not, and asks `root` only without one: opentelemetry-cpp's defaults. Its optional samplers for the individual parent cases have **no equivalent**. Up to v1.4 microtel asked `root` for an unsampled parent too, so expect fewer spans when you upgrade. | [ICP 0058](icps/0058-unsampled-parents-and-contexts.md) | `parent_based_sampler_test.cpp` |
| `GetContext()` on a span that is not sampled | Valid, with the sampled flag off, as in opentelemetry-cpp; up to v1.4 it was invalid. The SDK allocates nothing for such a span until 65,536 of them are alive at once in the process; then it allocates each one, and only if that fails is the context invalid. | [ICP 0058](icps/0058-unsampled-parents-and-contexts.md) | `otelcpp_tracer_shim_test.cpp`, `noop_span_test.cpp` |
| `uint64_t` attribute above `INT64_MAX` | Arrives as its **exact decimal digits**, as a string. Type changes; value doesn't. | ICP 0015 | `otelcpp_attribute_conversion_test.cpp` |
| `span<const uint64_t>` with any such element | **Every** element in the array renders as a decimal string, not just the offending one — arrays can't hold mixed types, and dropping one element would silently shift index correlation with a parallel attribute. | ICP 0015 | `otelcpp_attribute_conversion_test.cpp` |
| `span<const uint8_t>` (byte attributes) | Lowercase hex string, no separators. `microtel::AttributeValue` has no bytes variant. A span whose hex rendering (2 characters per byte) would exceed `ShimOptions::attribute_value_length_limit` (default 4096, i.e. over 2048 bytes) is **omitted**, never cut mid-byte, and counted in `GetShimDiagnostics().oversized_byte_attributes_omitted`. If you set a non-default `SpanLimitOptions::attribute_value_length_limit`, pass the same value to `RegisterGlobally(provider, {.attribute_value_length_limit = ...})`. On a metric, the measurement is kept and lands in the series without that attribute. | ICP 0015; [ICP 0033](icps/0033-shim-attribute-value-length-limit.md) | `otelcpp_attribute_conversion_test.cpp`, `src/adapters/otelcpp/README.md` |
| `uint64_t` **measurement** (Counter/Histogram) above `INT64_MAX` | **Omitted**, not wrapped to negative and not clamped. Unlike attributes, there is no degraded string form for a measurement — the instrument only accepts numbers. Counted via `microtel::adapters::otelcpp::GetShimDiagnostics().unrepresentable_measurements_omitted`, a shim-local counter — not `microtel::Provider`'s own diagnostics, which conversion failures above the SDK can't reach. | ICP 0015's principle, extended; ICP 0016 | `shim_diagnostics.hpp`, `otelcpp_meter_shim_test.cpp` |
| `LogRecord::SetEventId(id, name)` | The `name` half survives into `event_name`; the numeric `id` has no microtel field and is dropped. | `microtel::LogRecord` has no integer event-id slot | `log_record_shim.hpp`, `otelcpp_log_record_shim_test.cpp` |
| Log records and the active span | `CreateLogRecord` stamps the trace id, span id and flags of the span in the current `trace::Scope`, as the reference SDK does. `SetTraceId` / `SetSpanId` on the record override them. The observed time is stamped then too. | Matches the reference SDK, `sdk/src/logs/logger.cc` | `otelcpp_logger_shim_test.cpp` |
| `Logger::Enabled` | True at every level, for all of its overloads. microtel has no minimum log level. | Matches the reference SDK's default `LoggerConfig` | `otelcpp_logger_shim_test.cpp` |
| Log severity | `SetSeverity` sets the number and the text (`INFO`, `WARN2`), as the reference OTLP exporter does. A value outside the enum becomes unspecified, with the text `INVALID`. | Matches `exporters/otlp/src/otlp_log_recordable.cc` | `otelcpp_log_record_shim_test.cpp` |
| `TraceState` | **Round-trips**, via the serialised `tracestate` header value — both sides implement W3C §3.3 but keep private representations. An entry either survives exactly or, if the other side's parser rejects it, is absent. microtel gained the storage this needs in v1.1 (issue #208). | ICP 0015's principle; [ICP 0025](icps/0025-propagation-core.md) §1 | `otelcpp_context_conversion_test.cpp` |
| `schema_url` on `GetTracer` | **Dropped.** `microtel::Provider::GetTracer` has no such parameter. | — | `tracer_shim.hpp` |
| `schema_url` on `GetMeter` | **Passed through.** `microtel::Provider::GetMeter` does carry it. | Deliberate asymmetry — do not "fix" one to match the other; `microtel::Provider`'s own surface differs per signal. | `meter_shim.hpp` |
| `schema_url` / `attributes` on `GetLogger` | **Dropped.** `microtel::Provider::GetLogger` has neither parameter. | — | `logger_shim.hpp` |
| `GetLogger(logger_name, name, ...)` scope naming | If `name` is empty, the instrumentation-scope name resolves to `logger_name` — matching the reference opentelemetry-cpp SDK's own behavior (`if (name.empty()) name = logger_name;`), not a guess. Every ordinary single-argument call (`GetLogger("my.lib")`) depends on this. | Verified against vendored opentelemetry-cpp SDK source, `sdk/src/logs/logger_provider.cc` | `otelcpp_logger_shim_test.cpp` |
| Sync `Gauge` instrument | **Unavailable.** `Meter::CreateInt64Gauge`/`CreateDoubleGauge` are ABI v2; the shim pins ABI v1. Use `CreateInt64ObservableGauge`/`CreateDoubleObservableGauge` instead — those are ABI v1 and fully supported. | ABI v1 pin | `abi_guard.hpp` |
| `Counter<T>::Bind()` / bound instruments | **Unavailable.** Gated behind `OPENTELEMETRY_HAVE_METRICS_BOUND_INSTRUMENTS_PREVIEW`, which the shim's pinned config does not define. Building with that macro defined fails the build immediately with a named `#error` rather than a template-instantiation cascade. | Preview feature, not implemented | `abi_guard.hpp` |
| `Span::AddLink()` (post-creation link) | **Unavailable.** ABI v2. Links are only accepted at `StartSpan` time, via the `links` parameter — otel-cpp's own ABI-v1 surface. | ABI v1 pin | `otelcpp_tracer_shim_test.cpp` (`LinksForwardViaAddLinkWithConvertedAttributes`) |
| Default parent when otel's `parent` option is unset | Inherits the **currently active span** (`trace::Scope` / `WithActiveSpan`) if one exists on the thread, matching otel-cpp semantics and microtel's own native API, which has inherited the thread's current context since v1.1 ([ICP 0025](icps/0025-propagation-core.md) §3). | A valid `SpanContext` is the parent. A `Context` gives the span that it carries, and never falls back to the active `Scope`: without a span, or flagged `is_root_span`, it starts a root | `otelcpp_tracer_shim_test.cpp` |
| Observable metric callback throws | **Contained at the shim boundary**, not propagated. otel-cpp does not require observer callbacks to be `noexcept`; microtel's collection path is. One throwing callback costs neither the process nor other callbacks' observations in the same collection cycle. | — | `otelcpp_meter_shim_test.cpp` (`ThrowingCallbackCostsNeitherTheProcessNorTheOtherCallbacks`) |
| Removing an observable callback | `RemoveCallback`, and destroying the instrument, wait for a collection that is running. After that the callback is not called again, and its state can be freed. A callback may remove itself or another one, or destroy its own instrument, while it runs. The caller must not hold a lock that the callback takes. | Matches the reference SDK, `sdk/src/metrics/state/observable_registry.cc`; self-removal would block there | `otelcpp_meter_shim_test.cpp` (`DestroyingTheInstrumentWaitsForARunningCallback`, `CallbackMayRemoveItselfDuringCollectionWithoutDeadlock`) |
| `Tracer::Close`, `Tracer::ForceFlush` | Close shuts down the **entire microtel provider**: traces, metrics and logs. ForceFlush flushes all three. otel-cpp puts both on the tracer, and its own SDK flushes the spans of all tracers in either case. A timeout is rounded up to whole milliseconds, and 0 means not to wait, where the reference SDK waits without limit. | microtel has them on the provider | `otelcpp_tracer_shim_test.cpp` (`CloseDelegatesToProviderShutdown`, `TimeoutsRoundUpToAWholeMillisecond`) |
| Steady start and end times | With `StartSpanOptions::start_steady_time`, the span lasts from there to `end_steady_time`, or to when it ends, counted from its system start time. | Matches the reference SDK, `sdk/src/trace/span.cc` | `otelcpp_tracer_shim_test.cpp` (`SteadyStartAndEndSetTheDuration`) |
| `Context` argument of `Add` and `Record` | **Ignored.** It would link a measurement to a span as an exemplar, which microtel does not have. | No exemplars ([#544](https://github.com/microtel-org/microtel/issues/544)) | `metrics_instruments_shim.hpp` |
| Histogram boundaries | Always the default ones. | `ViewTransform` has none ([#298](https://github.com/microtel-org/microtel/issues/298)) | `meter_shim.hpp`, `include/microtel/view.hpp` |
| Log attribute limit | 128 for each record; the rest are dropped and counted. | No setting | `sdk_logger.hpp` |

To run the shim's own tests, which end with one over a real connection:

```bash
cmake -S . -B build -DMICROTEL_BUILD_OTELCPP_SHIM=ON -DMICROTEL_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build -R otelcpp
```

More: [the shim's README](../src/adapters/otelcpp/README.md) for its options and
counters, [ICP 0014](icps/0014-otelcpp-shim-and-rule-13.md) for its design, and
[`interop-matrix.md`](interop-matrix.md) for collectors and backends.
