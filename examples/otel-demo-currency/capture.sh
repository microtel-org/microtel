#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Run one build of the currency service against a collector, send it a fixed set
# of requests, stop it with SIGTERM, and leave the captured OTLP as JSON.
#
#   capture.sh <image> <demo-checkout> <output-dir>
set -euo pipefail

image=$1
demo=$(realpath "$2")
mkdir -p "$3"
out=$(realpath "$3")
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

# shellcheck source=/dev/null
collector_image=$(sed -n 's/^COLLECTOR_CONTRIB_IMAGE=//p' "$demo/.env")
grpcurl_image=${GRPCURL_IMAGE:-docker.io/fullstorydev/grpcurl:v1.9.3}
demo_version=$(sed -n 's/^IMAGE_VERSION=//p' "$demo/.env")

run="otel-demo-currency-$$"
cleanup()
{
    podman rm -f -t 0 "$run-currency" "$run-collector" >/dev/null 2>&1 || true
    podman network rm "$run" >/dev/null 2>&1 || true
}
trap cleanup EXIT

rm -f "$out"/{traces,metrics,logs}.jsonl
podman network create "$run" >/dev/null
podman run -d --name "$run-collector" --network "$run" --network-alias otel-collector \
    --user 0:0 -v "$here/collector.yaml:/etc/collector.yaml:ro,z" -v "$out:/out:z" \
    "$collector_image" --config=/etc/collector.yaml >/dev/null

# The environment the demo's compose.yaml gives the currency service.
podman run -d --name "$run-currency" --network "$run" --network-alias currency --memory 20m \
    -e CURRENCY_PORT=7001 -e IPV6_ENABLED=false -e VERSION="$demo_version" \
    -e OTEL_EXPORTER_OTLP_ENDPOINT=http://otel-collector:4318 \
    -e OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE="${TEMPORALITY:-cumulative}" \
    -e OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION=explicit_bucket_histogram \
    -e OTEL_RESOURCE_ATTRIBUTES="service.namespace=opentelemetry-demo,service.version=$demo_version,service.criticality=high" \
    -e OTEL_SERVICE_NAME=currency \
    "$image" >/dev/null

call()
{
    local method=$1 body=$2
    shift 2
    podman run --rm --network "$run" -v "$demo/pb:/pb:ro,z" "$grpcurl_image" -plaintext \
        -import-path /pb -proto demo.proto "$@" -d "$body" \
        currency:7001 "oteldemo.CurrencyService/$method"
}

for _ in $(seq 30); do
    podman exec "$run-currency" nc -z localhost 7001 && break
    sleep 1
done

{
    # A sampled remote parent, with tracestate.
    call GetSupportedCurrencies '{}' \
        -H 'traceparent: 00-11111111111111111111111111111111-1111111111111111-01' \
        -H 'tracestate: vendor=value'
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

# Let the first periodic export (5 s for traces and logs) happen before SIGTERM.
# LINGER=0 stops the service before it, which is a different case: see README.md.
sleep "${LINGER:-7}"

podman exec "$run-currency" sh -c 'grep -E "VmHWM|VmRSS" /proc/1/status' >"$out/memory.txt"
start=$(date +%s%N)
podman stop -t 15 "$run-currency" >/dev/null
echo "shutdown_ms $((($(date +%s%N) - start) / 1000000))" >>"$out/memory.txt"
podman inspect -f 'exit_code {{.State.ExitCode}} oom {{.State.OOMKilled}}' "$run-currency" >>"$out/memory.txt"
podman logs "$run-currency" >"$out/currency.log" 2>&1
podman stop -t 10 "$run-collector" >/dev/null
podman logs "$run-collector" >"$out/collector.log" 2>&1
