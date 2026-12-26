# Applications run on the opentelemetry-cpp shim

Open-source C++ applications built twice, once with opentelemetry-cpp's SDK and
exporters as their authors ship them and once with microtel's
[shim](migration-from-otel-cpp.md), then run with the same input against an
OpenTelemetry Collector and compared field by field. The patches, the capture
scripts and the commands are in
[`examples/otelcpp-apps`](../examples/otelcpp-apps/) and
[`examples/otel-demo-currency`](../examples/otel-demo-currency/).

## Results

| Application | Version | Signals | What worked | What needed a change, and why | Not covered |
|---|---|---|---|---|---|
| OpenTelemetry Demo, currency service | 3.2.0, `a099e92` | Traces, metrics, logs | See its [README](../examples/otel-demo-currency/README.md#results) | Same | Same |
| [hermes](https://github.com/jgomezselles/hermes), an HTTP/2 load generator, MIT | `f39acb0`, opentelemetry-cpp 1.23.0 | Traces, metrics | Everything the application records: 264 fields equal, 35 known differences, none unexpected. Every request that reached the server carried a `traceparent`, and those whose span was exported matched it. The counters and the histogram's count equal the totals hermes prints. hermes's own 194 unit tests pass | [Below](#hermes) | TLS to the server; runs longer than about 5 seconds; more than 20 requests a second |

"Known differences" are the ones listed under [Differences in every
application](#differences-in-every-application) and under the application. The
comparison fails if a capture is empty or incomplete, or if any other field
differs.

## Differences in every application

| Difference | Status |
|---|---|
| `telemetry.sdk.name`, `.language` and `.version` are missing from the resource | [#631](https://github.com/microtel-org/microtel/issues/631) |
| OTLP span flags say whether the parent is remote | microtel sets them; the opentelemetry-cpp versions here do not |

## What each application needed

All of them replace the code that builds the SDK, compile as C++20, and link
`microtel_sdk` and `microtel_otelcpp_shim` where they linked opentelemetry-cpp's
libraries. No call that starts a span or records a measurement changed. What
else came up:

### hermes

Patch: [`hermes.patch`](../examples/otelcpp-apps/hermes/hermes.patch). One
nghttp2, 1.45.1 from hermes's build image, serves both hermes and microtel.

| Change | Why |
|---|---|
| Strips `/v1/traces` and `/v1/metrics` from the URLs hermes is given | `SdkBuilder::WithEndpoint` takes a base URL and adds the path. Code cannot give one signal's full URL, as `OtlpHttpExporterOptions::url` does |
| Names one of its two providers with `WithProfileName` | hermes builds one SDK for traces and one for metrics, with different resources. A second live microtel provider with the same name, or none, fails to build |
| Uses `http://localhost:4318` when the URL is empty | microtel has no default endpoint. Only hermes's unit tests pass an empty URL |
| `stats.hpp` includes two API headers instead of `sdk/metrics/sync_instruments.h` | It used the SDK header only for what that includes |
| Links the shim to every target | Each hermes library includes API headers, and all must see the same `OPENTELEMETRY_STL_VERSION` |
| Calls `Shutdown` on microtel's provider | hermes cast the global provider to the SDK's class to flush it |

One known difference is specific to metrics: microtel sends an instrument that
has recorded nothing as a metric without data points, and opentelemetry-cpp does
not send it. Here that is `hermes_timeouts`, for example, in a run without
timeouts. The OpenTelemetry specification does not forbid it, but some receivers
complain: Prometheus 3.16's OTLP endpoint logs a warning for each such metric and
drops it.
