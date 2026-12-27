#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Run one build of Traffic Server with its otel_tracer plugin as a reverse proxy,
# three times: fixed requests with every form of B3 header, many requests with half
# of the traces sampled, and one request just before it stops. Leaves the captured
# OTLP, and the headers the server behind it got, in the output directory.
#
#   capture.sh <image> <output-dir>
set -euo pipefail
# shellcheck source=examples/otelcpp-apps/common.sh
source "$(dirname "${BASH_SOURCE[0]}")/../common.sh"

[[ $# -eq 2 ]] || fail "usage: capture.sh <image> <output-dir>"
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
image=$1
begin_capture trafficserver-capture "$2" requests.jsonl origin.log ats.log exit-codes.txt \
    {plugin,ats}-{fixed,ratio,exit}.{txt,log}

touch "$out/requests.jsonl"
start origin -v "$here/origin.py:/origin.py:ro,z" -v "$out/requests.jsonl:/requests.jsonl:z" \
    "$image" python3 /origin.py /requests.jsonl
await 30 "the origin server" listening origin 8000

curl_ats()
{
    podman run --rm -i --network "$network" docker.io/curlimages/curl:8.17.0 \
        --silent --show-error --output /dev/null --connect-to ::ats:8080 "$@"
}

# start_ats <scenario> <plugin options...>
start_ats()
{
    scenario=$1
    shift
    echo "otel_tracer.so --url=http://collector:4318/v1/traces --service-name=ats-$scenario $*" \
        >"$out/plugin-$scenario.txt"
    start ats -v "$here/records.yaml:/ats/etc/trafficserver/records.yaml:ro,z" \
        -v "$here/remap.config:/ats/etc/trafficserver/remap.config:ro,z" \
        -v "$out/plugin-$scenario.txt:/ats/etc/trafficserver/plugin.config:ro,z" "$image"
    # compare.py leaves the spans of these requests out.
    await 60 "Traffic Server" curl_ats --fail http://shop.example/ready
}

stop_ats()
{
    [[ $(podman inspect -f '{{.State.Running}}' "$run-ats") == true ]] ||
        { podman logs "$run-ats" >"$out/ats-$scenario.log" 2>&1; fail "it stopped by itself"; }
    podman stop -t 20 "$run-ats" >/dev/null
    podman logs "$run-ats" >"$out/ats-$scenario.log" 2>&1
    podman inspect -f "$scenario {{.State.ExitCode}}" "$run-ats" >>"$out/exit-codes.txt"
    podman rm "$run-ats" >/dev/null
    unset 'containers[-1]'
}

start_ats fixed --delay=1000
b3()
{
    local name=$1
    shift
    curl_ats "http://shop.example/$name" "$@"
}
b3 no-headers
b3 multi-sampled -H 'X-B3-TraceId: 11111111111111111111111111111111' -H 'X-B3-SpanId: 1111111111111111' -H 'X-B3-Sampled: 1'
b3 multi-unsampled -H 'X-B3-TraceId: 22222222222222222222222222222222' -H 'X-B3-SpanId: 2222222222222222' -H 'X-B3-Sampled: 0'
b3 multi-undecided -H 'X-B3-TraceId: 33333333333333333333333333333333' -H 'X-B3-SpanId: 3333333333333333'
b3 multi-debug -H 'X-B3-TraceId: 44444444444444444444444444444444' -H 'X-B3-SpanId: 4444444444444444' -H 'X-B3-Sampled: d'
b3 multi-short-id -H 'X-B3-TraceId: 5555555555555555' -H 'X-B3-SpanId: 5555555555555555' -H 'X-B3-Sampled: 1'
b3 multi-malformed -H 'X-B3-TraceId: not-a-trace-id' -H 'X-B3-SpanId: 6666666666666666' -H 'X-B3-Sampled: 1'
b3 single-sampled -H 'b3: 77777777777777777777777777777777-7777777777777777-1'
b3 single-unsampled -H 'b3: 88888888888888888888888888888888-8888888888888888-0'
b3 single-malformed -H 'b3: nonsense'
b3 status/503/server-error
b3 status/404/not-found
b3 'query?key=value&other=%20' --data body
b3 no-user-agent -A ''
sleep 3
stop_ats

# The default queue holds 25 spans.
start_ats ratio --delay=1000 --sampling-rate=0.5 --queue-size=2048 --batch-size=512
curl_ats 'http://shop.example/ratio/[1-400]'
sleep 3
stop_ats

start_ats exit --delay=30000
b3 last-request
stop_ats
end_capture
