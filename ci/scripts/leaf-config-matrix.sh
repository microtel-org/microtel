#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# The leaf's covering compile matrix (docs/leaf-metrics-logs-design.md §6, ICP
# 0049 Decision 3; CI job `leaf-config-matrix`). Compile-only checks of the
# signal and metric-kind switches of include/microtel/leaf_config.h, with the
# host C compiler and no CMake for the leaf itself, the way a firmware build
# compiles it:
#
#   1. The matrix: the design's 8 configurations, 5 more so that every
#      subset of the counter, up-down counter and gauge kinds builds, 2
#      more for the histogram beside one other kind and with traces, and 2
#      more for logs beside traces alone and metrics alone, x 2
#      backends (wire, upb) = 34 builds. Each
#      compiles every leaf/src/leaf_*.c and the backend's backend_<b>*.c with
#      -std=c11 -pedantic-errors -Werror, links them with
#      tests/leaf/config/leaf_config_probe.c (which calls every enabled
#      function) using --gc-sections, and runs the probe. It also archives the
#      objects as libmicrotel_leaf.a and runs ci/scripts/symbol-scan.sh over
#      it, so the public-symbol and (wire) no-heap checks see every profile.
#   2. Without traces, nothing of traces is compiled or linked: leaf_trace.o,
#      leaf_arena.o and backend_<b>_trace.o define no symbol (and, with
#      metrics and logs off, leaf_region.o), checked on the objects so
#      --gc-sections cannot hide an unguarded file; and no symbol those files
#      define in the traces-on build is in the probe, and with upb no trace
#      mini-table. Likewise without metrics: leaf_metrics.o and
#      backend_<b>_metrics.o define nothing, and the probe has no metrics
#      mini-table; and without the histogram kind leaf_metrics_histogram.o
#      defines nothing and the probe links no histogram symbol; and without
#      logs leaf_logs.o and backend_<b>_logs.o define nothing and the probe has
#      no logs mini-table. No probe, in
#      any configuration, links a soft-float routine: the leaf does no
#      floating point (the histogram converts to doubles in integer
#      arithmetic).
#   3. A configuration chosen by a header named by MICROTEL_LEAF_CONFIG_FILE
#      instead of -D flags builds and reports the same features as with them.
#   4. Negative compile tests: each must fail, and its output must name the
#      fix (the expected text below).
#
# Usage:  ci/scripts/leaf-config-matrix.sh [work-dir]   (default build-leaf-config-matrix)
#
# Needs a C11 compiler ($CC, default cc) and binutils' nm and ar, and for the
# upb builds CMake and Ninja, to build the vendored upb archives once.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WORK_DIR="$(mkdir -p "${1:-build-leaf-config-matrix}" && cd "${1:-build-leaf-config-matrix}" && pwd)"
CC="${CC:-cc}"
NM="${NM:-nm}"
AR="${AR:-ar}"

for tool in "$CC" "$NM" "$AR"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "leaf-config-matrix: $tool not found on PATH" >&2
        exit 2
    fi
done

CFLAGS=(-std=c11 -pedantic-errors -Wall -Wextra -Wvla -Werror -Os
    -ffunction-sections -fdata-sections
    -I "${REPO_ROOT}/leaf/include" -I "${REPO_ROOT}/leaf/src")
UPB_CFLAGS=(-include "${REPO_ROOT}/third_party/upb/microtel_upb_rename.h"
    -I "${REPO_ROOT}/gen" -I "${REPO_ROOT}/third_party/upb" -I "${REPO_ROOT}/third_party/utf8_range")

# The design's eight configurations: traces, metric kinds, logs; then the
# other subsets of the counter (C), up-down counter (U) and gauge (G) kinds,
# so each kind is on alone and off alone (#566).
readonly OFF="MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=0 MICROTEL_LEAF_LOGS=0"
readonly METRICS_ONLY="MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1"
CONFIGS=(
    "1:traces:MICROTEL_LEAF_TRACES=1"
    "2:metrics-default:MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1"
    "3:metrics-all:MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_HISTOGRAM=1"
    "4:counter:MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0 MICROTEL_LEAF_METRIC_GAUGE=0"
    "5:histogram:MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_COUNTER=0 MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0 MICROTEL_LEAF_METRIC_GAUGE=0 MICROTEL_LEAF_METRIC_HISTOGRAM=1"
    "6:logs:MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_LOGS=1"
    "7:traces-metrics-logs:MICROTEL_LEAF_TRACES=1 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_LOGS=1"
    "8:all:MICROTEL_LEAF_TRACES=1 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_HISTOGRAM=1 MICROTEL_LEAF_LOGS=1"
    "9:updown-counter:${METRICS_ONLY} MICROTEL_LEAF_METRIC_COUNTER=0 MICROTEL_LEAF_METRIC_GAUGE=0"
    "10:gauge:${METRICS_ONLY} MICROTEL_LEAF_METRIC_COUNTER=0 MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0"
    "11:no-counter:${METRICS_ONLY} MICROTEL_LEAF_METRIC_COUNTER=0"
    "12:no-updown-counter:${METRICS_ONLY} MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0"
    "13:no-gauge:${METRICS_ONLY} MICROTEL_LEAF_METRIC_GAUGE=0"
    "14:histogram-gauge:${METRICS_ONLY} MICROTEL_LEAF_METRIC_COUNTER=0 MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0 MICROTEL_LEAF_METRIC_HISTOGRAM=1"
    "15:traces-histogram:MICROTEL_LEAF_TRACES=1 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_COUNTER=0 MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0 MICROTEL_LEAF_METRIC_GAUGE=0 MICROTEL_LEAF_METRIC_HISTOGRAM=1"
    "16:traces-logs:MICROTEL_LEAF_TRACES=1 MICROTEL_LEAF_LOGS=1"
    "17:metrics-logs:${METRICS_ONLY} MICROTEL_LEAF_LOGS=1"
)

# The files that hold traces: none of what they define may reach a probe
# built without traces.
TRACE_OBJECTS=(leaf_trace leaf_arena)
# The files that hold metrics, empty in a build without them.
METRICS_OBJECTS=(leaf_metrics leaf_metrics_histogram)
# The file that holds logs, empty in a build without them.
LOGS_OBJECTS=(leaf_logs)

defines_of() {
    local word
    for word in $1; do
        printf -- '-D%s\n' "$word"
    done
}

sources_of() {
    local backend="$1"
    find "${REPO_ROOT}/leaf/src" -maxdepth 1 \( -name 'leaf_*.c' -o -name "backend_${backend}*.c" \) |
        sort
}

# upb: the vendored runtime, utf8_range and the generated mini-tables, built
# once with the leaf's own CMake (they are not leaf sources).
UPB_LIBS=()
build_upb_archives() {
    local dir="${WORK_DIR}/upb"
    CC="$CC" cmake -S "${REPO_ROOT}/leaf" -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel \
        -DMICROTEL_LEAF_ENCODER=upb >/dev/null
    cmake --build "$dir" --target microtel_upb_gen microtel_upb_runtime microtel_utf8_range >/dev/null
    UPB_LIBS=(-Wl,--start-group
        "$(find "$dir" -name libmicrotel_upb_gen.a | head -1)"
        "$(find "$dir" -name libmicrotel_upb_runtime.a | head -1)"
        "$(find "$dir" -name libmicrotel_utf8_range.a | head -1)"
        -Wl,--end-group)
}

# compile_and_link <dir> <backend> <switches>: the leaf and the probe, linked,
# and the leaf's objects archived as <dir>/libmicrotel_leaf.a.
compile_and_link() {
    local dir="$1" backend="$2" switches="$3"
    local -a defines objects extra
    local src obj
    mapfile -t defines < <(defines_of "$switches")
    defines+=("-DMICROTEL_LEAF_BACKEND_ENCODE=microtel_leaf_internal_encode_${backend}")
    mkdir -p "$dir"
    objects=()
    while read -r src; do
        extra=()
        if [[ "$(basename "$src")" == backend_upb* ]]; then
            extra=("${UPB_CFLAGS[@]}")
        fi
        obj="${dir}/$(basename "${src%.c}").o"
        "$CC" "${CFLAGS[@]}" "${extra[@]}" "${defines[@]}" -c "$src" -o "$obj"
        objects+=("$obj")
    done < <(sources_of "$backend")
    "$CC" "${CFLAGS[@]}" "${defines[@]}" -c "${REPO_ROOT}/tests/leaf/config/leaf_config_probe.c" \
        -o "${dir}/probe.o"
    extra=()
    if [[ "$backend" == upb ]]; then
        extra=("${UPB_LIBS[@]}")
    fi
    "$CC" "${dir}/probe.o" "${objects[@]}" "${extra[@]}" -Wl,--gc-sections -o "${dir}/probe"
    rm -f "${dir}/libmicrotel_leaf.a"
    "$AR" rcs "${dir}/libmicrotel_leaf.a" "${objects[@]}"
}

# Symbols the all-on build's trace objects define and no other leaf object
# does: what a build without traces must not link. All on, so a name the
# other signals' objects also define (a static of the same name, an inline
# from a upb header) is not taken for trace code.
trace_symbols() {
    local dir="$1" backend="$2"
    local obj
    {
        for obj in "${TRACE_OBJECTS[@]}" "backend_${backend}_trace"; do
            "$NM" --defined-only "${dir}/${obj}.o" | awk '{print $3}'
        done
    } | grep -E '^[A-Za-z_][A-Za-z0-9_]*$' | sort -u >"${dir}/trace-symbols"
    for obj in "$dir"/*.o; do
        case "$(basename "$obj" .o)" in
            leaf_trace | leaf_arena | "backend_${backend}_trace" | probe) continue ;;
        esac
        "$NM" --defined-only "$obj" | awk '{print $3}'
    done | sort -u >"${dir}/other-symbols"
    comm -23 "${dir}/trace-symbols" "${dir}/other-symbols"
}

failures=0
builds=0
fail() {
    echo "leaf-config-matrix: FAIL: $*" >&2
    failures=$((failures + 1))
}

echo "leaf-config-matrix: $($CC --version | head -1)"
build_upb_archives

echo
echo "| # | configuration | backend | probe |"
echo "|---|---|---|---|"
for backend in wire upb; do
    for entry in "${CONFIGS[@]}"; do
        IFS=: read -r number name switches <<<"$entry"
        dir="${WORK_DIR}/${backend}/${number}-${name}"
        mkdir -p "$dir"
        builds=$((builds + 1))
        if ! compile_and_link "$dir" "$backend" "$switches" 2>"${dir}.log"; then
            fail "configuration $number ($name, $backend) did not build:"
            cat "${dir}.log" >&2
            continue
        fi
        if ! out="$("${dir}/probe")"; then
            fail "configuration $number ($name, $backend): the probe failed"
            continue
        fi
        if ! NM="$NM" "${REPO_ROOT}/ci/scripts/symbol-scan.sh" "$dir" >"${dir}/symbol-scan.log" 2>&1; then
            fail "configuration $number ($name, $backend): symbol-scan failed:"
            sed 's/^/    /' "${dir}/symbol-scan.log" >&2
            continue
        fi
        echo "| $number | $name | $backend | ${out#leaf-config-probe: }; symbol-scan clean |"
    done
done

# 2. Nothing of traces in a probe built without them.
echo
for backend in wire upb; do
    mapfile -t forbidden < <(trace_symbols "${WORK_DIR}/${backend}/8-all" "$backend")
    if [[ ${#forbidden[@]} -eq 0 ]]; then
        fail "no trace symbols found in the $backend all-on build: the check would pass vacuously"
        continue
    fi
    for entry in "${CONFIGS[@]}"; do
        IFS=: read -r number name switches <<<"$entry"
        if [[ "$switches" != *MICROTEL_LEAF_TRACES=0* ]]; then
            continue
        fi
        probe="${WORK_DIR}/${backend}/${number}-${name}/probe"
        [[ -x "$probe" ]] || continue
        disabled=("${TRACE_OBJECTS[@]}" "backend_${backend}_trace")
        if [[ "$switches" != *MICROTEL_LEAF_METRICS=1* && "$switches" != *MICROTEL_LEAF_LOGS=1* ]]; then
            disabled+=(leaf_region)
        fi
        for obj in "${disabled[@]}"; do
            hits="$("$NM" --defined-only "$(dirname "$probe")/${obj}.o" || echo "(no ${obj}.o)")"
            if [[ -n "$hits" ]]; then
                fail "configuration $number ($name, $backend): ${obj}.o is not compiled out:"
                echo "$hits" | sed 's/^/    /' >&2
            fi
        done
        # Not grep -q: it would stop reading early, and pipefail would then
        # see nm killed by SIGPIPE.
        if ! "$NM" "$probe" | awk '{print $NF}' | grep -x microtel_leaf_init >/dev/null; then
            fail "configuration $number ($name, $backend): the probe does not link the core"
        fi
        hits="$("$NM" "$probe" | awk '{print $NF}' | grep -Fx -f <(printf '%s\n' "${forbidden[@]}") || true)"
        hits+="$("$NM" "$probe" | awk '{print $NF}' | grep -E 'trace_v1|trace__v1|TraceService' || true)"
        if [[ -n "$hits" ]]; then
            fail "configuration $number ($name, $backend) links trace code:"
            echo "$hits" | sed 's/^/    /' >&2
        fi
    done
    echo "leaf-config-matrix: $backend: without traces the trace objects define nothing, and no probe" \
        "links any of the ${#forbidden[@]} trace symbols"
done
# Without metrics, the metrics objects define nothing and no probe links a
# metrics mini-table.
for backend in wire upb; do
    for entry in "${CONFIGS[@]}"; do
        IFS=: read -r number name switches <<<"$entry"
        if [[ "$switches" == *MICROTEL_LEAF_METRICS=1* ]]; then
            continue
        fi
        dir="${WORK_DIR}/${backend}/${number}-${name}"
        [[ -x "${dir}/probe" ]] || continue
        for obj in "${METRICS_OBJECTS[@]}" "backend_${backend}_metrics"; do
            hits="$("$NM" --defined-only "${dir}/${obj}.o" || echo "(no ${obj}.o)")"
            if [[ -n "$hits" ]]; then
                fail "configuration $number ($name, $backend): ${obj}.o is not compiled out:"
                echo "$hits" | sed 's/^/    /' >&2
            fi
        done
        hits="$("$NM" "${dir}/probe" | awk '{print $NF}' | grep -E 'metrics_v1|metrics__v1|MetricsService' || true)"
        if [[ -n "$hits" ]]; then
            fail "configuration $number ($name, $backend) links metrics code:"
            echo "$hits" | sed 's/^/    /' >&2
        fi
    done
done
echo "leaf-config-matrix: without metrics the metrics objects define nothing, and no probe links" \
    "a metrics mini-table"

# Without logs, the logs objects define nothing and no probe links a logs
# mini-table; with them, the probe does link the logs API and, with upb, the
# mini-table (the check is not vacuous).
for backend in wire upb; do
    for entry in "${CONFIGS[@]}"; do
        IFS=: read -r number name switches <<<"$entry"
        dir="${WORK_DIR}/${backend}/${number}-${name}"
        [[ -x "${dir}/probe" ]] || continue
        hits="$("$NM" "${dir}/probe" | awk '{print $NF}' | grep -E 'logs_v1|logs__v1|LogsService' || true)"
        if [[ "$switches" == *MICROTEL_LEAF_LOGS=1* ]]; then
            if ! "$NM" "${dir}/probe" | awk '{print $NF}' | grep -x microtel_leaf_log_emit >/dev/null; then
                fail "configuration $number ($name, $backend) does not link the logs API"
            fi
            if [[ "$backend" == upb && -z "$hits" ]]; then
                fail "configuration $number ($name, upb) links no logs mini-table:" \
                    "the check without logs proves nothing"
            fi
            continue
        fi
        for obj in "${LOGS_OBJECTS[@]}" "backend_${backend}_logs"; do
            objhits="$("$NM" --defined-only "${dir}/${obj}.o" || echo "(no ${obj}.o)")"
            if [[ -n "$objhits" ]]; then
                fail "configuration $number ($name, $backend): ${obj}.o is not compiled out:"
                echo "$objhits" | sed 's/^/    /' >&2
            fi
        done
        if [[ -n "$hits" ]]; then
            fail "configuration $number ($name, $backend) links logs code:"
            echo "$hits" | sed 's/^/    /' >&2
        fi
    done
done
echo "leaf-config-matrix: without logs the logs objects define nothing, and no probe links" \
    "a logs mini-table"

# Without the histogram kind its file defines nothing, and no probe links a
# histogram symbol; with it, the probe does link the histogram (the check is
# not vacuous). No probe links a soft-float routine.
# The histogram's own functions, and the wire backend's bare fixed64 writer
# (backend_wire.c, for the packed arrays; not _field, which every build
# links); not the upb mini-tables of the Histogram messages, which the
# Metric message's table links in every metrics build.
readonly HISTOGRAM_SYMBOLS='^microtel_leaf_(histogram_|internal_histogram_|internal_point_histogram|internal_(u64_)?double_bits|internal_wire_put_fixed64$)'
# libgcc's floating-point routines (ci/scripts/leaf-stack.py's list).
readonly SOFT_FLOAT_SYMBOLS='^__aeabi_(d|f|cd|cf|i2d|ui2d|l2d|ul2d|i2f|ui2f|l2f|ul2f)|^__(add|sub|mul|div|neg|eq|ne|lt|le|gt|ge|cmp|unord|extend|trunc|float|fix)[a-z]*[sdtx]f[0-9]?$'
for backend in wire upb; do
    for entry in "${CONFIGS[@]}"; do
        IFS=: read -r number name switches <<<"$entry"
        dir="${WORK_DIR}/${backend}/${number}-${name}"
        [[ -x "${dir}/probe" ]] || continue
        soft="$("$NM" "${dir}/probe" | awk '{print $NF}' | grep -E "$SOFT_FLOAT_SYMBOLS" || true)"
        if [[ -n "$soft" ]]; then
            fail "configuration $number ($name, $backend) links soft-float routines:"
            echo "$soft" | sed 's/^/    /' >&2
        fi
        hits="$("$NM" "${dir}/probe" | awk '{print $NF}' | grep -E "$HISTOGRAM_SYMBOLS" || true)"
        if [[ "$switches" == *MICROTEL_LEAF_METRIC_HISTOGRAM=1* ]]; then
            if ! grep -x microtel_leaf_histogram_record <<<"$hits" >/dev/null; then
                fail "configuration $number ($name, $backend) does not link the histogram"
            fi
            continue
        fi
        objhits="$("$NM" --defined-only "${dir}/leaf_metrics_histogram.o" || echo "(no leaf_metrics_histogram.o)")"
        if [[ -n "$objhits" ]]; then
            fail "configuration $number ($name, $backend): leaf_metrics_histogram.o is not compiled out:"
            echo "$objhits" | sed 's/^/    /' >&2
        fi
        if [[ -n "$hits" ]]; then
            fail "configuration $number ($name, $backend) links histogram code:"
            echo "$hits" | sed 's/^/    /' >&2
        fi
    done
done
echo "leaf-config-matrix: without the histogram its object defines nothing and no probe links" \
    "histogram code; no probe links a soft-float routine"

# leaf_region.c holds the metrics and logs buffers: with traces alone it is
# empty too.
for backend in wire upb; do
    hits="$("$NM" --defined-only "${WORK_DIR}/${backend}/1-traces/leaf_region.o" || echo "(no leaf_region.o)")"
    if [[ -n "$hits" ]]; then
        fail "configuration 1 (traces, $backend): leaf_region.o is not compiled out:"
        echo "$hits" | sed 's/^/    /' >&2
    fi
done

# 3. The same configuration from a config header. Configuration 2 is the
# reference: MICROTEL_LEAF_CONFIG_FILE names a header with its switches, and
# no -D switch is given.
echo
dir="${WORK_DIR}/config-file"
mkdir -p "$dir"
cat >"${dir}/my_leaf_config.h" <<'HEADER'
/* leaf-config-matrix: configuration 2 (metrics-default) as a config header. */
#define MICROTEL_LEAF_TRACES 0
#define MICROTEL_LEAF_METRICS 1
HEADER
builds=$((builds + 1))
if ! compile_and_link "$dir" wire "MICROTEL_LEAF_CONFIG_FILE=\"${dir}/my_leaf_config.h\"" 2>"${dir}.log"; then
    fail "the MICROTEL_LEAF_CONFIG_FILE build did not build:"
    cat "${dir}.log" >&2
elif ! out="$("${dir}/probe")"; then
    fail "the MICROTEL_LEAF_CONFIG_FILE build: the probe failed"
elif [[ "$out" != "$("${WORK_DIR}/wire/2-metrics-default/probe")" ]]; then
    fail "the MICROTEL_LEAF_CONFIG_FILE build reports '$out', not configuration 2's"
else
    echo "leaf-config-matrix: MICROTEL_LEAF_CONFIG_FILE: configuration 2 from a header builds (${out#leaf-config-probe: })"
fi

# 4. Negative compile tests: <name>|<switches>|<extra define>|<expected text>.
NEGATIVE=(
    "no signal|${OFF}||microtel-leaf: no signal selected: set MICROTEL_LEAF_TRACES, MICROTEL_LEAF_METRICS or MICROTEL_LEAF_LOGS to 1"
    "histogram without metrics|MICROTEL_LEAF_METRIC_HISTOGRAM=1||microtel-leaf: MICROTEL_LEAF_METRIC_HISTOGRAM is 1 but MICROTEL_LEAF_METRICS is 0: set MICROTEL_LEAF_METRICS to 1"
    "metrics with every kind off|MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_COUNTER=0 MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0 MICROTEL_LEAF_METRIC_GAUGE=0 MICROTEL_LEAF_METRIC_HISTOGRAM=0||microtel-leaf: MICROTEL_LEAF_METRICS is 1 but every metric kind is 0"
    "switch set to 2|MICROTEL_LEAF_TRACES=2||microtel-leaf: MICROTEL_LEAF_TRACES must be 0 or 1"
    "kind switch set empty|MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1 MICROTEL_LEAF_METRIC_GAUGE=||microtel-leaf: MICROTEL_LEAF_METRIC_GAUGE must be 0 or 1"
    "switch set to 1+0|MICROTEL_LEAF_TRACES=1+0||invalid suffix"
    "call to a disabled trace function|MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_METRICS=1|LEAF_CONFIG_PROBE_CALL_TRACES|microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1"
    "call to a disabled metrics function|MICROTEL_LEAF_TRACES=1|LEAF_CONFIG_PROBE_CALL_METRICS|microtel_leaf_disabled__set_MICROTEL_LEAF_METRICS_to_1"
    "call to a disabled counter|${METRICS_ONLY} MICROTEL_LEAF_METRIC_COUNTER=0|LEAF_CONFIG_PROBE_CALL_COUNTER|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_COUNTER_to_1"
    "call to a disabled up-down counter|${METRICS_ONLY} MICROTEL_LEAF_METRIC_UPDOWN_COUNTER=0|LEAF_CONFIG_PROBE_CALL_UPDOWN_COUNTER|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_UPDOWN_COUNTER_to_1"
    "call to a disabled gauge|${METRICS_ONLY} MICROTEL_LEAF_METRIC_GAUGE=0|LEAF_CONFIG_PROBE_CALL_GAUGE|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_GAUGE_to_1"
    "call to a counter without metrics|MICROTEL_LEAF_TRACES=1|LEAF_CONFIG_PROBE_CALL_COUNTER|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_COUNTER_to_1"
    "call to an up-down counter without metrics|MICROTEL_LEAF_TRACES=1|LEAF_CONFIG_PROBE_CALL_UPDOWN_COUNTER|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_UPDOWN_COUNTER_to_1"
    "call to a gauge without metrics|MICROTEL_LEAF_TRACES=1|LEAF_CONFIG_PROBE_CALL_GAUGE|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_GAUGE_to_1"
    "call to a histogram, off by default|${METRICS_ONLY}|LEAF_CONFIG_PROBE_CALL_HISTOGRAM|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_HISTOGRAM_to_1"
    "call to a histogram without metrics|MICROTEL_LEAF_TRACES=1|LEAF_CONFIG_PROBE_CALL_HISTOGRAM|microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_HISTOGRAM_to_1"
    "logs switch set to 2|MICROTEL_LEAF_LOGS=2||microtel-leaf: MICROTEL_LEAF_LOGS must be 0 or 1"
    "call to a disabled logs function|MICROTEL_LEAF_TRACES=1|LEAF_CONFIG_PROBE_CALL_LOGS|microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1"
    "call to log_emit_in_span without logs|MICROTEL_LEAF_TRACES=1|LEAF_CONFIG_PROBE_CALL_LOG_IN_SPAN|microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1"
    "call to log_emit_in_span without traces|MICROTEL_LEAF_TRACES=0 MICROTEL_LEAF_LOGS=1|LEAF_CONFIG_PROBE_CALL_LOG_IN_SPAN|microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1"
)
echo
echo "| negative test | fails with |"
echo "|---|---|"
for entry in "${NEGATIVE[@]}"; do
    IFS='|' read -r name switches extra expected <<<"$entry"
    mapfile -t defines < <(defines_of "$switches")
    if [[ -n "$extra" ]]; then
        defines+=("-D${extra}")
    fi
    log="${WORK_DIR}/negative-${name// /-}.log"
    if "$CC" "${CFLAGS[@]}" "${defines[@]}" -c "${REPO_ROOT}/tests/leaf/config/leaf_config_probe.c" \
        -o "${WORK_DIR}/negative.o" >"$log" 2>&1; then
        fail "negative test '$name' compiled"
        continue
    fi
    if ! grep -qF "$expected" "$log"; then
        fail "negative test '$name' failed without '$expected':"
        sed 's/^/    /' "$log" >&2
        continue
    fi
    if [[ "$name" == call* ]] && ! grep -q 'undeclared' "$log"; then
        fail "negative test '$name' did not fail as an undeclared identifier:"
        sed 's/^/    /' "$log" >&2
        continue
    fi
    echo "| $name | \`$expected\` |"
done

if [[ $failures -ne 0 ]]; then
    echo >&2
    echo "leaf-config-matrix: $failures check(s) failed" >&2
    exit 1
fi
echo
echo "leaf-config-matrix: clean: $builds builds, every probe passed, no trace code without traces," \
    "${#NEGATIVE[@]} negative tests failed as expected"
