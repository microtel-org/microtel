# `otel-demo-currency`: the OpenTelemetry Demo's C++ service on microtel

The [OpenTelemetry Demo](https://github.com/open-telemetry/opentelemetry-demo)
has one C++ service, `currency`: a gRPC server instrumented with
opentelemetry-cpp for traces, metrics and logs. This example builds it with
microtel's [opentelemetry-cpp shim](../../src/adapters/otelcpp/) in place of
opentelemetry-cpp's SDK and OTLP exporters, runs both builds, and compares what
they export.

| | Version |
|---|---|
| OpenTelemetry Demo | 3.2.0, `a099e92e31106ccd7466378655365bcafbfd5ccf` |
| Original service | the demo's image `ghcr.io/open-telemetry/demo:3.2.0-currency`, opentelemetry-cpp 1.30.0 SDK and OTLP/HTTP exporters |
| Shim build | this repository, opentelemetry-cpp 1.28.0 API headers, ABI v1, `OPENTELEMETRY_STL_VERSION=2020` |

## What changes in the service

[`currency.patch`](currency.patch) is the whole change. No call site that
starts a span, adds to the counter or writes a log is touched.

| File | Change |
|---|---|
| `CMakeLists.txt` | `find_package(opentelemetry-cpp)` and its six targets become `FetchContent` of microtel, `microtel_sdk` and `microtel_otelcpp_shim` |
| `Dockerfile` | Drops the opentelemetry-cpp build, libcurl and nlohmann-json; adds the nghttp2, OpenSSL and zlib development packages |
| `src/microtel_common.h` | New. One `initTelemetry()` replaces `initTracer()`, `initMeter()` and `initLogger()`; the W3C propagator is still opentelemetry-cpp's own |
| `src/tracer_common.h`, `meter_common.h`, `logger_common.h` | The three `init` functions and the SDK and exporter includes go |
| `src/server.cpp` | Calls `initTelemetry()`, and one `Shutdown` replaces the four shutdown and flush calls |

Two changes are easy to miss:

- `OPENTELEMETRY_SDK_VERSION`, which the service passes as its logger's version,
  is defined by the SDK's headers. The patch uses the API's
  `OPENTELEMETRY_VERSION` instead.
- `MICROTEL_WARNINGS_AS_ERRORS=OFF`. The demo compiles with GCC 15, which reports
  false `-Wfree-nonheap-object` errors in microtel's sources. The option is `ON`
  by default even when microtel is a subproject
  ([#630](https://github.com/microtel-org/microtel/issues/630)).

The service keeps its own gRPC and protobuf, which it needs to be a gRPC server.

## Run it

You need Podman, `podman-compose` and Python 3. From the root of this
repository:

```bash
git clone --depth 1 --branch 3.2.0 https://github.com/open-telemetry/opentelemetry-demo.git build/otel-demo
git -C build/otel-demo apply "$PWD/examples/otel-demo-currency/currency.patch"
podman build --no-cache --security-opt label=disable -v "$PWD:/microtel-src:ro" \
    --build-arg MICROTEL_CMAKE_ARGS=-DFETCHCONTENT_SOURCE_DIR_MICROTEL=/microtel-src \
    -f build/otel-demo/src/currency/Dockerfile -t localhost/currency:microtel build/otel-demo
```

This builds the service against your checkout. Without `-v`, `--security-opt`
and `MICROTEL_CMAKE_ARGS`, it fetches microtel from GitHub at the build argument
`MICROTEL_GIT_TAG`, `master` by default.

### The service alone, field by field

[`capture.sh`](capture.sh) runs one build with the environment the demo gives
it, sends seven fixed requests, stops it with `SIGTERM`, and keeps the OTLP the
demo's collector image received. [`compare.py`](compare.py) checks that each
capture is complete, then compares every field.

```bash
cd examples/otel-demo-currency
./capture.sh ghcr.io/open-telemetry/demo:3.2.0-currency ../../build/otel-demo ../../build/capture/original
./capture.sh localhost/currency:microtel ../../build/otel-demo ../../build/capture/microtel
./compare.py ../../build/capture/original ../../build/capture/microtel
```

### Inside the demo

[`run-in-demo.sh`](run-in-demo.sh) starts the demo's shop with its collector,
Jaeger, Prometheus and OpenSearch, and places an order in Swiss francs, so that
both the frontend and checkout call the currency service. Then it reads the
service's telemetry back from the three backends. It needs about 2 GB of memory
and 6 GB of images, publishes no port on the host, and does not mount the host's
file system or the Docker socket, which the demo's collector otherwise does.

The script puts its own `otelcol-config-extras.yml` in the demo checkout while it
runs, and restores the demo's afterwards. On SELinux hosts it relabels the
checkout `container_file_t` so that containers can read it, and leaves it so.

```bash
./run-in-demo.sh ghcr.io/open-telemetry/demo:3.2.0-currency ../../build/otel-demo ../../build/demo/original
./run-in-demo.sh localhost/currency:microtel ../../build/otel-demo ../../build/demo/microtel
./compare_demo.py ../../build/demo/original ../../build/demo/microtel
```

## Results

### At the collector

Each build exported 7 spans, 9 logs and a counter that adds up to 6. 237 fields
are equal, 21 differ in the ways listed here, and none differs in another way.

| Compared | Result |
|---|---|
| Span names, kinds, attributes, events and status | Same |
| `tracestate` from the incoming request | Same, for a long value. The service drops a short one in both builds, because its carrier passes gRPC metadata on without the length |
| Trace and parent ids from an incoming `traceparent`: sampled, unsampled, missing and malformed | Same. Both builds export a span whose parent is not sampled, because neither configures a parent-based sampler |
| Counter name, kind, unit, value and attributes of each series, cumulative temporality | Same |
| Log bodies, event names, attributes, severity number and text, trace and span ids | Same, after fixes to the shim (below) |
| Resource from `OTEL_RESOURCE_ATTRIBUTES` and `OTEL_SERVICE_NAME` | Same |
| `telemetry.sdk.name`, `.language`, `.version` | **Missing with microtel**, which does not set them ([#631](https://github.com/microtel-org/microtel/issues/631)) |
| W3C random trace-id flag on new root spans and their logs | Set by opentelemetry-cpp 1.30, not by microtel ([#632](https://github.com/microtel-org/microtel/issues/632)) |
| OTLP span flags that say whether the parent is remote | Set by microtel, not by opentelemetry-cpp |
| Version of the logger's scope | `1.28.0` against `1.30.0`, the version macro above |
| Metrics with `OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE=delta` (`TEMPORALITY=delta ./capture.sh`) | Delta with microtel; the original ignores the variable. The demo sets `cumulative` |
| Service stopped before its first export (`LINGER=0 ./capture.sh`) | **Metrics and logs are lost with microtel**, traces arrive ([#629](https://github.com/microtel-org/microtel/issues/629), below) |

**Lost metrics and logs in a short-lived process.** If `Shutdown` is the first
thing that makes microtel connect, the traces connect first, the metrics and
logs are refused with `already connecting`, and `Shutdown` has already turned
retries off. `Shutdown` returns `Failed`. This is in microtel's exporter, not in
the shim; it happens over OTLP/HTTP and OTLP/gRPC, and in v1.4.0. Once an export
has connected, after 5 seconds by default for traces and logs, `Shutdown` finds
the connection up and delivers everything. `capture.sh` waits 7 seconds so that
the table's other rows can be compared.

**Fixed in the shim while writing this example.** Logs written inside a
`trace::Scope` had no trace or span id, logs had no severity text, and
`Logger::Enabled` was false at every level. This service never calls `Enabled`, so
only the shim's unit tests cover that one.

### In the demo's backends

One order made 5 spans in each run, 4 of them `Convert`.

| Backend | Result |
|---|---|
| Jaeger | The same spans under the same parents, from `frontend` and `checkout`, apart from `telemetry.sdk.*` |
| Prometheus | The same `demo_exchange_conversions_counter_total` series and labels; their sum matches the number of `Convert` spans in both runs |
| OpenSearch | The same log records, those of a request linked to its span, apart from `telemetry.sdk.*` and the scope version |

`run-in-demo.sh` waits for the collector before it starts the services. The
demo's own start-up does not: in one run without the wait, the original could not
connect and lost its `Currency Server started` log, and the microtel build
delivered it.

**Not covered:** Grafana's dashboards, which read these backends; the load
generator and its browser traffic; Envoy; the Kafka services (`accounting`,
`fraud-detection`); and the service's conversion-failed path, which no
request reaches because the code it guards does not throw.

## Licence

`currency.patch` changes files that are Copyright The OpenTelemetry Authors,
under the Apache License 2.0. The demo's source is not part of this repository.
