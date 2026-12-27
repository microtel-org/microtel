# shellcheck shell=bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Sourced by each application's capture.sh. Runs a collector on a private
# network, with no port published on the host, and keeps what it receives.
#
#   begin_capture <run-name> <output-dir> <file>...
#                                           sets $run, $network and $out, and deletes
#                                           an earlier run's files, named here
#   await <seconds> <what> <command...>     retries the command once a second
#   listening <name> <port>                 whether that container listens on it
#   end_capture                             stops the collector, so it writes everything

# $EPOCHREALTIME has a decimal comma in some locales.
export LC_ALL=C

collector_image=${COLLECTOR_IMAGE:-docker.io/otel/opentelemetry-collector-contrib:0.160.0}
common_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
containers=()

fail()
{
    echo "$(basename "$0"): $*" >&2
    exit 1
}

# Start a container that is removed when the script ends, and keep its log.
start()
{
    local name=$1
    shift
    containers+=("$name")
    podman run -d --name "$run-$name" --network "$network" --network-alias "$name" \
        --memory 6g "$@" >/dev/null
}

cleanup()
{
    local name
    for name in "${containers[@]}"; do
        podman logs "$run-$name" >"$out/$name.log" 2>&1 || true
        podman rm -f -t 0 "$run-$name" >/dev/null 2>&1 || true
    done
    podman network rm "$network" >/dev/null 2>&1 || true
}

await()
{
    local seconds=$1 what=$2 attempt
    shift 2
    for ((attempt = 0; attempt < seconds; attempt++)); do
        "$@" >/dev/null 2>&1 && return
        sleep 1
    done
    fail "$what was not ready after $seconds s; see $out"
}

# Reads the kernel's table, so that the server sees no connection.
listening()
{
    podman exec "$run-$1" grep -E "$(printf ':%04X 0+:0000 0A' "$2")" /proc/net/tcp /proc/net/tcp6
}

collector_ready()
{
    podman logs "$run-collector" 2>&1 | grep 'Everything is ready'
}

begin_capture()
{
    run="$1-$$"
    network=$run
    mkdir -p "$2"
    out=$(realpath "$2")
    shift 2
    # The comparison must never read an earlier run's files.
    (cd "$out" && rm -f -- collector.log traces.jsonl metrics.jsonl "$@")
    trap cleanup EXIT
    podman network create --internal "$network" >/dev/null
    start collector --user 0:0 -v "$common_dir/collector.yaml:/etc/collector.yaml:ro,z" \
        -v "$out:/out:z" "$collector_image" --config=/etc/collector.yaml
    await 30 "the collector" collector_ready
}

end_capture()
{
    podman stop -t 10 "$run-collector" >/dev/null
}
