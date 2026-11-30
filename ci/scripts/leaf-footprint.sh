#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Leaf footprint and closure (docs/leaf-concentrator-design.md §7.6, ICP 0031
# gate 4). Cross-compiles the standalone leaf for one target and backend, links
# examples/leaf/size_probe.c against it with --gc-sections, reports the leaf's
# own .text / .rodata / .data / .bss (and the whole image) and the worst-case
# stack of every public entry point (ci/scripts/leaf-stack.py, from the call
# graph GCC writes with -fcallgraph-info=su) to stdout and, in CI, to the job
# summary, then runs symbol-scan over the installed archives with the target's
# nm: no C++ runtime, every global prefixed, and for wire no heap allocator.
#
# Usage:  ci/scripts/leaf-footprint.sh [--profile <profile>] <cortex-m0plus|cortex-m4|aarch64>
#                                     [wire|upb] [work-dir]
#
#   --profile                  which signals the leaf is built with
#                              (docs/leaf-metrics-logs-design.md §5, §6):
#                              traces (the default) or metrics (counter,
#                              up-down counter and gauge); logs and all land
#                              with #569. The probe exercises the profile's
#                              signals (size_probe.c).
#
#   cortex-m0plus, cortex-m4   arm-none-eabi-gcc with newlib-nano (apt
#                              gcc-arm-none-eabi libnewlib-arm-none-eabi);
#                              wire by default
#   aarch64                    aarch64-linux-gnu-gcc (apt gcc-aarch64-linux-gnu);
#                              upb by default
#
# Every backend builds for every target, so they can be compared on the same
# one (issue #351). The upb probe gets a caller-owned encode scratch.
#
# The flash figures are targets, not gates (< 7,500 bytes wire per ICP 0051
# Decision 3, < 30 KB upb; for the metrics profile the design's < 6,000 bytes
# wire, §5): the script prints OVER or UNDER. One budget is a gate (docs/leaf-metrics-logs-design.md §5, ICP 0049 Decision 3): the
# trace-only wire leaf on Cortex-M0+ keeps v1.4.0's footprint, at most 6,700
# bytes of flash and an 808-byte worst-case static stack. The script fails if
# that cell is over either, or if the build, the link, the stack analysis or
# the closure scan fails. The report is printed either way.
set -euo pipefail

PROFILE=traces
if [[ "${1:-}" == --profile=* ]]; then
    PROFILE="${1#--profile=}"
    shift
elif [[ "${1:-}" == --profile ]]; then
    PROFILE="${2:?leaf-footprint: --profile needs a profile}"
    shift 2
fi
# The probe sees the switches the archive was built with, as every file that
# includes leaf.h must (leaf/README.md): the installed header does not carry
# them.
case "$PROFILE" in
    traces)
        PROFILE_CONFIG=(-DMICROTEL_LEAF_TRACES=ON -DMICROTEL_LEAF_METRICS=OFF -DMICROTEL_LEAF_LOGS=OFF)
        PROFILE_DEFINES=(-DMICROTEL_LEAF_TRACES=1 -DMICROTEL_LEAF_METRICS=0 -DMICROTEL_LEAF_LOGS=0)
        ;;
    metrics)
        PROFILE_CONFIG=(-DMICROTEL_LEAF_TRACES=OFF -DMICROTEL_LEAF_METRICS=ON -DMICROTEL_LEAF_LOGS=OFF)
        PROFILE_DEFINES=(-DMICROTEL_LEAF_TRACES=0 -DMICROTEL_LEAF_METRICS=1 -DMICROTEL_LEAF_LOGS=0)
        ;;
    logs | all)
        echo "leaf-footprint: profile '$PROFILE' has no probe yet: it lands with leaf logs (#569)" >&2
        exit 2
        ;;
    *)
        echo "leaf-footprint: unknown profile '$PROFILE' (traces, metrics, logs or all)" >&2
        exit 2
        ;;
esac

TARGET="${1:?usage: leaf-footprint.sh [--profile <profile>] <cortex-m0plus|cortex-m4|aarch64> [wire|upb] [work-dir]}"
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

readonly UPB_TARGET_BYTES=$((30 * 1024))
readonly WIRE_TARGET_BYTES=7500
# The metrics-only profile's wire budget (docs/leaf-metrics-logs-design.md §5),
# a target.
readonly METRICS_WIRE_TARGET_BYTES=6000
# The trace-only gate: v1.4.0 measured 6,629 bytes and 808.
readonly TRACES_M0PLUS_FLASH_GATE=6700
readonly TRACES_M0PLUS_STACK_GATE=808

case "$TARGET" in
    cortex-m0plus | cortex-m4)
        ENCODER="${2:-wire}"
        PREFIX=arm-none-eabi
        TOOLCHAIN="${REPO_ROOT}/cmake/toolchains/arm-none-eabi.cmake"
        EXTRA_CONFIG=(-DMICROTEL_LEAF_CPU="$TARGET")
        ARCH_FLAGS=(-mcpu="$TARGET" -mthumb)
        # newlib-nano with syscall stubs: a firmware image with no OS.
        LINK_FLAGS=(--specs=nano.specs --specs=nosys.specs)
        ;;
    aarch64)
        ENCODER="${2:-upb}"
        PREFIX=aarch64-linux-gnu
        TOOLCHAIN="${REPO_ROOT}/cmake/toolchains/aarch64-linux-gnu.cmake"
        EXTRA_CONFIG=()
        ARCH_FLAGS=()
        LINK_FLAGS=()
        ;;
    *)
        echo "leaf-footprint: unknown target '$TARGET'" >&2
        exit 2
        ;;
esac

case "$ENCODER" in
    upb)
        # The upb backend encodes in an arena; give it caller-owned scratch.
        ARCH_FLAGS+=(-DPROBE_WITH_SCRATCH)
        LIBS=(-lmicrotel_leaf -lmicrotel_upb_gen -lmicrotel_upb_runtime -lmicrotel_utf8_range)
        TARGET_BYTES=$UPB_TARGET_BYTES
        ;;
    wire)
        # Writes protobuf itself: the leaf archive is the whole closure.
        LIBS=(-lmicrotel_leaf)
        TARGET_BYTES=$WIRE_TARGET_BYTES
        if [[ "$PROFILE" == metrics ]]; then
            TARGET_BYTES=$METRICS_WIRE_TARGET_BYTES
        fi
        ;;
    *)
        echo "leaf-footprint: unknown backend '$ENCODER'" >&2
        exit 2
        ;;
esac

WORK_DIR="${3:-build-footprint-${TARGET}-${ENCODER}-${PROFILE}}"

CC="${PREFIX}-gcc"
for tool in "$CC" "${PREFIX}-size" "${PREFIX}-nm"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "leaf-footprint: $tool not found on PATH" >&2
        exit 2
    fi
done

BUILD_DIR="${WORK_DIR}/build"
INSTALL_DIR="${WORK_DIR}/install"
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR"

echo "leaf-footprint: $TARGET, $ENCODER backend, profile $PROFILE, $($CC --version | head -1)"

# -Os and section-per-function in the library too, or --gc-sections has
# nothing to collect. -fcallgraph-info=su writes each translation unit's frame
# sizes (the -fstack-usage figures) and call edges for leaf-stack.py; it does
# not change the code. Through CFLAGS, which CMake adds to the toolchain file's
# flags; -DCMAKE_C_FLAGS would replace them.
CFLAGS="-fcallgraph-info=su" cmake -S "${REPO_ROOT}/leaf" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DMICROTEL_LEAF_ENCODER="$ENCODER" \
    "${PROFILE_CONFIG[@]}" "${EXTRA_CONFIG[@]}" >/dev/null
cmake --build "$BUILD_DIR"
cmake --install "$BUILD_DIR" --prefix "$INSTALL_DIR" >/dev/null

LIB_DIR="$(dirname "$(find "$INSTALL_DIR" -name libmicrotel_leaf.a | head -1)")"
PROBE="${WORK_DIR}/size_probe.elf"
MAP="${WORK_DIR}/size_probe.map"

"$CC" "${ARCH_FLAGS[@]}" "${PROFILE_DEFINES[@]}" -std=c11 -pedantic-errors -Wall -Wextra -Werror -Os \
    -ffunction-sections -fdata-sections \
    -I "${INSTALL_DIR}/include" \
    "${REPO_ROOT}/examples/leaf/size_probe.c" \
    -L "$LIB_DIR" -Wl,--start-group "${LIBS[@]}" -Wl,--end-group \
    -Wl,--gc-sections -Wl,-Map="$MAP" "${LINK_FLAGS[@]}" \
    -o "$PROBE"

FLASH_GATE=()
STACK_GATE=()
if [[ "$PROFILE" == traces && "$TARGET" == cortex-m0plus && "$ENCODER" == wire ]]; then
    FLASH_GATE=(--gate="$TRACES_M0PLUS_FLASH_GATE")
    STACK_GATE=(--gate="$TRACES_M0PLUS_STACK_GATE")
fi
GATE_FAILED=0
REPORT="$(python3 "${REPO_ROOT}/ci/scripts/leaf-footprint.py" "$MAP" \
    "$TARGET ($ENCODER, $PROFILE)" "$TARGET_BYTES" "${FLASH_GATE[@]}")" || GATE_FAILED=1
STACK="$(python3 "${REPO_ROOT}/ci/scripts/leaf-stack.py" "$BUILD_DIR" "$ENCODER" \
    "$TARGET ($ENCODER, $PROFILE)" "--profile=$PROFILE" "${STACK_GATE[@]}")" || GATE_FAILED=1
IMAGE="$("${PREFIX}-size" "$PROBE")"
# The caller-owned RAM: leaf state, record buffer, (metrics) series buffer
# and (upb) scratch.
CALLER_RAM="$("${PREFIX}-nm" --print-size --size-sort "$PROBE" |
    while read -r _ size _ name; do
        case "$name" in
            g_leaf | g_records | g_series | g_scratch)
                printf -- '- `%s`: %d bytes\n' "$name" "$((16#$size))"
                ;;
        esac
    done)"

SUMMARY="${REPORT}
${STACK}

Caller-owned RAM in the probe (\`sizeof(microtel_leaf_t)\`, the record buffer
its one span needs, or its Resource and scope alone without traces, the series
buffer of its three metric series, and the upb encode scratch):

${CALLER_RAM}

Whole probe image (\`${PREFIX}-size\`, including libc start-up and the probe's
static leaf state, record buffer and scratch):

\`\`\`
${IMAGE}
\`\`\`
"
echo "$SUMMARY"
if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
    echo "$SUMMARY" >>"$GITHUB_STEP_SUMMARY"
fi

# Closure: the same gate the host leaf-standalone job runs, with the target nm.
NM="${PREFIX}-nm" "${REPO_ROOT}/ci/scripts/symbol-scan.sh" --prefix "$INSTALL_DIR"

if [[ $GATE_FAILED -ne 0 ]]; then
    echo "leaf-footprint: FAIL: $TARGET ($ENCODER): the footprint report or the stack analysis failed" \
        "(see above; for the trace-only Cortex-M0+ wire leaf, flash ≤ $TRACES_M0PLUS_FLASH_GATE" \
        "and stack ≤ $TRACES_M0PLUS_STACK_GATE bytes are gates)" >&2
    exit 1
fi
