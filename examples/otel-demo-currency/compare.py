#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Compare the OTLP that capture.sh recorded from two builds of the service.

    compare.py <original-dir> <shim-dir>

First checks that each capture is complete and consistent on its own: the
expected number of spans, conversions and logs, times in order, and logs that
belong to the span they name. Then compares every field. Ids and times that
differ on every run are replaced by what they refer to.

Exits 1 if either capture fails its checks, or if a field differs in a way that
KNOWN does not list.
"""

import json
import pathlib
import re
import sys

# What capture.sh sends: one GetSupportedCurrencies and six Convert calls. The
# service logs each, and its own start and stop.
SPANS = 7
CONVERSIONS = 6
LOGS = SPANS + 2
TRACE_STATE = "vendor=a-value-long-enough-to-survive-the-services-carrier"
FIXED_TRACES = {digit * 32 for digit in "12345"}

ABSENT = "(absent)"

# Accepted differences: path, original value, shim value. README.md explains each.
KNOWN = [
    (r"(traces|metrics|logs)/resource/telemetry\.sdk\.(name|language|version)",
     r"stringValue:.+", re.escape(ABSENT)),
    (r"logs/scope version", r"\d+\.\d+\.\d+", r"\d+\.\d+\.\d+"),
    (r"(traces|logs)/.*/random flag", r"2", r"0"),
    (r"traces/.*/remote-parent flags", r"0x0", r"0x[13]00"),
]

DELTA = 1


class Capture:
    def __init__(self, directory):
        self.directory = directory
        self.fields = {}
        self.problems = []
        self.spans = {}  # span id -> (path, trace id)

        self.load_traces()
        self.load_metrics()
        self.load_logs()

    def check(self, condition, problem):
        if not condition:
            self.problems.append(problem)

    def set(self, path, val):
        """Record a field that several requests or records may repeat."""
        self.check(self.fields.setdefault(path, val) == val, f"{path} is not always {val}")

    def requests(self, signal, resource_key, scope_key):
        """Yields each scope's entry, after recording its resource and scope."""
        file = self.directory / f"{signal}.jsonl"
        entries = [entry for line in file.read_text().splitlines()
                   for entry in json.loads(line).get(resource_key, [])]
        self.check(entries, f"no {signal}")
        for entry in entries:
            resource = attributes(entry["resource"].get("attributes", []))
            for key, val in resource.items():
                self.set(f"{signal}/resource/{key}", val)
            self.set(f"{signal}/resource schema_url", entry.get("schemaUrl", ""))
            for scope_entry in entry[scope_key]:
                scope = scope_entry.get("scope", {})
                self.set(f"{signal}/scope name", scope.get("name", ""))
                self.set(f"{signal}/scope version", scope.get("version", ""))
                self.set(f"{signal}/scope attributes",
                         json.dumps(attributes(scope.get("attributes", [])), sort_keys=True))
                self.set(f"{signal}/scope schema_url", scope_entry.get("schemaUrl", ""))
                yield scope_entry

    def add_attributes(self, path, attrs):
        for key, val in attributes(attrs).items():
            self.fields[f"{path}/{key}"] = val

    def add_flags(self, path, record):
        """Split OTLP flags into the W3C bits and OTLP's own remote-parent bits."""
        bits = record.get("flags", 0)
        self.fields[f"{path}/sampled flag"] = str(bits & 0x01)
        self.fields[f"{path}/random flag"] = str(bits & 0x02)
        self.fields[f"{path}/remote-parent flags"] = hex(bits & 0x300)
        self.check(bits & ~0x303 == 0, f"{path} has unknown flag bits {bits:#x}")

    def load_traces(self):
        for scope_entry in self.requests("traces", "resourceSpans", "scopeSpans"):
            for span in scope_entry["spans"]:
                self.add_span(span)
        self.check(len(self.spans) == SPANS, f"{len(self.spans)} spans, not {SPANS}")
        with_state = [val for path, val in self.fields.items() if path.endswith("/traceState")]
        self.check(sorted(with_state) == sorted([TRACE_STATE] + [""] * (SPANS - 1)),
                   f"tracestate is {with_state}")

    def add_span(self, span):
        path = "/".join(["traces", span["name"], *conversion(span["attributes"])])
        self.check(f"{path}/kind" not in self.fields, f"two spans for {path}")
        self.spans[span["spanId"]] = (path, span["traceId"])
        self.fields[f"{path}/trace_id"] = trace_name(span["traceId"])
        self.fields[f"{path}/parent"] = span.get("parentSpanId", "")
        self.add_flags(path, span)
        for key in ("kind", "traceState", "links", "droppedAttributesCount",
                    "droppedEventsCount", "droppedLinksCount"):
            self.fields[f"{path}/{key}"] = str(span.get(key, ""))
        self.fields[f"{path}/status"] = json.dumps(span.get("status", {}), sort_keys=True)
        self.add_attributes(f"{path}/attributes", span["attributes"])
        times = [int(span["startTimeUnixNano"])]
        for index, event in enumerate(span.get("events", [])):
            self.fields[f"{path}/event {index}"] = event["name"]
            self.add_attributes(f"{path}/event {index}", event.get("attributes", []))
            times.append(int(event["timeUnixNano"]))
        times.append(int(span["endTimeUnixNano"]))
        self.check(times == sorted(times) and times[0] > 0, f"{path}: times out of order {times}")

    def load_metrics(self):
        series = {}
        for scope_entry in self.requests("metrics", "resourceMetrics", "scopeMetrics"):
            for metric in scope_entry["metrics"]:
                self.add_metric(metric, series)
        total = 0
        for path, exports in series.items():
            # Delta exports add up; of cumulative ones the latest is the total.
            exports.sort()
            is_delta = self.fields[f"{path[0]}/aggregationTemporality"] == str(DELTA)
            val = sum(v for _, v in exports) if is_delta else exports[-1][1]
            self.fields[f"{path[0]}/{path[1]}"] = str(val)
            total += val
        self.check(total == CONVERSIONS, f"the counter adds up to {total}, not {CONVERSIONS}")

    def add_metric(self, metric, series):
        path = f"metrics/{metric['name']}"
        (kind, data), = [(k, v) for k, v in metric.items() if isinstance(v, dict)]
        self.set(f"{path}/kind", kind)
        self.set(f"{path}/unit", metric.get("unit", ""))
        self.set(f"{path}/description", metric.get("description", ""))
        for key in ("aggregationTemporality", "isMonotonic"):
            self.set(f"{path}/{key}", str(data.get(key, "")))
        for point in data["dataPoints"]:
            attrs = json.dumps(attributes(point.get("attributes", [])), sort_keys=True)
            start, time = int(point.get("startTimeUnixNano", 0)), int(point["timeUnixNano"])
            self.check(0 < start < time, f"{path}/{attrs}: times out of order {start} {time}")
            self.set(f"{path}/{attrs} exemplars", str(len(point.get("exemplars", []))))
            series.setdefault((path, attrs), []).append((time, int(point["asInt"])))

    def load_logs(self):
        count = 0
        for scope_entry in self.requests("logs", "resourceLogs", "scopeLogs"):
            for record in scope_entry["logRecords"]:
                self.add_log(record)
                count += 1
        self.check(count == LOGS, f"{count} logs, not {LOGS}")

    def add_log(self, record):
        path = "/".join(["logs", record.get("eventName", "no event name"),
                         *conversion(record.get("attributes", []))])
        self.check(f"{path}/body" not in self.fields, f"two records for {path}")
        self.fields[f"{path}/body"] = value(record["body"])
        self.fields[f"{path}/severity number"] = str(record.get("severityNumber", ""))
        self.fields[f"{path}/severity text"] = record.get("severityText", "")
        span_id, trace_id = record.get("spanId", ""), record.get("traceId", "")
        span_path, span_trace_id = self.spans.get(span_id, ("none", ""))
        self.fields[f"{path}/span"] = span_path
        self.check(trace_id == span_trace_id and (not span_id or span_id in self.spans),
                   f"{path}: trace {trace_id!r} and span {span_id!r} match no exported span")
        self.add_flags(path, record)
        # Not compared, but both must be there: the time and when it was observed.
        time, observed = (int(record.get(key, 0))
                          for key in ("timeUnixNano", "observedTimeUnixNano"))
        self.check(time > 0 and observed > 0, f"{path}: missing a time")
        self.add_attributes(f"{path}/attributes", record.get("attributes", []))


def value(any_value):
    (kind, inner), = any_value.items() or [("empty", None)]
    return f"{kind}:{inner}"


def attributes(attrs):
    found = {attr["key"]: value(attr["value"]) for attr in attrs}
    if len(found) != len(attrs):
        raise ValueError(f"duplicate attribute in {attrs}")
    return found


def conversion(attrs):
    """["USD->EUR"] for a conversion, [] for anything else."""
    found = {a["key"]: a["value"].get("stringValue") for a in attrs}
    if "demo.exchange.to" not in found:
        return []
    return [f"{found.get('demo.exchange.from')}->{found['demo.exchange.to']}"]


def trace_name(trace_id):
    return trace_id[:4] + "..." if trace_id in FIXED_TRACES else "generated"


def is_known(path, before, after):
    return any(re.fullmatch(known_path, path) and re.fullmatch(known_before, before)
               and re.fullmatch(known_after, after)
               for known_path, known_before, known_after in KNOWN)


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: compare.py <original-dir> <shim-dir>")
    original, shim = (Capture(pathlib.Path(arg)) for arg in sys.argv[1:3])
    for capture in (original, shim):
        for problem in capture.problems:
            print(f"BAD CAPTURE {capture.directory}: {problem}")
    same = known = unexpected = 0
    for path in sorted(original.fields.keys() | shim.fields.keys()):
        before = original.fields.get(path, ABSENT)
        after = shim.fields.get(path, ABSENT)
        if before == after:
            same += 1
            continue
        expected = is_known(path, before, after)
        known += expected
        unexpected += not expected
        print(f"{'known     ' if expected else 'UNEXPECTED'} {path}\n"
              f"             original: {before}\n             shim:     {after}")
    problems = len(original.problems) + len(shim.problems)
    print(f"{same} fields equal, {known} known differences, {unexpected} unexpected, "
          f"{problems} problems in the captures")
    return 1 if unexpected or problems else 0


if __name__ == "__main__":
    sys.exit(main())
