#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Worst-case stack depth of the leaf's public entry points (issue #351).

Reads the call-graph files GCC writes with -fcallgraph-info=su (one `.ci` per
translation unit: every function's static frame size and its call edges) from a
leaf build tree, and walks the call graph from each public entry point to its
deepest path.

Indirect calls are resolved from the INDIRECT table, which names every
function-pointer call reachable from the leaf and what it can reach:

  - the application's callbacks (clock, random source, write sink) are not
    counted: their stack is the application's;
  - upb's allocator calls reach the backend's refusing allocator or upb's
    global (malloc) one;
  - the wire backend calls the write sink and, in a leaf with several signals,
    each signal's items through wire_signal (backend_wire.h): the walk takes
    the deepest signal's for every signal's encode, so the others' figures are
    upper bounds. It does not recurse: its call graph is a DAG.

Recursion is allowed only where RECURSION declares it, up to the message
nesting it follows. An indirect call the table does not resolve, or a cycle it
does not declare, fails the run, so the figure cannot silently leave a path out.

libc (memcpy, memset, ...) has no .ci file and counts as 0 bytes; the functions
are listed under the table.

With --gate=<bytes> (the trace-only Cortex-M0+ wire budget,
docs/leaf-metrics-logs-design.md §5, which leaf-footprint.sh passes), any entry
point deeper than the gate exits 1 after the table.

--profile=<traces|metrics|metrics-histogram|logs|all> (traces by default) names the
signals the leaf was built with, and so its public entry points and its
deepest message nesting.

Soft-float: on a core with no FPU (Cortex-M0+) GCC calls libgcc routines for
floating point (__aeabi_l2d, __aeabi_dadd, ...), which the call graph lists as
callees. The leaf does no floating point: the histogram builds its doubles'
bit patterns in integer arithmetic (design §2.2 question 2). An entry point
that reaches a soft-float routine exits 1, and the routines are listed with
their callers.

Usage: leaf-stack.py <build-dir> <upb|wire> [label] [--gate=<bytes>] [--profile=<profile>]
"""

import os
import re
import sys

CORE_ENTRY_POINTS = (
    "microtel_leaf_init",
    "microtel_leaf_clock_sync",
)

# Each profile's entry points beyond the core's, and the deepest OTLP nesting
# its payload has:
#   traces:  Request > ResourceSpans > ScopeSpans > Span > Event > KeyValue >
#            AnyValue (7)
#   metrics: Request > ResourceMetrics > ScopeMetrics > Metric > Sum >
#            NumberDataPoint > KeyValue > AnyValue (8); a histogram's is as
#            deep: ... > Histogram > HistogramDataPoint > ...
#   logs:    Request > ResourceLogs > ScopeLogs > LogRecord > KeyValue >
#            AnyValue (6)
TRACES = (
    "microtel_leaf_span_start",
    "microtel_leaf_span_start_remote",
    "microtel_leaf_span_set_attribute",
    "microtel_leaf_span_add_event",
    "microtel_leaf_span_set_status",
    "microtel_leaf_span_end",
    "microtel_leaf_encode",
    "microtel_leaf_encode_to",
    "microtel_leaf_encoded_size",
)
METRICS = (
    "microtel_leaf_metrics_attach",
    "microtel_leaf_counter_add",
    "microtel_leaf_updown_counter_add",
    "microtel_leaf_gauge_set_i64",
    "microtel_leaf_gauge_set_f64",
    "microtel_leaf_metrics_encode",
    "microtel_leaf_metrics_encode_to",
    "microtel_leaf_metrics_encoded_size",
)
HISTOGRAM = ("microtel_leaf_histogram_record",)
LOGS = (
    "microtel_leaf_logs_attach",
    "microtel_leaf_log_emit",
    "microtel_leaf_logs_encode",
    "microtel_leaf_logs_encode_to",
    "microtel_leaf_logs_encoded_size",
)
LOGS_IN_SPAN = ("microtel_leaf_log_emit_in_span",)  # with traces and logs
PROFILES = {
    "traces": (TRACES, 7),
    "metrics": (METRICS, 8),
    "metrics-histogram": (METRICS + HISTOGRAM, 8),
    "logs": (LOGS, 6),
    "all": (TRACES + METRICS + HISTOGRAM + LOGS + LOGS_IN_SPAN, 8),
}

# libgcc's floating-point routines: the ARM EABI names (__aeabi_dadd,
# __aeabi_l2d, __aeabi_cdcmple, __aeabi_f2d, ...) and the generic ones
# (__adddf3, __floatdidf, __fixdfdi, __extendsfdf2, ...).
SOFT_FLOAT_RE = re.compile(
    r"^__aeabi_(d|f|cd|cf|i2d|ui2d|l2d|ul2d|i2f|ui2f|l2f|ul2f)"
    r"|^__(add|sub|mul|div|neg|eq|ne|lt|le|gt|ge|cmp|unord|extend|trunc|float|fix)[a-z]*[sdtx]f\d?$")

USER = "user"  # an application callback: not counted

UPB_ALLOCATORS = ("refuse_alloc", "upb_global_allocfunc")

# Every indirect call site reachable from the leaf, by calling function.
INDIRECT = {
    "microtel_leaf_internal_read_clock": USER,  # config.now_ns
    "next_id_word": USER,  # config.random_bytes
    "microtel_leaf_internal_upb_deliver": USER,  # the encode_to write callback (upb)
    "wire_put": USER,  # the encode_to write callback (wire)
    # wire with several signals: each entry point's items (backend_wire.h,
    # wire_signal). The walk takes the deepest for every signal's encode, so
    # the shallower ones are upper bounds.
    "microtel_leaf_internal_wire_request": (
        "spans_size", "emit_spans", "metrics_size", "emit_metrics", "logs_size", "emit_logs"),
    # upb: alloc.h's upb_malloc / upb_realloc / upb_free
    "microtel__upb_Arena_SlowMalloc_dont_copy_me__upb_internal_use_only": UPB_ALLOCATORS,
    "microtel_upb_Arena_Init": UPB_ALLOCATORS,
    "microtel_upb_Arena_Free": UPB_ALLOCATORS,
    "upb_Encoder_Encode": UPB_ALLOCATORS,
    "_upb_mapsorter_resize": UPB_ALLOCATORS,
}

# Declared recursion: the functions allowed to re-enter themselves, and how
# often. Every other cycle in the call graph fails the run.
#
# upb's encoder enters encode_message once per nested message (the profile's
# depth, filled in by main), and nothing else in the leaf recurses. The wire
# backend declares nothing: any cycle there fails the run.
RECURSION = {
    "upb": {"encode_message": 0},
    "wire": {},
}

NODE_RE = re.compile(r'^node: \{ title: "([^"]+)" label: "([^"]*)"')
EDGE_RE = re.compile(r'^edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"')
SIZE_RE = re.compile(r"\\n(\d+) bytes \(([a-z,]+)\)")


def base_name(title):
    """`/path/file.c:name.isra.0` -> `name`."""
    name = title.rsplit(":", 1)[-1]
    return name.split(".", 1)[0]


class Graph:
    """Frame sizes and call edges of every function in the .ci files."""

    def __init__(self):
        self.frame = {}  # title -> bytes
        self.dynamic = set()
        self.edges = {}  # title -> [callee title]
        self.by_name = {}  # base name -> title (defined functions)

    def load(self, path):
        with open(path, encoding="utf-8") as fh:
            for line in fh:
                node = NODE_RE.match(line)
                if node:
                    size = SIZE_RE.search(node.group(2))
                    if size:
                        self.frame[node.group(1)] = int(size.group(1))
                        if "dynamic" in size.group(2):
                            self.dynamic.add(node.group(1))
                    continue
                edge = EDGE_RE.match(line)
                if edge:
                    callees = self.edges.setdefault(edge.group(1), [])
                    if edge.group(2) not in callees:
                        callees.append(edge.group(2))

    def index(self):
        for title in self.frame:
            name = base_name(title)
            if name in self.by_name and self.frame[self.by_name[name]] >= self.frame[title]:
                continue
            self.by_name[name] = title


class Walker:
    """Depth-first search over (function, recursion counts) states.

    A state determines everything below it, so results are memoised by state.
    The counts say how often each declared recursive function is already on
    the path.
    """

    def __init__(self, graph, backend, message_depth):
        self.graph = graph
        self.recursion = {name: message_depth for name in RECURSION[backend]}
        self.external = set()
        self.unknown = set()
        self.cycles = set()
        self.memo = {}

    def targets(self, caller, callee):
        """Titles a call edge can reach."""
        if callee != "__indirect_call":
            return [callee]
        rule = INDIRECT.get(base_name(caller))
        if rule is None:
            self.unknown.add(base_name(caller))
            return []
        if rule == USER:
            return []
        return [self.graph.by_name[name] for name in rule if name in self.graph.by_name]

    def enter(self, title, counts):
        """The recursion counts on entering `title`, or None past its cap."""
        name = base_name(title)
        if name not in self.recursion:
            return counts
        seen = dict(counts)
        seen[name] = seen.get(name, 0) + 1
        if seen[name] > self.recursion[name]:
            return None
        return tuple(sorted(seen.items()))

    def worst(self, title, counts, on_path):
        """(bytes, [titles]) of the deepest path from `title`."""
        if title not in self.graph.frame:
            self.external.add(base_name(title))
            return 0, []
        state = (title, counts)
        if state in self.memo:
            return self.memo[state]
        on_path.add(state)
        best, best_path = 0, []
        for callee in self.graph.edges.get(title, []):
            for target in self.targets(title, callee):
                next_counts = self.enter(target, counts)
                if next_counts is None:
                    continue
                if (target, next_counts) in on_path:
                    self.cycles.add(base_name(target))
                    continue
                depth, sub = self.worst(target, next_counts, on_path)
                if depth > best:
                    best, best_path = depth, sub
        on_path.discard(state)
        result = (self.graph.frame[title] + best, [title] + best_path)
        self.memo[state] = result
        return result


def soft_float_reached(graph, walker, entry):
    """The soft-float routines reachable from `entry`, and the functions
    calling each."""
    seen = set()
    todo = [entry]
    reached = {}
    while todo:
        title = todo.pop()
        if title in seen:
            continue
        seen.add(title)
        for callee in graph.edges.get(title, []):
            for target in walker.targets(title, callee):
                if SOFT_FLOAT_RE.match(base_name(target)):
                    reached.setdefault(base_name(target), set()).add(base_name(title))
                elif target not in seen:
                    todo.append(target)
    return reached


def soft_float_report(graph, walker, entries):
    """Report lines, and the entry points that reach soft float: any is one
    too many."""
    callers = {}
    offenders = []
    for entry in entries:
        reached = soft_float_reached(graph, walker, entry)
        for routine, by in reached.items():
            callers.setdefault(routine, set()).update(by)
        if reached:
            offenders.append(f"{entry} ({', '.join(sorted(reached))})")
    if not callers:
        return ["Soft-float: no entry point reaches a soft-float routine."], offenders
    called = "; ".join(f"`{r}` from {', '.join(f'`{c}`' for c in sorted(by))}"
                       for r, by in sorted(callers.items()))
    return [f"**Soft-float routines the leaf calls** (none expected): {called}; "
            "reached from " + ", ".join(offenders) + "."], offenders


def summarise(path):
    """The deepest path as the leaf's own frames, plus the frame count."""
    own = [base_name(t) for t in path[1:] if "/leaf/src/" in t or t.startswith("microtel_leaf")]
    return f"{' > '.join(own) or '-'} ({len(path)} frames)"


def load_graph(build_dir):
    graph = Graph()
    for root, _dirs, files in os.walk(build_dir):
        if "CompilerId" in root:
            continue
        for name in files:
            if name.endswith(".ci"):
                graph.load(os.path.join(root, name))
    graph.index()
    return graph


def main(argv):
    gate = None
    profile = "traces"
    args = []
    for arg in argv[1:]:
        if arg.startswith("--gate="):
            gate = int(arg.split("=", 1)[1])
        elif arg.startswith("--profile="):
            profile = arg.split("=", 1)[1]
        else:
            args.append(arg)
    if len(args) < 2 or args[1] not in RECURSION or profile not in PROFILES:
        print(__doc__, file=sys.stderr)
        return 2
    build_dir, backend = args[0], args[1]
    label = args[2] if len(args) > 2 else backend
    graph = load_graph(build_dir)
    if not graph.frame:
        print(f"leaf-stack: no .ci files under {build_dir} (build with -fcallgraph-info=su)",
              file=sys.stderr)
        return 2

    entry_points, message_depth = PROFILES[profile]
    walker = Walker(graph, backend, message_depth)
    rows = []
    for entry in CORE_ENTRY_POINTS + entry_points:
        if entry not in graph.frame:
            print(f"leaf-stack: {entry} not found in the call graph", file=sys.stderr)
            return 1
        depth, path = walker.worst(entry, (), set())
        rows.append((entry, depth, path))
    if walker.unknown:
        print("leaf-stack: indirect calls not resolved in leaf-stack.py, from: "
              + ", ".join(sorted(walker.unknown)), file=sys.stderr)
        return 1
    if walker.cycles:
        print("leaf-stack: recursion not declared in leaf-stack.py, through: "
              + ", ".join(sorted(walker.cycles)), file=sys.stderr)
        return 1

    print(f"Worst-case stack, {label} (static call graph, `-fcallgraph-info=su`):\n")
    print("| entry point | bytes | deepest path through the leaf's own code |")
    print("|---|---:|---|")
    for entry, depth, path in rows:
        print(f"| `{entry}` | {depth:,} | {summarise(path)} |")
    print()
    soft_lines, soft_offenders = soft_float_report(graph, walker, CORE_ENTRY_POINTS + entry_points)
    for line in soft_lines:
        print(line)
    print()
    print("Not counted (no call-graph data): "
          + ", ".join(f"`{n}`" for n in sorted(walker.external)) + ".")
    if graph.dynamic:
        print("Dynamic frames (the figure is a lower bound): "
              + ", ".join(sorted(base_name(t) for t in graph.dynamic)) + ".")
    failed = 0
    if soft_offenders:
        print("leaf-stack: soft-float routines reached (the leaf must do no floating point): "
              + ", ".join(soft_offenders), file=sys.stderr)
        failed = 1
    if gate is None:
        return failed
    deepest = max(depth for _, depth, _ in rows)
    verdict = "WITHIN" if deepest <= gate else "OVER"
    print(f"\n**{verdict} the {gate:,}-byte trace-only stack gate** (deepest entry point "
          f"{deepest:,} bytes; docs/leaf-metrics-logs-design.md §5). A gate: over it fails the job.")
    over = [entry for entry, depth, _ in rows if depth > gate]
    if over:
        print(f"leaf-stack: {label}: over the {gate:,}-byte stack gate: " + ", ".join(over),
              file=sys.stderr)
        return 1
    return failed


if __name__ == "__main__":
    sys.exit(main(sys.argv))
