# Applications run on the opentelemetry-cpp shim

Open-source C++ applications built twice, once with opentelemetry-cpp's SDK and
exporters as their authors ship them and once with microtel's
[shim](migration-from-otel-cpp.md), then run with the same input against an
OpenTelemetry Collector and compared field by field. The patches, the capture
scripts and the commands are in
[`examples/otelcpp-apps`](../examples/otelcpp-apps/) and
[`examples/otel-demo-currency`](../examples/otel-demo-currency/).

**Two faults in microtel's SDK made sampling wrong** in these runs for an application that
uses a parent-based sampler or records fewer than all traces: see [two sampling
faults](#two-sampling-faults). Both are fixed since; Traffic Server has not been run
again yet. They showed up in Traffic Server, the only one of these
applications that configures a sampler. Everything else that the original builds
exported, the microtel builds exported too.

## Results

| Application | Version | Signals | What worked | What needed a change, and why | Not covered |
|---|---|---|---|---|---|
| OpenTelemetry Demo, currency service | 3.2.0, `a099e92` | Traces, metrics, logs | See its [README](../examples/otel-demo-currency/README.md#results) | Same | Same |
| [hermes](https://github.com/jgomezselles/hermes), an HTTP/2 load generator, MIT | `f39acb0`, opentelemetry-cpp 1.23.0 | Traces, metrics | Everything the application records: 286 fields equal, 35 known differences, none unexpected. Every request that reached the server carried a `traceparent`, and those whose span was exported matched it. The counters and the histogram's count equal the totals hermes prints. hermes's own 194 unit tests pass | [Below](#hermes) | TLS to the server; runs longer than about 5 seconds; more than 20 requests a second |
| [CLP](https://github.com/y-scope/clp)'s `clp-s`, a search tool for compressed logs, Apache-2.0 | `4365bdd`, opentelemetry-cpp 1.27.0 | Traces | A process that ends in about 0.2 seconds and exports only while it shuts down: the span of each of 12 searches arrived. 566 fields equal, 60 known differences, none unexpected. Service name and endpoint from the OpenTelemetry variables; the search results and exit status are the same with no collector | A newer compiler; [below](#clp-s) | Its option to write spans to stderr, which microtel does not have; `clp-s` started by CLP's own services; its unit tests |
| [Traffic Server](https://github.com/apache/trafficserver)'s `otel_tracer` plugin, a caching proxy, Apache-2.0 | `cb2fd21`, opentelemetry-cpp 1.19.0 | Traces | **Sampling does not work correctly**: see the next column. What does: the shim inside a plugin that the server loads; every field of the spans that should be sent; B3 headers read in both forms, and written for spans that are sampled; the share of traces sampled; the span of a request made just before the server stops. 417 fields equal, 75 known differences, none unexpected; 10 of the 75 are the sampling faults | **Nothing in the plugin can fix [two sampling faults](#two-sampling-faults)**: traces that the caller left out are recorded, and unsampled ones lose their B3 headers. The plugin's own changes are [below](#traffic-servers-otel_tracer-plugin) | Whether both SDKs sample the same trace ids at one ratio; HTTP/2 and TLS; the server's own process manager; load |

"Known differences" are the ones listed on this page, faults in microtel included, so
"none unexpected" does not mean "none". Each comparison ends with the faults it met.
It fails if a capture is empty or incomplete, or if any other field differs.

## Two sampling faults

**Fixed by [ICP 0058](icps/0058-unsampled-parents-and-contexts.md).** This section
describes the versions up to v1.4 and the results on this page, which are from before
the fix. Both were in microtel's SDK, not in the shim, so native code was affected too.

| What goes wrong | Effect |
|---|---|
| [#643](https://github.com/microtel-org/microtel/issues/643): `MakeParentBasedSampler` asks its root sampler when the parent is not sampled. OpenTelemetry's default is not to sample then | A trace that the caller chose not to sample, or said nothing about, can be recorded all the same, and the next service is told to sample it. This happens at any root ratio above zero, as often as the ratio says, and always with a root that samples everything. The original does neither |
| [#644](https://github.com/microtel-org/microtel/issues/644): a span that is not sampled has no trace or span id | No trace context is passed on, so the next service starts another trace and decides for itself. A span started inside the unsampled span's `trace::Scope` also becomes a root of its own and can be sampled. A log written inside that scope has no trace or span id. The original passes the ids on, marked as not sampled |

In Traffic Server at the default ratio of 1.0, all three requests whose B3 headers said
not to sample, or did not say, got a span and were passed on with `X-B3-Sampled: 1`. At
a ratio of 0.5, 213 of 400 requests were passed on without B3 headers.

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
| Strips `/v1/traces` and `/v1/metrics` from the URLs hermes is given | `SdkBuilder::WithEndpoint` takes a base URL and adds the path. Code cannot give one signal's full URL, as `OtlpHttpExporterOptions::url` does ([#649](https://github.com/microtel-org/microtel/issues/649)) |
| Names one of its two providers with `WithProfileName` | hermes builds one SDK for traces and one for metrics, with different resources. A second live microtel provider with the same name, or none, fails to build |
| Uses `http://localhost:4318` when the URL is empty | microtel has no default endpoint. Only hermes's unit tests pass an empty URL |
| `stats.hpp` includes two API headers instead of `sdk/metrics/sync_instruments.h` | It used the SDK header only for what that includes |
| Links the shim to every target | Each hermes library includes API headers, and all must see the same `OPENTELEMETRY_STL_VERSION` |
| Calls `Shutdown` on microtel's provider | hermes cast the global provider to the SDK's class to flush it |

One known difference is specific to metrics: microtel sends an instrument that
has recorded nothing as a metric without data points, and opentelemetry-cpp does
not send it. Here that is `hermes_timeouts`, for example, in a run without
timeouts ([#646](https://github.com/microtel-org/microtel/issues/646)). No rule was
found that forbids it.

### clp-s

Patch: [`clp.patch`](../examples/otelcpp-apps/clp/clp.patch).

| Change | Why |
|---|---|
| Built with GCC 13 instead of the GCC 11.4 of CLP's Ubuntu 22.04 build image, and linked with its own libstdc++ | microtel needs GCC 13: it includes `<format>`, which GCC 11 does not have ([#647](https://github.com/microtel-org/microtel/issues/647)) |
| Gives the endpoint without `/v1/traces`, and `http://localhost:4318` when nothing is configured | As for hermes |
| `CLP_TELEMETRY_ENDPOINT=ostream` turns telemetry off with a warning | microtel has no exporter that writes spans to stderr |
| Sets `service.name` with `WithServiceName`, unless `OTEL_SERVICE_NAME` is set | The same rule as before, without the SDK's resource class |

What else the runs showed:

- microtel does not set the W3C flag for a random trace id on root spans, and
  opentelemetry-cpp 1.27 does
  ([#632](https://github.com/microtel-org/microtel/issues/632)).
- [#629](https://github.com/microtel-org/microtel/issues/629) loses metrics and
  logs when `Shutdown` is what makes the first connection. clp-s has only traces,
  which arrive.
- clp-s asks for a shutdown within 1 second. When a collector accepts the
  connection and never answers, the process takes 10 seconds to end, **in both
  builds**. microtel's `Shutdown` returns after 1 second, but destroying the
  provider waits for the export's own time limit
  ([#648](https://github.com/microtel-org/microtel/issues/648)).
- When a search fails, clp-s sets `clp.query.success` twice. **Both builds** send
  the key twice, which OTLP does not allow
  ([#645](https://github.com/microtel-org/microtel/issues/645)).
- When the collector cannot be reached, opentelemetry-cpp prints an error and
  microtel prints nothing.

### Traffic Server's otel_tracer plugin

Patch:
[`trafficserver.patch`](../examples/otelcpp-apps/trafficserver/trafficserver.patch).

The plugin uses a parent-based sampler over a ratio sampler, so it meets both
[sampling faults](#two-sampling-faults). The share of traces sampled is right: 187 of 400,
against 208 in the original, at a ratio of 0.5. Every one of those requests was passed
on with the ids of its span.

| Change | Why |
|---|---|
| Strips `/v1/traces` from the URL, and uses `http://localhost:4318` when there is none | As for hermes |
| Uses `OPENTELEMETRY_VERSION` for the tracer's version | `OPENTELEMETRY_SDK_VERSION` is defined by the SDK's headers. The version is that of the API headers, so it changes from 1.19.0 to 1.28.0 |
| Builds microtel as position-independent code | Its static libraries go into a shared object |
| `auto_option(OTEL_TRACER ...)` no longer needs opentelemetry-cpp, protobuf and curl | They are not used |
