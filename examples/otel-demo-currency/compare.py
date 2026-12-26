#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Compare the OTLP that capture.sh recorded from two builds of the service.

    compare.py <original-dir> <shim-dir>

Ids and times that differ on every run are replaced by what they refer to; every
other field is compared. Exits 1 if a field differs that KNOWN does not list.
"""

import json
import pathlib
import re
import sys

# Differences that are expected, by path pattern. README.md explains each one.
KNOWN = [
    r"^(traces|metrics|logs)/resource/telemetry\.sdk\.(name|language|version)$",
    r"^logs/scope$",
    r"^(traces|logs)/.*/random flag$",
    r"^traces/.*/remote-parent flags$",
]

FIXED_TRACES = {digit * 32 for digit in "12345"}


def requests(directory, signal, resource_key):
    for line in (directory / f"{signal}.jsonl").read_text().splitlines():
        yield from json.loads(line).get(resource_key, [])


def value(any_value):
    (kind, inner), = any_value.items() or [("empty", None)]
    return f"{kind}:{inner}"


def attributes(prefix, attrs, out):
    for attr in attrs:
        key = f"{prefix}/{attr['key']}"
        assert key not in out, f"duplicate attribute {key}"
        out[key] = value(attr["value"])


def conversion(attrs):
    """["USD->EUR"] for a conversion, [] for anything else."""
    found = {a["key"]: a["value"].get("stringValue") for a in attrs}
    if "demo.exchange.to" not in found:
        return []
    return [f"{found.get('demo.exchange.from')}->{found['demo.exchange.to']}"]


def common(signal, resource_entry, scope_entry, out):
    resource = {}
    attributes(f"{signal}/resource", resource_entry["resource"].get("attributes", []), resource)
    for key, val in resource.items():
        assert out.setdefault(key, val) == val, f"{key} changed between requests"
    out[f"{signal}/resource schema_url"] = resource_entry.get("schemaUrl", "")
    scope = scope_entry.get("scope", {})
    out[f"{signal}/scope"] = json.dumps(scope, sort_keys=True)
    out[f"{signal}/scope schema_url"] = scope_entry.get("schemaUrl", "")


def flags(prefix, record, out):
    """Split OTLP flags into the W3C bits and OTLP's own remote-parent bits."""
    bits = record.get("flags", 0)
    out[f"{prefix}/sampled flag"] = str(bits & 0x01)
    out[f"{prefix}/random flag"] = str(bits & 0x02)
    out[f"{prefix}/remote-parent flags"] = hex(bits & 0x300)
    assert bits & ~0x303 == 0, f"unknown flag bits {bits:#x}"


def trace_name(trace_id):
    return trace_id[:4] + "..." if trace_id in FIXED_TRACES else "generated"


def load_traces(directory, out):
    """Returns span id -> the span's path, for the logs to refer to."""
    spans = []
    for resource_entry in requests(directory, "traces", "resourceSpans"):
        for scope_entry in resource_entry["scopeSpans"]:
            common("traces", resource_entry, scope_entry, out)
            spans += scope_entry["spans"]
    paths = {}
    for span in spans:
        path = "/".join(["traces", span["name"], *conversion(span["attributes"])])
        assert path not in paths.values(), f"two spans for {path}"
        paths[span["spanId"]] = path
        out[f"{path}/trace_id"] = trace_name(span["traceId"])
        out[f"{path}/parent"] = span.get("parentSpanId", "")
        flags(path, span, out)
        for key in ("kind", "traceState", "links", "droppedAttributesCount",
                    "droppedEventsCount", "droppedLinksCount"):
            out[f"{path}/{key}"] = str(span.get(key, ""))
        out[f"{path}/status"] = json.dumps(span.get("status", {}), sort_keys=True)
        attributes(f"{path}/attributes", span["attributes"], out)
        times = [int(span["startTimeUnixNano"])]
        for index, event in enumerate(span.get("events", [])):
            out[f"{path}/event {index}"] = event["name"]
            attributes(f"{path}/event {index}", event.get("attributes", []), out)
            times.append(int(event["timeUnixNano"]))
        times.append(int(span["endTimeUnixNano"]))
        out[f"{path}/times in order"] = str(times == sorted(times) and times[0] > 0)
    out["traces/span count"] = str(len(spans))
    return paths


def load_metrics(directory, out):
    # Cumulative series are exported repeatedly; the last export wins.
    for resource_entry in requests(directory, "metrics", "resourceMetrics"):
        for scope_entry in resource_entry["scopeMetrics"]:
            common("metrics", resource_entry, scope_entry, out)
            for metric in scope_entry["metrics"]:
                path = f"metrics/{metric['name']}"
                (kind, data), = [(k, v) for k, v in metric.items() if isinstance(v, dict)]
                out[f"{path}/kind"] = kind
                out[f"{path}/unit"] = metric.get("unit", "")
                out[f"{path}/description"] = metric.get("description", "")
                for key in ("aggregationTemporality", "isMonotonic"):
                    out[f"{path}/{key}"] = str(data.get(key, ""))
                for point in data["dataPoints"]:
                    attrs = {}
                    attributes("", point.get("attributes", []), attrs)
                    series = f"{path}/{json.dumps(attrs, sort_keys=True)}"
                    out[series] = str(point.get("asInt", point.get("asDouble")))
                    out[f"{series} exemplars"] = str(len(point.get("exemplars", [])))
                    start = int(point.get("startTimeUnixNano", 0))
                    out[f"{series} times in order"] = str(0 < start < int(point["timeUnixNano"]))


def load_logs(directory, spans, out):
    count = 0
    for resource_entry in requests(directory, "logs", "resourceLogs"):
        for scope_entry in resource_entry["scopeLogs"]:
            common("logs", resource_entry, scope_entry, out)
            for record in scope_entry["logRecords"]:
                count += 1
                path = "/".join(["logs", record.get("eventName", "no event name"),
                                 *conversion(record.get("attributes", []))])
                assert f"{path}/body" not in out, f"two records for {path}"
                out[f"{path}/body"] = value(record["body"])
                out[f"{path}/severity"] = (f"{record.get('severityNumber', '')} "
                                           f"{record.get('severityText', '')}")
                span_id = record.get("spanId", "")
                out[f"{path}/span"] = spans.get(span_id, "unexported span") if span_id else "none"
                out[f"{path}/trace_id"] = (trace_name(record["traceId"])
                                           if record.get("traceId") else "none")
                flags(path, record, out)
                out[f"{path}/has times"] = str("timeUnixNano" in record
                                               and "observedTimeUnixNano" in record)
                attributes(f"{path}/attributes", record.get("attributes", []), out)
    out["logs/record count"] = str(count)


def load(directory):
    out = {}
    spans = load_traces(directory, out)
    load_metrics(directory, out)
    load_logs(directory, spans, out)
    return out


def main():
    original, shim = (load(pathlib.Path(arg)) for arg in sys.argv[1:3])
    same = unexpected = known = 0
    for path in sorted(original.keys() | shim.keys()):
        before, after = original.get(path, "(absent)"), shim.get(path, "(absent)")
        if before == after:
            same += 1
            continue
        expected = any(re.search(pattern, path) for pattern in KNOWN)
        known += expected
        unexpected += not expected
        print(f"{'known     ' if expected else 'UNEXPECTED'} {path}\n"
              f"             original: {before}\n             shim:     {after}")
    print(f"{same} fields equal, {known} known differences, {unexpected} unexpected")
    return 1 if unexpected else 0


if __name__ == "__main__":
    sys.exit(main())
