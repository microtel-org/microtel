#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Compare the OTLP that capture.sh recorded from two builds of hermes.

    compare.py <original-dir> <shim-dir>

hermes sends requests at a rate, so two runs differ in how many. What is compared
is each kind of span and each metric series; how many there are is checked within
each run, against hermes's own statistics and the mock server's spans.
"""

import collections
import json
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
import otlp  # noqa: E402

SCENARIOS = {"ok": {"post1", "get1", "wrong_path"}, "error": {"get1", "error1"},
             "timeout": {"timeout1"}}
OWN_SPANS = {"script", "sleep"}
SENT, OK, ERRORS, TIMEOUTS = COUNTERS = ("hermes_requests_sent", "hermes_responses_rcv_ok",
                                         "hermes_responses_rcv_err", "hermes_timeouts")
RESPONSE_TIME = "hermes_response_time_ok_ms"
# What each run is there to cause.
CAUSED = {"ok": {OK}, "error": {OK, ERRORS}, "timeout": {TIMEOUTS}}


def statistics(directory, scenario):
    """hermes's own totals: the numbers after ">>>Total<<<" in what it prints."""
    text = (directory / f"hermes-{scenario}.txt").read_text()
    row = text.split(">>>Total<<<")[1].split()
    return dict(zip(COUNTERS, map(int, row[6:10])))


def load(directory):
    capture = otlp.Capture(directory)
    requests = load_traces(capture)
    load_metrics(capture, requests)
    return capture


def load_traces(capture):
    spans, server_spans = {}, []
    for entry, scope_entry in capture.scopes("traces"):
        resource = otlp.attributes(entry["resource"]["attributes"])
        if resource["service.name"] == "stringValue:ServerMock":
            server_spans += scope_entry["spans"]
            for span in scope_entry["spans"]:
                capture.check_ids("the server's span", span)
            continue
        scenario = resource["scenario"].removeprefix("stringValue:")
        for span in scope_entry["spans"]:
            spans[span["spanId"]] = (scenario, span)
            capture.set_origin(f"traces/{scenario}", entry, scope_entry)

    requests = collections.Counter()
    for scenario, span in spans.values():
        name = span["name"]
        requests[scenario] += name not in OWN_SPANS
        parent = ""
        if name != "script":
            _, parent_span = spans.get(span.get("parentSpanId"), (None, {}))
            parent = parent_span.get("name", "not exported")
            capture.check(parent_span.get("traceId") == span["traceId"],
                          f"{scenario}/{name}: its parent {parent} is in another trace")
        capture.set_span(f"traces/{scenario}/{name}", span, parent)
    for scenario, names in SCENARIOS.items():
        found = {span["name"] for s, span in spans.values() if s == scenario}
        capture.check(names <= found, f"{scenario}: only spans named {sorted(found)}")

    # Every request that reached the mock server carried the ids of a hermes span.
    # hermes exits without waiting for answers that are already too late, and loses
    # the spans of those requests in both builds.
    served = collections.Counter()
    for server_span in server_spans:
        scenario, span = spans.get(server_span.get("parentSpanId"), ("not exported", None))
        served[scenario] += 1
        capture.check(server_span.get("parentSpanId") and
                      (span is None or span["traceId"] == server_span["traceId"]),
                      f"{scenario}: the server got no parent, or one in another trace")
    for scenario in SCENARIOS:
        capture.check(served[scenario] == requests[scenario] > 0,
                      f"{scenario}: {requests[scenario]} request spans, but the server saw "
                      f"{served[scenario]} of them")
    capture.check(len(server_spans) == sum(statistics(capture.directory, scenario)[SENT]
                                           for scenario in SCENARIOS),
                  f"the server saw {len(server_spans)} requests, not all that hermes sent")
    print(f"{capture.directory}: request spans {dict(requests)}, their server spans {dict(served)}")
    return requests


def load_metrics(capture, requests):
    latest, recorded, empty = {}, set(), set()
    for entry, scope_entry in capture.scopes("metrics"):
        scenario = otlp.attributes(entry["resource"]["attributes"])["scenario"]
        scenario = scenario.removeprefix("stringValue:")
        capture.set_origin(f"metrics/{scenario}", entry, scope_entry)
        for metric in scope_entry["metrics"]:
            (kind, data), = [(k, v) for k, v in metric.items() if isinstance(v, dict)]
            path = f"metrics/{scenario}/{metric['name']}"
            if not data.get("dataPoints"):
                capture.check(path not in recorded, f"{path}: its data points disappeared")
                empty.add(path)
                continue
            recorded.add(path)
            capture.set(f"{path}/kind", kind)
            for key in ("unit", "description"):
                capture.set(f"{path}/{key}", metric.get(key, ""))
            for key in ("aggregationTemporality", "isMonotonic"):
                capture.set(f"{path}/{key}", data.get(key, ""))
            for point in data["dataPoints"]:
                add_point(capture, latest, (scenario, metric["name"], path), point)

    for path in empty - recorded:
        capture.set(path, "sent without data points")
    totals = collections.Counter()
    for (scenario, name, _), (_, count) in latest.items():
        totals[scenario, name] += count
    for scenario in SCENARIOS:
        own = statistics(capture.directory, scenario)
        for name in CAUSED[scenario]:
            capture.check(own[name] > 0, f"{scenario}: hermes counted no {name}")
        exported = {name: totals[scenario, name] for name in COUNTERS}
        capture.check(exported == own, f"{scenario}: exported {exported}, but hermes printed {own}")
        capture.check(totals[scenario, RESPONSE_TIME] == own[OK],
                      f"{scenario}: {totals[scenario, RESPONSE_TIME]} response times, not {own[OK]}")
        print(f"  {scenario}: {own}, the same in the metrics: {exported == own}")
        if scenario != "timeout":
            capture.check(requests[scenario] == own[SENT],
                          f"{scenario}: {requests[scenario]} request spans, not {own[SENT]}")


def add_point(capture, latest, metric, point):
    scenario, name, path = metric
    attrs = json.dumps(otlp.attributes(point.get("attributes", [])), sort_keys=True)
    start, time = int(point.get("startTimeUnixNano", 0)), int(point["timeUnixNano"])
    capture.check(0 < start < time, f"{path}/{attrs}: times out of order {start} {time}")
    capture.set(f"{path}/{attrs} exemplars", len(point.get("exemplars", [])))
    capture.set(f"{path}/{attrs} flags", point.get("flags", 0))
    if "asInt" in point:
        count = int(point["asInt"])
    else:
        count = int(point["count"])
        capture.set(f"{path}/{attrs} bounds", point["explicitBounds"])
        capture.check(sum(map(int, point["bucketCounts"])) == count,
                      f"{path}/{attrs}: the buckets do not add up to {count}")
        capture.check(point["min"] <= point["sum"] / count <= point["max"],
                      f"{path}/{attrs}: the mean is outside min and max")
    key = (scenario, name, attrs)
    latest[key] = max(latest.get(key, (0, 0)), (time, count))


# Instruments that record nothing, which microtel sends all the same.
UNUSED = {"ok": [ERRORS, TIMEOUTS], "error": [TIMEOUTS], "timeout": [OK, ERRORS, RESPONSE_TIME]}
KNOWN = [*otlp.known_everywhere("1.23.0"), otlp.LOCAL_PARENT,
         *((f"metrics/{scenario}/{name}", re.escape(otlp.ABSENT), "sent without data points",
           otlp.fault(646, "an instrument that recorded nothing is sent without data points"))
           for scenario, names in UNUSED.items() for name in names)]

if __name__ == "__main__":
    sys.exit(otlp.compare(load, KNOWN))
