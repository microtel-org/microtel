#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Run one build of hermes three times against its own mock server: every answer as
# expected, one unexpected, and one that comes too late. Leaves the captured OTLP
# and hermes's own statistics in the output directory.
#
#   capture.sh <hermes-image> <server-mock-image> <output-dir>
set -euo pipefail
# shellcheck source=examples/otelcpp-apps/common.sh
source "$(dirname "${BASH_SOURCE[0]}")/../common.sh"

[[ $# -eq 3 ]] || fail "usage: capture.sh <hermes-image> <server-mock-image> <output-dir>"
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
begin_capture hermes-capture "$3" server-mock.log hermes-{ok,error,timeout}.{txt,log}

start server-mock -e OTEL_EXPORTER_OTLP_ENDPOINT=http://collector:4318 "$2"
server_mock_ready()
{
    podman logs "$run-server-mock" 2>&1 | grep Listening
}
await 30 "the mock server" server_mock_ready

# scenario, requests per second, seconds
while read -r scenario rate seconds; do
    podman run --rm --name "$run-hermes" --network "$network" --memory 1g \
        -v "$here/traffic-$scenario.json:/traffic.json:ro,z" \
        -e OTLP_TRACES_ENDPOINT=http://collector:4318/v1/traces \
        -e OTLP_METRICS_ENDPOINT=http://collector:4318/v1/metrics \
        -e OTEL_RESOURCE_ATTRIBUTES="scenario=$scenario" \
        "$1" hermes -r "$rate" -t "$seconds" -p 1 -f /traffic.json -o /tmp/stats \
        </dev/null >"$out/hermes-$scenario.txt" 2>"$out/hermes-$scenario.log" ||
        fail "hermes failed; see $out/hermes-$scenario.log"
done <<'SCENARIOS'
ok 20 4
error 10 4
timeout 5 5
SCENARIOS

# The mock server exports a second after its last request.
sleep 3
end_capture
