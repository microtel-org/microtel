# `tests/fuzz/`

libFuzzer harnesses for adversarial inputs: the gRPC framing and trailer
paths, the TOML parser and the response-size limits.

## Required harnesses

| File | Surface |
|---|---|
| `grpc_codec_fuzz.cpp`         | The gRPC response parser entry point: split prefixes, multiple frames, trailer parsing, `RetryInfo` decoding. |
| `toml_fuzz.cpp`               | The `microtel.toml` parser, fed adversarial TOML. |
| `response_decompression_fuzz.cpp` | Decompression-bomb protection, bounded by `max_decompressed_bytes`. |
| `otlp_response_fuzz.cpp`      | The `ExportTraceServiceResponse` proto parser (the partial-success path). |

## v1.1 harnesses

| File | Surface |
|---|---|
| `baggage_fuzz.cpp` | The W3C `baggage` header parser, required by clause 3 of the v1.1 ships-when gate ([ICP 0024](../../docs/icps/0024-v1.1-rescope.md)). Besides crash-freedom, it asserts the three grammar limits and that `FromHeader`/`ToHeader` round-trips are stable. |
| `provider_setters_fuzz.cpp` | The validation surface of the four hot-reload `Provider` setters ([ICP 0026](../../docs/icps/0026-provider-setters.md)), required by clause 2 of the same gate. The input is a program rather than a value: byte 0 picks the provider's shape, and the rest is a stream of opcodes replayed against one live provider, so interleavings get fuzzed along with ranges. It asserts that `InvalidArgument` comes back exactly when the harness independently judges the value bad, that nothing but `Completed`, `InvalidArgument` or `Unsupported` comes back before `Shutdown`, and that `Unsupported` depends on the pipeline and not on history. |

## v1.2 harnesses

`leaf_ingest_fuzz`, `leaf_metrics_ingest_fuzz`, `leaf_logs_ingest_fuzz` and
`otlp_trace_decoder_fuzz` are built only with `MICROTEL_WITH_CONCENTRATOR=ON`, `leaf_backend_diff_fuzz` only with
`MICROTEL_BUILD_LEAF=ON`; the fuzz jobs set both.

| File | Surface |
|---|---|
| `leaf_ingest_fuzz.cpp` | The concentrator's ingest path ([`leaf-concentrator-design.md`](../../docs/leaf-concentrator-design.md) §7.3, ICP 0031 ship gate 2): byte 0 picks the leaf id, the configured time mode, the unknown-leaf policy and whether `default_time_mode` is `unix` (ICP 0036); the rest is the payload, fed to `LeafReceiver::Ingest` on a live provider with the real upb decoder. It asserts that an accepted payload's three counts add up to the spans it decodes to, that a rejected one moves exactly one of `leaf_payload_malformed`, `leaf_payload_too_large` and `leaf_unknown` by one, that no reserved `microtel.leaf.*` key reaches a Resource, and that an accepted payload carried a span or reported leaf drops. Seeds are well-formed leaf payloads, undeclared full-node payloads under `unix`, header-only leaf payloads with and without drops, plus truncations and single-byte corruptions of each. |
| `leaf_metrics_ingest_fuzz.cpp` | The concentrator's metrics ingest and its envelope check ([`leaf-metrics-logs-design.md`](../../docs/leaf-metrics-logs-design.md) §4.1, §4.3, §6; [ICP 0050](../../docs/icps/0050-leaf-metrics-logs-wire-and-ingest.md)): byte 0 is `leaf_ingest_fuzz`'s configuration byte, byte 1 picks `IngestRequest::signal` and whether the rest is a raw payload or describes a request built with the real encoder, whose type, every reserved key (`microtel.leaf.signal` included) and point shapes are chosen independently. Fed to `SdkLeafReceiver` with both upb decoders and a recording metrics sink. It asserts that only a logs payload is `Disabled`, that no accepted payload declares a signal other than the request's, that a structured request of the other type carrying a span or point is never accepted, that a rejected payload moves exactly one `leaf_payload_*` counter by one, that an accepted metrics payload's point counts add up to an independent decode's, that an accepted payload of several ResourceMetrics has no leaf header, that every batch offered to the sink has no reserved key in its Resource and `start <= time` on every point, and that both decode arenas stay within their cap. Seeds are the leaf's golden metrics and trace vectors under each signal, structured inputs, payloads of several ResourceMetrics, and truncations. |
| `leaf_logs_ingest_fuzz.cpp` | The concentrator's logs ingest ([`leaf-metrics-logs-design.md`](../../docs/leaf-metrics-logs-design.md) §4.1, §4.3, §6; [ICP 0050](../../docs/icps/0050-leaf-metrics-logs-wire-and-ingest.md)), with the same two leading bytes as `leaf_metrics_ingest_fuzz`; a structured request may be of any signal. Fed to `SdkLeafReceiver` with every signal's upb decoder and a recording log processor. It asserts that no accepted payload declares another signal, that a request of another type that declares nothing is never accepted as logs, that a rejected payload hands nothing on and moves exactly one `leaf_payload_*` counter by one, that an accepted one's record counts add up to an independent decode's, that every record handed on is within the attribute limit and under a Resource with no reserved key, that the same payload again is a duplicate that changes nothing, and that each decode arena stays within its own cap. Seeds are the leaf's golden logs vectors, a metrics and a trace one as logs, a full node's structured bodies and many empty ResourceLogs and ScopeLogs, structured inputs, and truncations. |
| `otlp_trace_decoder_fuzz.cpp` | `IOtlpTraceDecoder` alone, bytes 0-2 choosing random `DecodeLimits`, so decoder bugs are not hidden behind the receiver's validation. |
| `leaf_backend_diff_fuzz.cpp` | Byte identity of the leaf's upb and wire encoder backends ([docs/leaf-concentrator-design.md](../../docs/leaf-concentrator-design.md) §7.2). The input is a program of leaf builder calls (`tests/leaf/diff/`), run on two identical leaves linked through `microtel_leaf_dual`; every call must return the same status on both, and every encode the same status, size and bytes, which must decode with upb. Needs `-DMICROTEL_BUILD_LEAF=ON`. |

## v1.2.6 harnesses

| File | Surface |
|---|---|
| `http1_response_fuzz.cpp` | `Http1ResponseParser`, the HTTP/1.1 response parser behind the OTLP/HTTP fallback ([ICP 0042](../../docs/icps/0042-http1-fallback-for-otlp-http.md) §3). Bytes 0-1 pick `max_response_bytes` and the header budget, byte 2 seeds a split; the rest is parsed as back-to-back responses three ways (whole, one byte per `Feed`, pseudo-random pieces), which must agree exactly. It also asserts that `Feed` makes progress, that the body and header fields stay within their bounds, and that a complete response has a final status. |

## Instrumentation

A fuzz build (`-DMICROTEL_BUILD_FUZZ=ON`) compiles every target with
`-fsanitize=fuzzer-no-link,address,undefined`, not only the harnesses, so the
libraries a harness links give libFuzzer coverage feedback and are checked by
ASan and UBSan (#507). The harnesses themselves add `-fsanitize=fuzzer`.

## Invariants

From `docs/grpc-wire-protocol.md` §7.4, applied to every harness:

- No crashes.
- No ASan, UBSan or TSan findings.
- Memory growth stays bounded by the configured response-size limits,
  whatever the input.
- No infinite loops. The parser always makes progress or terminates.

## Inputs

Each harness has two committed input directories:

- `corpus/<harness>/` holds seed inputs. The fuzzing job starts from
  these.
- `crashes/<harness>/` holds confirmed crashing inputs. Once the bug is
  fixed, the input stays as a regression check. `crashes/http1_response_fuzz/`
  holds the two inputs that found its close-delimited body bug before the
  harness landed, and `crashes/toml_fuzz/` seven that hit undefined
  behaviour in toml++ v3.4.0 (#511); every other `crashes/` directory is empty
  (apart from `.gitkeep`).

## CI

Fuzzing itself is not a per-PR gate, because it is slow and its
findings are non-deterministic. [`fuzz.yml`](../../.github/workflows/fuzz.yml)
runs every harness weekly (default 120 s each, up to 1500 s on a manual
dispatch) and uploads any crashing input as an artifact. A crash does not stop
the harnesses after it; the job fails at the end and names each one that
crashed. Findings open
issues; they don't block PRs.

Replaying `crashes/` is a hard gate on every PR. The gate is
[`ci/scripts/corpus-check.sh`](../../ci/scripts/corpus-check.sh), run by
the `corpus-check` job in `ci.yml`. To reproduce it locally:

```bash
cmake -S . -B build-fuzz \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DMICROTEL_BUILD_FUZZ=ON -DMICROTEL_BUILD_LEAF=ON -DMICROTEL_BUILD_TESTS=OFF \
      -DMICROTEL_WITH_CONCENTRATOR=ON
cmake --build build-fuzz
ci/scripts/corpus-check.sh build-fuzz
```

The script replays every committed input with `-runs=1`, with UBSan set to
stop at its first finding, and fails on any non-zero exit, printing the harness output so the sanitizer report is
visible. A missing harness binary is an error, not a skip, so a renamed
target can't silently stop being checked. Empty `crashes/` directories
pass, and the script says so instead of implying coverage it doesn't
have.
