#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Compare what the demo's backends hold for the currency service.

    compare_demo.py <original-dir> <shim-dir>

Reads what run-in-demo.sh saved. The two runs are separate orders, so this
compares the distinct shapes of spans, series and logs, not how many there are.
Exits 1 on a difference other than telemetry.sdk.*, the log scope's version, and
host.name and os.description, which contain the container's id.
"""

import json
import pathlib
import re
import sys

IGNORED = re.compile(r"telemetry\.sdk\..*|host\.name|os\.description")


def attributes(attrs):
    return {a["key"]: next(iter(a["value"].values()), None) for a in attrs
            if not IGNORED.fullmatch(a["key"])}


def jaeger(path):
    """Returns the currency spans' shapes, and span id -> (trace id, shape)."""
    spans = {}
    for entry in json.loads(path.read_text())["result"]["resourceSpans"]:
        resource = attributes(entry["resource"]["attributes"])
        for scope_entry in entry["scopeSpans"]:
            for span in scope_entry["spans"]:
                spans[span["spanId"]] = (resource, scope_entry["scope"], span)
    shapes, ids = set(), {}
    for resource, scope, span in spans.values():
        if resource["service.name"] != "currency":
            continue
        parent = spans.get(span.get("parentSpanId"))
        assert parent is None or parent[2]["traceId"] == span["traceId"]
        shapes.add(json.dumps({
            "resource": resource, "scope": scope, "name": span["name"], "kind": span["kind"],
            "attributes": attributes(span["attributes"]), "status": span.get("status"),
            "events": [event["name"] for event in span["events"]],
            "parent": f"{parent[0]['service.name']}: {parent[2]['name']}" if parent else "missing",
        }, sort_keys=True))
        ids[span["spanId"]] = (span["traceId"], span["name"])
    return shapes, ids


def prometheus(path):
    result = json.loads(path.read_text())["data"]["result"]
    shapes = {json.dumps({k: v for k, v in series["metric"].items() if k != "host_name"},
                         sort_keys=True) for series in result}
    return shapes, sum(int(series["value"][1]) for series in result)


def opensearch(path, spans):
    shapes = set()
    for hit in json.loads(path.read_text())["hits"]["hits"]:
        log = hit["_source"]
        span = spans.get(log.get("spanId"))
        assert span is None or span[0] == log["traceId"]
        shapes.add(json.dumps({
            "resource": {k: v for k, v in log["resource"].items() if not IGNORED.fullmatch(k)},
            "attributes": log["attributes"], "body": log["body"], "event": log.get("eventName"),
            "severity": log.get("severity"), "scope": log["instrumentationScope"]["name"],
            "has trace id": "traceId" in log, "span in Jaeger": span[1] if span else None,
            "has times": "@timestamp" in log and "observedTimestamp" in log,
        }, sort_keys=True))
    return shapes


def load(directory):
    spans, ids = jaeger(directory / "jaeger.json")
    series, conversions = prometheus(directory / "prometheus.json")
    converts = sum(name.endswith("/Convert") for _, name in ids.values())
    print(f"{directory}: {len(ids)} spans, {converts} of them Convert; "
          f"the counter's series add up to {conversions}")
    return {"Jaeger spans": spans, "Prometheus series": series,
            "OpenSearch logs": opensearch(directory / "opensearch.json", ids)}


def main():
    original, shim = (load(pathlib.Path(arg)) for arg in sys.argv[1:3])
    failed = False
    for backend, before in original.items():
        after = shim[backend]
        print(f"{backend}: {len(before & after)} shapes in both")
        for label, only in (("original", before - after), ("shim", after - before)):
            for shape in sorted(only):
                failed = True
                print(f"  only in {label}: {shape}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
