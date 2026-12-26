#!/usr/bin/env bash
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Dependency-closure gate. Four passes over every shipped microtel artifact:
#
#   1. FORBIDDEN — no artifact defines or references a symbol from gRPC, abseil,
#      or the protobuf C++ runtime.
#   2. UNPREFIXED VENDORED — no artifact defines or references a vendored upb /
#      utf8_range symbol under its upstream name. They ship renamed to
#      `microtel_*` (ICP 0020 Decision 4).
#   3. LOG BRIDGE — no artifact defines or references a glog, gflags or log4cxx
#      symbol. The glog and log4cxx bridges (issue #304) are header-only and
#      compile in the consumer's build; a shipped archive that referenced
#      either library would make it a link requirement for every consumer.
#   4. TOML — no artifact defines or references a symbol in toml++'s own
#      namespace, and none has an undefined microtel_toml:: reference. microtel
#      compiles toml++ header-only (TOML_HEADER_ONLY=1) whether it was fetched
#      or found with MICROTEL_USE_SYSTEM_DEPS, so the toml++ code it uses is
#      inside libmicrotel_config.a, renamed to microtel_toml
#      (src/common/config/tomlplusplus.hpp). A toml:: symbol there would share
#      definitions with an application's own toml++ (issue #511). An undefined
#      microtel_toml:: one means the build used a compiled toml++, and an
#      installed consumer fails to link. Defined (weak) microtel_toml:: symbols
#      are expected: they are the header-only inline functions.
#
# This is the mechanical backing for CLAUDE.md rule 13 ("No gRPC library, no
# abseil, no protobuf-cpp runtime. Ever.") and for rule 12's dependency-closure
# claim. The claim is the project's whole reason to exist, so it is tested
# rather than asserted.
#
# Undefined (`U`) references matter as much as defined symbols: a static archive
# carrying `U absl::...` makes abseil a link requirement for every consumer, even
# though the archive itself contains none of abseil's code.
#
# Usage:  ci/scripts/symbol-scan.sh --prefix <install-prefix> [--leaf-build <build-dir>]
#         ci/scripts/symbol-scan.sh [build-dir]     (default: build)
#
# --leaf-build adds the leaf archives of a build tree configured with
# MICROTEL_BUILD_LEAF=ON to a --prefix scan, and fails if it finds none. The
# leaf archives are not installed yet, so without it a --prefix scan never
# runs the leaf pass. The build-dir form finds them in its own sweep.
#
# --prefix is the form CI uses. ICP 0020 Decision 5: once `cmake --install`
# exists, "shipped" means the install tree, and a gate that scans the build tree
# verifies the dependency-closure claim against artifacts that are not the ones
# users receive. It is also the sturdier scan — an install tree contains exactly
# the shipped artifacts, where a build tree also holds FetchContent output under
# _deps/ and whatever a nested or stale build directory left behind.
#
# The build-dir form is kept for local use, where scanning without installing
# first is the quicker loop.
#
#         ci/scripts/symbol-scan.sh --instrumented <build-dir>
#
# --instrumented is for a coverage or sanitizer build tree, and is how the
# `symbol_scan_build_tree` ctest (tests/CMakeLists.txt) runs the gate there.
# Instrumentation defines globals of its own in every object (`__covrec_*`,
# `___asan_globals_registered`), which the leaf pass would report as leaf
# globals without the microtel_leaf_ prefix. The flag skips the leaf pass only;
# every other pass runs, and none of their patterns can match an
# instrumentation symbol. Instrumented trees are never shipped, so the leaf
# pass loses nothing: it still runs on every uninstrumented scan.

set -euo pipefail

NM="${NM:-nm}"

LEAF_BUILD=""
INSTRUMENTED=0

if [[ "${1:-}" == "--instrumented" ]]; then
    INSTRUMENTED=1
    shift
    if [[ -z "${1:-}" || "${1:-}" == --* ]]; then
        echo "symbol-scan: --instrumented requires a build directory" >&2
        exit 2
    fi
fi

if [[ "${1:-}" == "--prefix" ]]; then
    SCAN_MODE="prefix"
    SCAN_ROOT="${2:-}"
    if [[ -z "$SCAN_ROOT" ]]; then
        echo "symbol-scan: --prefix requires an install prefix" >&2
        exit 2
    fi
    if [[ "${3:-}" == "--leaf-build" ]]; then
        LEAF_BUILD="${4:-}"
        if [[ ! -d "$LEAF_BUILD" ]]; then
            echo "symbol-scan: --leaf-build requires a build directory" >&2
            exit 2
        fi
    elif [[ -n "${3:-}" ]]; then
        echo "symbol-scan: unknown argument '${3}'" >&2
        exit 2
    fi
else
    SCAN_MODE="build"
    SCAN_ROOT="${1:-build}"
fi

if [[ ! -d "$SCAN_ROOT" ]]; then
    echo "symbol-scan: $SCAN_MODE directory '$SCAN_ROOT' not found" >&2
    exit 2
fi

if ! command -v "$NM" >/dev/null 2>&1; then
    echo "symbol-scan: $NM not found on PATH" >&2
    exit 2
fi

# Forbidden symbol namespaces, matched against the *demangled* name anchored at
# its start. Anchoring is what keeps the upb-generated accessors legal: upb emits
# C symbols like `google_protobuf_FileDescriptorProto_set_name`, which are upb's
# own generated code and must NOT trip `google::protobuf::` (the C++ runtime).
FORBIDDEN_PATTERN='^(absl::|absl_|grpc::|grpc_|GRPC_|google::protobuf::)'

# Vendored upb / utf8_range symbols under their *upstream* names. These are
# members of the dependency closure, so they are not a rule-13 violation — but
# they must not ship unprefixed. ICP 0020 Decision 4: every vendored global is
# renamed to `microtel_<upstream name>` by the force-included rename header
# `third_party/upb/microtel_upb_rename.h`, so that a consumer who also links
# real upb cannot get two definitions of `upb_Arena_Init` and a silent static-
# link selection between them.
#
# The `^` anchor is load-bearing in the other direction too: a correctly renamed
# symbol starts with `microtel_`, so it can never match this pattern. Anything
# that does match escaped the rename header — usually a symbol added by a upb
# pin bump. The fix is to regenerate the header, not to widen this pattern; the
# recipe is in the header's comment block.
UNPREFIXED_VENDORED_PATTERN='^(_?upb_|_?kUpb_|kWyhashSalt$|UPB_linkarr|utf8_range_)'

# glog / gflags / log4cxx, matched like FORBIDDEN_PATTERN (demangled, anchored,
# defined or undefined). glog and gflags live in `google::` (gflags also in
# `gflags::` and the `fL?::` flag namespaces); log4cxx in `log4cxx::`. None of
# these is a member of CLAUDE.md rule 12's closure, so nothing shipped may
# reference them — only the header-only bridges, compiled by the consumer, do.
# `google::protobuf::` also matches here; it is already reported by pass 1.
LOG_BRIDGE_PATTERN='^(google::|gflags::|fL[BIS]::|log4cxx::)'
# Pass 4, demangled. The first is not anchored: a toml type also names symbols of
# other libraries, such as std::vector<toml::v3::...>. The second is matched
# against undefined symbols only.
TOML_UPSTREAM_PATTERN='(^|[^A-Za-z0-9_:])(::)?toml::'
TOML_PRIVATE_PATTERN='(^|[^A-Za-z0-9_:])microtel_toml::'

# This pass looks at *externally visible* symbols only (`nm -g`: `T`/`D`/`R`/`B`,
# weak `W`/`V`, and undefined `U`). That is precisely the collision surface —
# a file-local `t upb_mapsorter_cmpi64` is never a candidate when the linker
# resolves a consumer's reference, so renaming it buys nothing.
#
# Restricting to global linkage also makes the gate deterministic. `UPB_INLINE`
# functions are emitted out-of-line (weak) at -O0 and inlined away at -O2, and
# file-local statics come and go with the compiler's own inlining decisions —
# measured on this pin, the all-linkage symbol set differs between clang and gcc
# at the same -O level, while the global set is byte-identical across
# clang-Debug, gcc-Debug and clang-Release (Release being a strict subset).
# A gate that fires on inlining decisions would be a flake, not a check.
NM_VENDORED_FLAGS=(-A -C -g)

# Shipped artifacts. `libmicrotel_*.a` covers every component archive including
# the vendored upb runtime and utf8_range; the preflight binary is the shipped
# operator CLI. `microtel_header_check` is the M0 compile check and is
# deliberately excluded — it is never shipped.
#
# In prefix mode the search is confined to the install tree's lib*/ and bin/
# (libdir is `lib` or `lib64` depending on the distribution), plus tools/,
# where a vcpkg install puts the preflight binary (tools/microtel/), so it can
# only find artifacts that an install actually placed there. In build mode it
# sweeps the whole build directory, which is why an intermediate archive that
# never ships can still be scanned — harmless, but it is the looser check.
if [[ "$SCAN_MODE" == "prefix" ]]; then
    mapfile -t ARTIFACTS < <(
        {
            find "$SCAN_ROOT"/lib* -type f -name "libmicrotel_*.a"
            find "$SCAN_ROOT"/bin "$SCAN_ROOT"/tools -type f -perm -u+x -name "microtel-preflight"
        } 2>/dev/null | sort
    )
else
    mapfile -t ARTIFACTS < <(
        {
            find "$SCAN_ROOT" -type f -name "libmicrotel_*.a"
            find "$SCAN_ROOT" -type f -perm -u+x -name "microtel-preflight"
        } 2>/dev/null | sort
    )
fi

# --leaf-build: the leaf archives are not installed yet, so a --prefix scan
# takes them from the named build tree. Asking for them and finding none fails
# for the same reason an empty scan does.
if [[ -n "$LEAF_BUILD" ]]; then
    mapfile -t LEAF_ARTIFACTS < <(
        find "$LEAF_BUILD" -type f -name "libmicrotel_leaf*.a" 2>/dev/null | sort
    )
    if [[ ${#LEAF_ARTIFACTS[@]} -eq 0 ]]; then
        echo "symbol-scan: no leaf archives found under '$LEAF_BUILD'" >&2
        echo "symbol-scan: configure it with -DMICROTEL_BUILD_LEAF=ON and build first" >&2
        exit 2
    fi
    ARTIFACTS+=("${LEAF_ARTIFACTS[@]}")
fi

# A scan that finds nothing must fail, not pass. Otherwise a build-layout change
# silently turns this gate into a no-op that still reports green.
if [[ ${#ARTIFACTS[@]} -eq 0 ]]; then
    echo "symbol-scan: no shipped artifacts found under '$SCAN_ROOT'" >&2
    if [[ "$SCAN_MODE" == "prefix" ]]; then
        echo "symbol-scan: run 'cmake --install <build> --prefix $SCAN_ROOT' first" >&2
    else
        echo "symbol-scan: build first, or fix the artifact globs in this script" >&2
    fi
    exit 2
fi

echo "symbol-scan: checking ${#ARTIFACTS[@]} shipped artifacts under $SCAN_ROOT"

# Symbol names in one artifact, one per line, defined and undefined alike.
#
# `nm -A` prefixes every line with `archive:object:`, which removes the
# standalone `object.o:` header lines that would otherwise be mistaken for
# symbols (an archive member named grpc_wire_codec.cpp.o is not a grpc symbol).
# The three seds strip that prefix, then the address column, then the type
# column, leaving the demangled symbol name alone on the line.
#
# $1 is the artifact; remaining arguments are the nm flags to use.
symbols_of() {
    local artifact="$1"
    shift
    "$NM" "$@" "$artifact" 2>/dev/null \
        | sed 's/^[^:]*:[^:]*: *//' \
        | sed 's/^[0-9a-fA-F]* //' \
        | sed 's/^[A-Za-z] //'
}

# The leaf pass (docs/leaf-concentrator-design.md §7.6), run only when a leaf
# archive is among the artifacts. The leaf is C and links into firmware that
# may have no C++ runtime at all, and its symbols share a global namespace with
# the firmware's own, so:
#
#   - libmicrotel_leaf.a and the C archives it links (the vendored upb runtime,
#     the generated upb accessors, utf8_range) must not define or reference
#     any C++ runtime symbol. Matched on the *mangled* name, since a C++
#     function's mangling is what makes it one.
#   - every global libmicrotel_leaf.a defines starts with `microtel_leaf_`
#     (§1.9). Only defined symbols count: its undefined references are to libc
#     and to the renamed upb archives, which the passes above already cover.
#
#   - the leaf's public globals (microtel_leaf_ but not microtel_leaf_internal_)
#     are fixed (docs/leaf-metrics-logs-design.md §6, "Trace-only invariance").
#     When libmicrotel_leaf.a defines microtel_leaf_span_start, they are
#     exactly those listed in ci/scripts/leaf-public-symbols.txt plus
#     microtel_leaf_features: v1.4.0's API. Without it (a leaf built with
#     MICROTEL_LEAF_TRACES=0), they are that set less the trace API (the span
#     and encode functions), so a trace function that is not compiled out
#     fails here too. A leaf with metrics (it defines
#     microtel_leaf_metrics_attach) also defines the metrics API of
#     ci/scripts/leaf-public-symbols-metrics.txt: the `metrics` group, and
#     each metric kind's group whole or not at all. A leaf with logs (it
#     defines microtel_leaf_logs_attach) also defines the logs API of
#     ci/scripts/leaf-public-symbols-logs.txt: the `logs` group, and
#     microtel_leaf_log_emit_in_span if and only if traces are on too.
#
#   - a wire leaf needs no heap: when libmicrotel_leaf.a is built with the
#     wire backend (it defines microtel_leaf_internal_wire_put_len_field,
#     which backend_wire.c, the wire backend's common file, defines whatever
#     signals are on; ICP 0051 Decision 3), it may not reference an
#     allocator. This is the mechanical
#     form of §7.6's "the wire leaf needs no heap". A upb leaf does reference
#     malloc: upb falls back to the heap when no scratch buffer is configured
#     (§2.2).
#
# The generated upb archive keeps its unprefixed `opentelemetry_*` names, as
# CLAUDE.md rule 13 allows, so the prefix check applies to the leaf's own
# archive only.
LEAF_ARCHIVE_NAME='libmicrotel_leaf.a'
LEAF_C_ARCHIVES_PATTERN='/libmicrotel_(leaf|upb_runtime|upb_gen|utf8_range)\.a$'
CXX_RUNTIME_PATTERN='^(_Z|__cxa_|__gxx_personality)'
LEAF_PREFIX_PATTERN='^microtel_leaf_'
NO_HEAP_LEAF_MARKER='^microtel_leaf_internal_wire_put_len_field$'
LEAF_INTERNAL_PATTERN='^microtel_leaf_internal_'
LEAF_TRACES_MARKER='microtel_leaf_span_start'
LEAF_PUBLIC_LIST="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/leaf-public-symbols.txt"
LEAF_PUBLIC_ADDED='microtel_leaf_features'
LEAF_TRACE_API_PATTERN='^microtel_leaf_(span_|encode)'
LEAF_METRICS_LIST="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/leaf-public-symbols-metrics.txt"
LEAF_METRICS_MARKER='microtel_leaf_metrics_attach'
LEAF_LOGS_LIST="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/leaf-public-symbols-logs.txt"
LEAF_LOGS_MARKER='microtel_leaf_logs_attach'
HEAP_PATTERN='^(malloc|calloc|realloc|free|aligned_alloc|posix_memalign)$'

forbidden_violations=0
unprefixed_violations=0
bridge_violations=0
leaf_violations=0
toml_violations=0

for artifact in "${ARTIFACTS[@]}"; do
    hits=$(symbols_of "$artifact" -A -C | grep -E "$FORBIDDEN_PATTERN" | sort -u || true)
    if [[ -n "$hits" ]]; then
        echo "symbol-scan: FORBIDDEN symbols in $artifact" >&2
        echo "$hits" | sed 's/^/    /' >&2
        forbidden_violations=$((forbidden_violations + 1))
    fi

    hits=$(
        symbols_of "$artifact" "${NM_VENDORED_FLAGS[@]}" \
            | grep -E "$UNPREFIXED_VENDORED_PATTERN" \
            | sort -u || true
    )
    if [[ -n "$hits" ]]; then
        echo "symbol-scan: UNPREFIXED vendored symbols in $artifact" >&2
        echo "$hits" | sed 's/^/    /' >&2
        unprefixed_violations=$((unprefixed_violations + 1))
    fi

    hits=$(symbols_of "$artifact" -A -C | grep -E "$LOG_BRIDGE_PATTERN" | sort -u || true)
    if [[ -n "$hits" ]]; then
        echo "symbol-scan: LOG BRIDGE dependency symbols in $artifact" >&2
        echo "$hits" | sed 's/^/    /' >&2
        bridge_violations=$((bridge_violations + 1))
    fi

    hits=$(symbols_of "$artifact" -A -C | grep -E "$TOML_UPSTREAM_PATTERN" | sort -u || true)
    if [[ -n "$hits" ]]; then
        echo "symbol-scan: UNRENAMED toml++ symbols in $artifact" >&2
        echo "$hits" | sed 's/^/    /' >&2
        toml_violations=$((toml_violations + 1))
    fi

    hits=$(symbols_of "$artifact" -A -C -u | grep -E "$TOML_PRIVATE_PATTERN" | sort -u || true)
    if [[ -n "$hits" ]]; then
        echo "symbol-scan: UNDEFINED toml++ symbols in $artifact" >&2
        echo "$hits" | sed 's/^/    /' >&2
        toml_violations=$((toml_violations + 1))
    fi

done

leaf_present=0
heap_free_leaf=0
traces_leaf=0
core_leaf=0
metrics_leaf=0
logs_leaf=0

# The metrics API a leaf archive whose public globals are $1 may define: the
# `metrics` group of LEAF_METRICS_LIST when it defines the marker, and with it
# every symbol of each kind group of which it defines one. Empty without the
# marker.
leaf_metrics_expected() {
    local public="$1" group symbol
    if ! grep -qx "$LEAF_METRICS_MARKER" <<<"$public"; then
        return 0
    fi
    while read -r group symbol; do
        if [[ "$group" == metrics ]] || grep -qx "$symbol" <<<"$public"; then
            echo "$group"
        fi
    done < <(grep -v '^#' "$LEAF_METRICS_LIST") | sort -u | while read -r group; do
        awk -v g="$group" '$1 == g { print $2 }' "$LEAF_METRICS_LIST"
    done
}

# The logs API a leaf archive whose public globals are $1 must define: the
# `logs` group of LEAF_LOGS_LIST when it defines the marker, and with traces
# the `logs+traces` group, required by the signals and not by its presence.
# Empty without the marker.
leaf_logs_expected() {
    local public="$1"
    if ! grep -qx "$LEAF_LOGS_MARKER" <<<"$public"; then
        return 0
    fi
    awk '$1 == "logs" { print $2 }' "$LEAF_LOGS_LIST"
    if grep -qx "$LEAF_TRACES_MARKER" <<<"$public"; then
        awk '$1 == "logs+traces" { print $2 }' "$LEAF_LOGS_LIST"
    fi
}

for artifact in "${ARTIFACTS[@]}"; do
    if [[ $INSTRUMENTED -eq 1 ]]; then
        break
    fi
    if [[ "$(basename "$artifact")" == "$LEAF_ARCHIVE_NAME" ]]; then
        leaf_present=1
        # Not grep -q: it would stop reading early, nm would die of SIGPIPE,
        # and pipefail would make the test false, skipping the no-heap check.
        if symbols_of "$artifact" -A -g --defined-only | grep -E "$NO_HEAP_LEAF_MARKER" >/dev/null; then
            heap_free_leaf=1
        fi
    fi
done

if [[ $leaf_present -eq 1 ]]; then
    for artifact in "${ARTIFACTS[@]}"; do
        if [[ ! "$artifact" =~ $LEAF_C_ARCHIVES_PATTERN ]]; then
            continue
        fi
        if [[ $heap_free_leaf -eq 1 && "$(basename "$artifact")" == "$LEAF_ARCHIVE_NAME" ]]; then
            hits=$(symbols_of "$artifact" -A -u | grep -E "$HEAP_PATTERN" | sort -u || true)
            if [[ -n "$hits" ]]; then
                echo "symbol-scan: heap allocator referenced by heap-free leaf archive $artifact" >&2
                echo "$hits" | sed 's/^/    /' >&2
                leaf_violations=$((leaf_violations + 1))
            fi
        fi
        hits=$(symbols_of "$artifact" -A | grep -E "$CXX_RUNTIME_PATTERN" | sort -u || true)
        if [[ -n "$hits" ]]; then
            echo "symbol-scan: C++ runtime symbols in leaf closure archive $artifact" >&2
            echo "$hits" | sed 's/^/    /' >&2
            leaf_violations=$((leaf_violations + 1))
        fi
        if [[ "$(basename "$artifact")" != "$LEAF_ARCHIVE_NAME" ]]; then
            continue
        fi
        hits=$(
            symbols_of "$artifact" -A -g --defined-only \
                | grep -Ev "$LEAF_PREFIX_PATTERN" \
                | sort -u || true
        )
        if [[ -n "$hits" ]]; then
            echo "symbol-scan: leaf globals without the microtel_leaf_ prefix in $artifact" >&2
            echo "$hits" | sed 's/^/    /' >&2
            leaf_violations=$((leaf_violations + 1))
        fi
        public=$(
            symbols_of "$artifact" -A -g --defined-only \
                | grep -E "$LEAF_PREFIX_PATTERN" \
                | grep -Ev "$LEAF_INTERNAL_PATTERN" \
                | sort -u || true
        )
        expected=$({ grep -v '^#' "$LEAF_PUBLIC_LIST"; echo "$LEAF_PUBLIC_ADDED"; } | sort -u)
        if grep -qx "$LEAF_TRACES_MARKER" <<<"$public"; then
            traces_leaf=1
            which="v1.4.0's"
        else
            core_leaf=1
            expected=$(grep -Ev "$LEAF_TRACE_API_PATTERN" <<<"$expected")
            which="v1.4.0's less the trace API (a leaf without traces)"
        fi
        metrics_api=$(leaf_metrics_expected "$public")
        if [[ -n "$metrics_api" ]]; then
            metrics_leaf=1
            expected=$({ echo "$expected"; echo "$metrics_api"; } | sort -u)
            which="$which plus the metrics API"
        fi
        logs_api=$(leaf_logs_expected "$public")
        if [[ -n "$logs_api" ]]; then
            logs_leaf=1
            expected=$({ echo "$expected"; echo "$logs_api"; } | sort -u)
            which="$which plus the logs API"
        fi
        hits=$(diff <(echo "$expected") <(echo "$public") || true)
        if [[ -n "$hits" ]]; then
            echo "symbol-scan: leaf public globals differ from $which in $artifact" >&2
            echo "symbol-scan: (< expected only, > defined only; $LEAF_PUBLIC_LIST," \
                "$LEAF_METRICS_LIST, $LEAF_LOGS_LIST)" >&2
            grep -E '^[<>]' <<<"$hits" | sed 's/^/    /' >&2
            leaf_violations=$((leaf_violations + 1))
        fi
    done
fi

if [[ $forbidden_violations -ne 0 ]]; then
    echo >&2
    echo "symbol-scan: $forbidden_violations artifact(s) violate the dependency closure." >&2
    echo "symbol-scan: see CLAUDE.md rules 12-13 and docs/ci-architecture.md (symbol-scan)." >&2
fi

if [[ $unprefixed_violations -ne 0 ]]; then
    echo >&2
    echo "symbol-scan: $unprefixed_violations artifact(s) ship vendored upb/utf8_range" >&2
    echo "symbol-scan: symbols under their upstream names. Every vendored global must" >&2
    echo "symbol-scan: carry the microtel_ prefix — see ICP 0020 Decision 4 and the" >&2
    echo "symbol-scan: regeneration recipe in third_party/upb/microtel_upb_rename.h." >&2
fi

if [[ $bridge_violations -ne 0 ]]; then
    echo >&2
    echo "symbol-scan: $bridge_violations artifact(s) reference glog, gflags or log4cxx." >&2
    echo "symbol-scan: The log bridges are header-only and must stay out of every shipped" >&2
    echo "symbol-scan: archive — see src/adapters/glog/README.md and ICP 0014." >&2
fi

if [[ $leaf_violations -ne 0 ]]; then
    echo >&2
    echo "symbol-scan: $leaf_violations leaf check(s) failed. The leaf and its C archives" >&2
    echo "symbol-scan: carry no C++ runtime, every leaf global starts with microtel_leaf_," >&2
    echo "symbol-scan: a wire leaf references no heap allocator, and the leaf keeps" >&2
    echo "symbol-scan: v1.4.0's public globals — see docs/leaf-concentrator-design.md" >&2
    echo "symbol-scan: §1.9, §7.6 and docs/leaf-metrics-logs-design.md §6." >&2
fi

if [[ $toml_violations -ne 0 ]]; then
    echo >&2
    echo "symbol-scan: $toml_violations toml++ violation(s): a symbol in upstream's toml:: namespace," >&2
    echo "symbol-scan: or an undefined microtel_toml:: one. microtel compiles toml++ header-only and" >&2
    echo "symbol-scan: renamed; see src/common/config/tomlplusplus.hpp and the toml++ block" >&2
    echo "symbol-scan: in the root CMakeLists.txt and CLAUDE.md rule 12." >&2
fi

total_violations=$((forbidden_violations + unprefixed_violations + bridge_violations))
total_violations=$((total_violations + leaf_violations + toml_violations))
if [[ $total_violations -ne 0 ]]; then
    exit 1
fi

echo "symbol-scan: clean — no gRPC, abseil, or protobuf-cpp symbols"
echo "symbol-scan: clean — no unprefixed vendored upb/utf8_range symbols"
echo "symbol-scan: clean — no glog, gflags or log4cxx symbols"
echo "symbol-scan: clean — no upstream-named or undefined toml++ symbols"
if [[ $INSTRUMENTED -eq 1 ]]; then
    echo "symbol-scan: leaf pass skipped — instrumented build tree"
fi
if [[ $leaf_present -eq 1 ]]; then
    echo "symbol-scan: clean — leaf closure has no C++ runtime; leaf globals are prefixed"
fi
if [[ $heap_free_leaf -eq 1 ]]; then
    echo "symbol-scan: clean — the wire leaf references no heap allocator"
fi
if [[ $traces_leaf -eq 1 ]]; then
    echo "symbol-scan: clean — the leaf's public globals are v1.4.0's plus $LEAF_PUBLIC_ADDED"
fi
if [[ $core_leaf -eq 1 ]]; then
    echo "symbol-scan: clean — the leaf without traces defines v1.4.0's public globals less the trace API, plus $LEAF_PUBLIC_ADDED"
fi
if [[ $metrics_leaf -eq 1 ]]; then
    echo "symbol-scan: clean — the leaf with metrics defines the metrics API of its kinds and nothing else"
fi
if [[ $logs_leaf -eq 1 ]]; then
    echo "symbol-scan: clean — the leaf with logs defines the logs API, with log_emit_in_span exactly when it has traces"
fi
