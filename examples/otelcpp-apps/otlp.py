# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""What the applications' compare.py scripts share: reading the OTLP that
collector.yaml wrote, checking it, and comparing two captures field by field."""

import collections
import json
import pathlib
import re
import sys

ABSENT = "(absent)"


def fault(number, what):
    """The reason for a known difference that is a fault in microtel."""
    return f"FAULT  {what}: https://github.com/microtel-org/microtel/issues/{number}"


DUPLICATE_KEYS = fault(645, "an attribute that is set twice is sent twice (the original does it too)")


def known_everywhere(sdk_version):
    """Differences every application shows, given the opentelemetry-cpp version of
    the original. docs/otelcpp-shim-applications.md explains each. A known
    difference is a path, the original's value and the shim's, all regular
    expressions that must match completely, and the reason."""
    return [(rf".*/resource/telemetry\.sdk\.{key}", re.escape(f"stringValue:{val}"),
             re.escape(ABSENT), fault(631, "telemetry.sdk.* is missing from the resource"))
            for key, val in (("name", "opentelemetry"), ("language", "cpp"),
                             ("version", sdk_version))]


PARENT_FLAGS = "microtel's span flags say whether the parent is remote, the original's do not"
LOCAL_PARENT = (r"traces/.*/remote-parent flags", "0x0", "0x100", PARENT_FLAGS)


def is_id(text, length):
    """Whether this is a trace or span id: `length` hex digits, not all zero."""
    return re.fullmatch(rf"[0-9a-f]{{{length}}}", text) is not None and text.strip("0") != ""


class Capture:
    """One run's telemetry: `fields` is what is compared, `problems` what is
    wrong with the capture on its own, `faults` counts known faults that no
    difference shows."""

    def __init__(self, directory):
        self.directory = pathlib.Path(directory)
        self.fields = {}
        self.problems = []
        self.faults = collections.Counter()
        self.keys = {}
        self.span_ids = set()

    def check(self, condition, problem):
        if not condition:
            self.problems.append(problem)

    def set(self, path, val):
        """Records a field that several records may repeat, with one value."""
        val = str(val)
        self.check(self.fields.setdefault(path, val) == val,
                   f"{path} is {val}, and elsewhere {self.fields[path]}")

    def set_attributes(self, path, attrs):
        """Records the attributes of a record; every record of a path has the same keys."""
        found = attributes(attrs)
        self.faults[DUPLICATE_KEYS] += len(attrs) - len(found)
        self.check(self.keys.setdefault(path, found.keys()) == found.keys(),
                   f"{path} has {sorted(found)}, and elsewhere {sorted(self.keys[path])}")
        for key, val in found.items():
            self.set(f"{path}/{key}", val)

    def check_ids(self, path, span):
        """Every span has ids of its own, and a parent id only if that is one."""
        trace_id, span_id, parent_id = (span.get(key, "")
                                        for key in ("traceId", "spanId", "parentSpanId"))
        self.check(is_id(trace_id, 32) and is_id(span_id, 16)
                   and (not parent_id or is_id(parent_id, 16)),
                   f"{path}: bad ids: trace {trace_id!r}, span {span_id!r}, parent {parent_id!r}")
        self.check(span_id not in self.span_ids, f"{path}: two spans have the id {span_id}")
        self.span_ids.add(span_id)

    def scopes(self, signal):
        """Yields (resource attributes, scope entry) for every scope received."""
        resource_key, scope_key = {"traces": ("resourceSpans", "scopeSpans"),
                                   "metrics": ("resourceMetrics", "scopeMetrics")}[signal]
        file = self.directory / f"{signal}.jsonl"
        lines = file.read_text().splitlines() if file.exists() else []
        self.check(lines, f"no {signal} arrived")
        for line in lines:
            for entry in json.loads(line).get(resource_key, []):
                for scope_entry in entry[scope_key]:
                    yield entry, scope_entry

    def set_origin(self, path, entry, scope_entry):
        """Records the resource and scope of a record."""
        scope = scope_entry.get("scope", {})
        self.set_attributes(f"{path}/resource", entry["resource"].get("attributes", []))
        self.set(f"{path}/resource schema_url", entry.get("schemaUrl", ""))
        self.set(f"{path}/scope name", scope.get("name", ""))
        self.set(f"{path}/scope version", scope.get("version", ""))
        self.set_attributes(f"{path}/scope attributes", scope.get("attributes", []))
        self.set(f"{path}/scope schema_url", scope_entry.get("schemaUrl", ""))

    def set_span(self, path, span, parent):
        """Records everything but ids and times, which it checks instead."""
        self.check_ids(path, span)
        flags = span.get("flags", 0)
        self.set(f"{path}/name", span.get("name", ""))
        self.set(f"{path}/parent", parent)
        self.set(f"{path}/sampled flag", flags & 0x01)
        self.set(f"{path}/random flag", flags & 0x02)
        self.set(f"{path}/remote-parent flags", hex(flags & 0x300))
        self.check(flags & ~0x303 == 0, f"{path} has unknown flag bits {flags:#x}")
        for key in ("kind", "traceState", "droppedAttributesCount", "droppedEventsCount",
                    "droppedLinksCount"):
            self.set(f"{path}/{key}", span.get(key, ""))
        self.set(f"{path}/links", json.dumps(span.get("links", [])))
        self.set(f"{path}/status", json.dumps(span.get("status", {}), sort_keys=True))
        self.set_attributes(f"{path}/attributes", span.get("attributes", []))
        self.set(f"{path}/events", len(span.get("events", [])))
        times = [int(span["startTimeUnixNano"])]
        for index, event in enumerate(span.get("events", [])):
            self.set(f"{path}/event {index}", event["name"])
            self.set_attributes(f"{path}/event {index} attributes", event.get("attributes", []))
            times.append(int(event["timeUnixNano"]))
        times.append(int(span["endTimeUnixNano"]))
        self.check(times == sorted(times) and times[0] > 0, f"{path}: times out of order {times}")


def value(any_value):
    (kind, inner), = any_value.items() or [("empty", None)]
    return f"{kind}:{json.dumps(inner) if isinstance(inner, dict) else inner}"


def attributes(attrs):
    """Key -> value. A key that was sent twice has both values, in their order."""
    found = {}
    for attr in attrs:
        val = value(attr["value"])
        found[attr["key"]] = f"{found[attr['key']]}, {val}" if attr["key"] in found else val
    return found


def compare(load, known):
    """Runs `load(directory)` on the two directories named on the command line,
    prints every difference, and returns the exit status: 1 if a capture has
    problems or a field differs in a way that is not in `known`."""
    if len(sys.argv) != 3:
        sys.exit(f"usage: {sys.argv[0]} <original-dir> <shim-dir>")
    try:
        original, shim = (load(pathlib.Path(arg)) for arg in sys.argv[1:3])
    except OSError as error:
        sys.exit(f"BAD CAPTURE: {error}")
    for capture in (original, shim):
        capture.check(capture.fields, "nothing to compare")
        for problem in capture.problems:
            print(f"BAD CAPTURE {capture.directory}: {problem}")
    same = expected = unexpected = 0
    reasons = +shim.faults
    for path in sorted(original.fields.keys() | shim.fields.keys()):
        before, after = (c.fields.get(path, ABSENT) for c in (original, shim))
        if before == after:
            same += 1
            continue
        reason = next((r for p, b, a, r in known if re.fullmatch(p, path)
                       and re.fullmatch(b, before) and re.fullmatch(a, after)), None)
        if reason:
            expected += 1
            reasons[reason] += 1
        else:
            unexpected += 1
        print(f"{'known     ' if reason else 'UNEXPECTED'} {path}\n"
              f"             original: {before}\n             shim:     {after}")
    problems = len(original.problems) + len(shim.problems)
    print(f"{same} fields equal, {expected} known differences, {unexpected} unexpected, "
          f"{problems} problems in the captures")
    print("What the known differences are, and other known faults that showed up:")
    for reason, count in sorted(reasons.items()):
        print(f"  {count:4} {reason}")
    return 1 if unexpected or problems else 0
