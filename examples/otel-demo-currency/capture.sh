#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Run one build of the currency service against a collector, send it a fixed set
# of requests, stop it with SIGTERM, and leave the captured OTLP as JSON.
#
#   capture.sh <image> <demo-checkout> <output-dir>
#
# LINGER=<seconds>  wait before SIGTERM, 7 by default. 0 stops the service before
#                   its first periodic export, so everything goes out in Shutdown.
# TEMPORALITY=delta sets the metric temporality preference, cumulative by default.
set -euo pipefail

fail()
{
    echo "capture.sh: $*" >&2
    exit 1
}

[[ $# -eq 3 ]] || fail "usage: capture.sh <image> <demo-checkout> <output-dir>"
image=$1
[[ -f $2/.env && -f $2/pb/demo.proto ]] || fail "$2 is not an OpenTelemetry Demo checkout"
demo=$(realpath "$2")
mkdir -p "$3"
out=$(realpath "$3")
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

collector_image=$(sed -n 's/^COLLECTOR_CONTRIB_IMAGE=//p' "$demo/.env")
demo_version=$(sed -n 's/^IMAGE_VERSION=//p' "$demo/.env")
[[ -n $collector_image ]] || fail "no COLLECTOR_CONTRIB_IMAGE in $demo/.env"
[[ -n $demo_version ]] || fail "no IMAGE_VERSION in $demo/.env"
grpcurl_image=${GRPCURL_IMAGE:-docker.io/fullstorydev/grpcurl:v1.9.3}

run="otel-demo-currency-$$"
cleanup()
{
    # Also when a step failed, or the service died.
    podman logs "$run-currency" >"$out/currency.log" 2>&1 || true
    podman logs "$run-collector" >"$out/collector.log" 2>&1 || true
    podman rm -f -t 0 "$run-currency" "$run-collector" >/dev/null 2>&1 || true
    podman network rm "$run" >/dev/null 2>&1 || true
}
trap cleanup EXIT

# compare.py must never read an earlier run's files.
rm -f "${out:?}/traces.jsonl" "${out:?}/metrics.jsonl" "${out:?}/logs.jsonl" \
    "${out:?}/responses.json" "${out:?}/state.txt"
podman network create "$run" >/dev/null
podman run -d --name "$run-collector" --network "$run" --network-alias otel-collector \
    --user 0:0 -v "$here/collector.yaml:/etc/collector.yaml:ro,z" -v "$out:/out:z" \
    "$collector_image" --config=/etc/collector.yaml >/dev/null
for attempt in $(seq 31); do
    podman logs "$run-collector" 2>&1 | grep 'Everything is ready' >/dev/null && break
    [[ $attempt -le 30 ]] || fail "the collector was not ready after 30 s"
    sleep 1
done

# The environment the demo's compose.yaml gives the currency service.
podman run -d --name "$run-currency" --network "$run" --network-alias currency --memory 20m \
    -e CURRENCY_PORT=7001 -e IPV6_ENABLED=false -e VERSION="$demo_version" \
    -e OTEL_EXPORTER_OTLP_ENDPOINT=http://otel-collector:4318 \
    -e OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE="${TEMPORALITY:-cumulative}" \
    -e OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION=explicit_bucket_histogram \
    -e OTEL_RESOURCE_ATTRIBUTES="service.namespace=opentelemetry-demo,service.version=$demo_version,service.criticality=high" \
    -e OTEL_SERVICE_NAME=currency \
    "$image" >/dev/null
for attempt in $(seq 31); do
    podman exec "$run-currency" nc -z localhost 7001 2>/dev/null && break
    [[ $attempt -le 30 ]] || fail "the currency service was not ready after 30 s"
    sleep 1
done

call()
{
    local method=$1 body=$2
    shift 2
    podman run --rm --network "$run" -v "$demo/pb:/pb:ro,z" "$grpcurl_image" -plaintext \
        -import-path /pb -proto demo.proto "$@" -d "$body" \
        currency:7001 "oteldemo.CurrencyService/$method"
}

# compare.py knows these requests: how many there are, and the tracestate.
{
    # A sampled remote parent, with tracestate. The value is long on purpose: the
    # service passes gRPC metadata on without its length, and a short value does
    # not survive that in either build.
    call GetSupportedCurrencies '{}' \
        -H 'traceparent: 00-11111111111111111111111111111111-1111111111111111-01' \
        -H 'tracestate: vendor=a-value-long-enough-to-survive-the-services-carrier'
    # A sampled remote parent.
    call Convert '{"from":{"currency_code":"USD","units":10,"nanos":500000000},"to_code":"EUR"}' \
        -H 'traceparent: 00-22222222222222222222222222222222-2222222222222222-01'
    # The same counter series again, then a second one.
    call Convert '{"from":{"currency_code":"CHF","units":3},"to_code":"EUR"}' \
        -H 'traceparent: 00-33333333333333333333333333333333-3333333333333333-01'
    call Convert '{"from":{"currency_code":"EUR","units":3},"to_code":"JPY"}' \
        -H 'traceparent: 00-44444444444444444444444444444444-4444444444444444-01'
    # A remote parent that is not sampled.
    call Convert '{"from":{"currency_code":"EUR","units":3},"to_code":"GBP"}' \
        -H 'traceparent: 00-55555555555555555555555555555555-5555555555555555-00'
    # No parent, and a malformed one.
    call Convert '{"from":{"currency_code":"EUR","units":3},"to_code":"SEK"}'
    call Convert '{"from":{"currency_code":"EUR","units":3},"to_code":"NOK"}' \
        -H 'traceparent: 00-not-a-traceparent-01'
} >"$out/responses.json"

sleep "${LINGER:-7}"
[[ $(podman inspect -f '{{.State.Running}}' "$run-currency") == true ]] ||
    fail "the currency service stopped by itself; see $out/currency.log"
podman stop -t 15 "$run-currency" >/dev/null
podman inspect -f 'exit_code {{.State.ExitCode}} oom_killed {{.State.OOMKilled}}' \
    "$run-currency" >"$out/state.txt"
[[ $(<"$out/state.txt") == "exit_code 0 oom_killed false" ]] ||
    fail "the currency service did not stop cleanly: $(<"$out/state.txt")"
podman stop -t 10 "$run-collector" >/dev/null
