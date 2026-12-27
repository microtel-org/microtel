#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Search one archive several times with one build of clp-s, and leave the captured
# OTLP in the output directory. Every search is a process of its own that exports
# only when it shuts telemetry down.
#
#   capture.sh <clp-image> <archive-dir> <output-dir>
#
# The first run makes the archive. Give the second build the same one: its random id
# is part of the telemetry.
set -euo pipefail
# shellcheck source=examples/otelcpp-apps/common.sh
source "$(dirname "${BASH_SOURCE[0]}")/../common.sh"

[[ $# -eq 3 ]] || fail "usage: capture.sh <clp-image> <archive-dir> <output-dir>"
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
image=$1
mkdir -p "$2"
archives=$(realpath "$2")
names=(everything exact wildcard-or numbers null-exists any-column time-range outside-time
    no-such-column not-in-dictionary missing-archive otel-variables refused unanswered)
begin_capture clp-capture "$3" compress.log searches.txt silent.log \
    "${names[@]/%/.txt}" "${names[@]/%/.log}"

clp_s()
{
    podman run --rm --network "$network" --memory 1g -v "$archives:/archives:$archive_mode" \
        -v "$here/logs.jsonl:/logs.jsonl:ro,z" "${options[@]}" "$image" clp-s "$@" </dev/null
}

options=()
archive_mode=z
if [[ -z $(ls -A "$archives") ]]; then
    clp_s c --timestamp-key timestamp /archives /logs.jsonl >"$out/compress.log" 2>&1 ||
        fail "clp-s could not make the archive; see $out/compress.log"
fi
archive_mode=ro,z

# search <name> <expected exit status> <path in the container> <query> [clp-s option...]
search()
{
    local name=$1 expected=$2 path=$3 query=$4 status=0 begin=$EPOCHREALTIME
    shift 4
    [[ " ${names[*]} " == *" $name "* ]] || fail "$name is not in the list of searches"
    options=(-e "CLP_QUERY_ID=$name" -e CLP_TASK_ID=1 "${endpoint[@]}")
    clp_s s --enable-telemetry "$@" "$path" "$query" >"$out/$name.txt" 2>"$out/$name.log" ||
        status=$?
    echo "$name status=$status lines=$(wc -l <"$out/$name.txt")" \
        "ms=$(((${EPOCHREALTIME/./} - ${begin/./}) / 1000))" >>"$out/searches.txt"
    [[ $status -eq $expected ]] || fail "$name: exit status $status; see $out/$name.log"
}

endpoint=(-e CLP_TELEMETRY_ENDPOINT=http://collector:4318)
search everything 0 /archives '*'
search exact 0 /archives 'level: ERROR'
search wildcard-or 0 /archives 'message: "*job 1*" OR user.name: "user-?"'
search numbers 0 /archives 'latency > 5 AND user.id <= 30'
search null-exists 0 /archives 'error: null OR NOT user.id: *'
search any-column 0 /archives '*: ERROR'
search time-range 0 /archives 'level: INFO' --tge 1767225605000 --tle 1767225615000
search outside-time 0 /archives '*' --tle 1
search no-such-column 0 /archives 'nothing: 1'
search not-in-dictionary 0 /archives 'level: FATAL'
search missing-archive 1 /archives/missing '*'
# OpenTelemetry's own variables win over clp's.
endpoint=(-e CLP_TELEMETRY_ENDPOINT=http://nowhere:4318
    -e OTEL_EXPORTER_OTLP_ENDPOINT=http://collector:4318
    -e OTEL_SERVICE_NAME=named-by-otel
    -e "OTEL_RESOURCE_ATTRIBUTES=clp.storage.engine=clp-s,service.version=0.13.1")
search otel-variables 0 /archives 'level: WARN'

# No collector, and one that accepts the connection but never answers. Neither span
# arrives. clp-s asks for a shutdown within one second, and the second search takes
# ten in both builds: the export's own time limit (for microtel, #648).
endpoint=(-e CLP_TELEMETRY_ENDPOINT=http://collector:9)
search refused 0 /archives '*'
# It logs the first line it is sent, which compare.py looks for.
start silent docker.io/curlimages/curl:8.17.0 \
    nc -lk -p 4318 -e sh -c 'head -n 1 >&2; sleep 60'
await 30 "the silent collector" listening silent 4318
endpoint=(-e CLP_TELEMETRY_ENDPOINT=http://silent:4318)
search unanswered 0 /archives '*'
end_capture
