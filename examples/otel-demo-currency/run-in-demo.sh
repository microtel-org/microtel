#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Run the demo's request path through the currency service, with the demo's own
# collector, Jaeger, Prometheus and OpenSearch, and save what each backend holds
# for the currency service.
#
#   run-in-demo.sh <currency-image> <demo-checkout> <output-dir>
#
# METRIC_WAIT=<seconds>  how long to wait for the 60 s metric export, 75 by default.
set -euo pipefail

fail()
{
    echo "run-in-demo.sh: $*" >&2
    exit 1
}

[[ $# -eq 3 ]] || fail "usage: run-in-demo.sh <currency-image> <demo-checkout> <output-dir>"
export CURRENCY_IMAGE=$1
[[ -f $2/.env && -f $2/compose.observability.yaml ]] ||
    fail "$2 is not an OpenTelemetry Demo checkout"
demo=$(realpath "$2")
mkdir -p "$3"
out=$(realpath "$3")
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

DEMO_VERSION=$(sed -n 's/^IMAGE_VERSION=//p' "$demo/.env")
[[ -n $DEMO_VERSION ]] || fail "no IMAGE_VERSION in $demo/.env"
export DEMO_VERSION
# compare_demo.py must never read an earlier run's files.
rm -f "${out:?}/shop.json" "${out:?}/jaeger.json" "${out:?}/prometheus.json" \
    "${out:?}/opensearch.json"

cd "$demo"
compose()
{
    podman-compose -p otel-demo-currency -f compose.yaml -f compose.observability.yaml \
        -f "$here/compose.override.yaml" "$@"
}

extras=src/otel-collector/otelcol-config-extras.yml
cp "$extras" "$out/otelcol-config-extras.yml.saved"
cleanup()
{
    # Also when a step failed, or a service died.
    podman logs currency >"$out/currency.log" 2>&1 || true
    podman logs otel-collector >"$out/collector.log" 2>&1 || true
    compose down -v >/dev/null 2>&1 || true
    mv "$out/otelcol-config-extras.yml.saved" "$extras"
}
trap cleanup EXIT

cp "$here/collector-extras.yaml" "$extras"
# SELinux: let containers read the checkout they bind-mount.
if command -v chcon >/dev/null; then
    chcon -Rt container_file_t "$demo" 2>/dev/null || true
fi

# A client on the demo's network; nothing is published on the host.
client()
{
    podman run --rm -i --network opentelemetry-demo docker.io/curlimages/curl:8.17.0 \
        --silent --show-error --fail --max-time 30 "$@"
}

started=$(date -u +%Y-%m-%dT%H:%M:%SZ)

compose up -d --no-build jaeger prometheus opensearch otel-collector

# Wait for the collector. The demo does not, and a service that exports before the
# collector listens can lose its first records, which is not what this compares.
for attempt in $(seq 41); do
    client --json '{}' http://otel-collector:4318/v1/traces >/dev/null 2>&1 && break
    [[ $attempt -le 40 ]] || fail "the collector was not ready; see $out/collector.log"
    sleep 2
done

# Everything the frontend needs to place an order.
# Not started: the load generator, Envoy, Grafana, and the flag and docs UIs.
compose up -d --no-build frontend

# Place one order, in Swiss francs, so checkout converts prices too.
order()
{
    local shop=http://frontend:8080/api product=OLJCESPC7Z
    client "$shop/currency" &&
        client "$shop/products/$product?currencyCode=JPY" &&
        client "$shop/cart" --json \
            "{\"userId\":\"someone\",\"item\":{\"productId\":\"$product\",\"quantity\":2}}" &&
        client "$shop/checkout?currencyCode=CHF" --json @- <<'ORDER'
{"userId": "someone", "email": "someone@example.com", "userCurrency": "CHF",
 "address": {"streetAddress": "1 Example Street", "zipCode": "94043", "city": "Example",
             "state": "CA", "country": "United States"},
 "creditCard": {"creditCardNumber": "4432-8015-6152-0454", "creditCardExpirationMonth": 1,
                "creditCardExpirationYear": 2039, "creditCardCvv": 672}}
ORDER
}

# The first tries can fail while services are still starting.
for attempt in $(seq 41); do
    order >"$out/shop.json" 2>/dev/null && break
    [[ $attempt -le 40 ]] || fail "no order succeeded"
    sleep 3
done
echo "order placed on attempt $attempt"

# The metric export interval is 60 s.
sleep "${METRIC_WAIT:-75}"

client --get http://jaeger:16686/jaeger/ui/api/v3/traces \
    --data-urlencode "query.service_name=currency" \
    --data-urlencode "query.start_time_min=$started" \
    --data-urlencode "query.start_time_max=$(date -u +%Y-%m-%dT%H:%M:%SZ)" \
    --data-urlencode "query.search_depth=1000" >"$out/jaeger.json"
client --get http://prometheus:9090/api/v1/query \
    --data-urlencode 'query={__name__=~"demo_exchange_conversions.*"}' >"$out/prometheus.json"
client "http://opensearch:9200/otel-logs-*/_search?size=1000" --json \
    '{"query": {"match_phrase": {"resource.service.name": "currency"}}}' >"$out/opensearch.json"
