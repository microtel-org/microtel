#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Compare what capture.sh recorded from two builds of Traffic Server: the spans of
its otel_tracer plugin, and the B3 headers it passed to the server behind it.

    compare.py <original-dir> <shim-dir>
"""

import json
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
import otlp  # noqa: E402

FIXED = ["no-headers", "multi-sampled", "multi-unsampled", "multi-undecided", "multi-debug",
         "multi-short-id", "multi-malformed", "single-sampled", "single-unsampled",
         "single-malformed", "status/503/server-error", "status/404/not-found", "query",
         "no-user-agent"]
# Requests whose parent is not sampled, or does not say.
NOT_SAMPLED = {"multi-unsampled", "multi-undecided", "single-unsampled"}
RATIO_REQUESTS = 400
# Half of 400, give or take five standard deviations.
RATIO_RANGE = range(150, 251)
# Ids that capture.sh sends, zero-filled or not.
SENT_ID = re.compile(r"0*([1-8])\1{15,31}")


def an_id(hex_id):
    return hex_id if SENT_ID.fullmatch(hex_id) else "generated" if hex_id else "none"


def load(directory):
    capture = otlp.Capture(directory)
    spans = {}  # (scenario, path) -> span
    for entry, scope_entry in capture.scopes("traces"):
        service = otlp.attributes(entry["resource"]["attributes"])["service.name"]
        scenario = service.removeprefix("stringValue:ats-")
        for span in scope_entry["spans"]:
            path = span["name"].removeprefix("/")
            if path == "ready":
                continue
            capture.check((scenario, path) not in spans, f"two spans for {scenario}/{path}")
            spans[scenario, path] = span
            where = f"traces/{scenario}/{path}" if scenario != "ratio" else "traces/ratio"
            if path not in NOT_SAMPLED:
                capture.set_origin(where, entry, scope_entry)
            if scenario == "ratio":
                continue
            if path in NOT_SAMPLED:
                capture.set(where, f"trace {an_id(span['traceId'])}, "
                                   f"parent {an_id(span.get('parentSpanId', ''))}")
                continue
            capture.set_span(where, span, an_id(span.get("parentSpanId", "")))
            capture.set(f"{where}/trace id", an_id(span["traceId"]))

    requests = load_requests(capture)
    for path in FIXED:
        check_headers(capture, path, requests.get(path, {}), spans.get(("fixed", path)))
    check_ratio(capture, requests, {path: span for (s, path), span in spans.items() if s == "ratio"})

    # Did the span of a request just before the stop arrive?
    capture.check("last-request" in requests, "the last request did not arrive")
    capture.set("exit/span of the last request", ("exit", "last-request") in spans)
    codes = (directory / "exit-codes.txt").read_text().split()
    capture.check(codes[::2] == ["fixed", "ratio", "exit"], f"exit codes are {codes}")
    for scenario, code in zip(codes[::2], codes[1::2]):
        capture.set(f"exit/{scenario} status", code)
    return capture


def load_requests(capture):
    """Path -> the B3 headers the server behind Traffic Server got."""
    requests = {}
    for line in (capture.directory / "requests.jsonl").read_text().splitlines():
        request = json.loads(line)
        path = request["path"].removeprefix("/").partition("?")[0]
        headers = [(name.lower(), val) for name, val in request["headers"]
                   if "b3" in name.lower()]
        capture.check(len(dict(headers)) == len(headers), f"{path}: repeated headers {headers}")
        requests[path] = dict(headers)
    return requests


def check_headers(capture, path, headers, span):
    """Compares the headers, and checks them against the span they should name."""
    where = f"headers/{path}"
    capture.set(f"{where}/names", " ".join(sorted(headers)))
    capture.set(f"{where}/trace id", an_id(headers.get("x-b3-traceid", "")))
    capture.set(f"{where}/span id", an_id(headers.get("x-b3-spanid", "")))
    capture.set(f"{where}/sampled", headers.get("x-b3-sampled"))
    capture.set(f"{where}/b3", headers.get("b3"))
    capture.set(f"{where}/has a span", span is not None)
    if span is not None:
        capture.check((headers.get("x-b3-traceid"), headers.get("x-b3-spanid"),
                       headers.get("x-b3-sampled")) == (span["traceId"], span["spanId"], "1"),
                      f"{path}: the headers {headers} do not name its span")


def check_ratio(capture, requests, spans):
    requests = {path: headers for path, headers in requests.items() if path.startswith("ratio/")}
    capture.check(len(requests) == RATIO_REQUESTS, f"{len(requests)} ratio requests")
    capture.check(len(spans) in RATIO_RANGE,
                  f"{len(spans)} of {RATIO_REQUESTS} traces sampled, at a ratio of 0.5")
    for path, headers in requests.items():
        span = spans.get(path)
        if span is None:
            capture.check(headers.get("x-b3-sampled") in ("0", None),
                          f"{path}: headers {headers}, but no span")
        else:
            capture.check((headers.get("x-b3-spanid"), headers.get("x-b3-sampled"))
                          == (span["spanId"], "1"), f"{path}: headers {headers} for another span")
        capture.set(f"headers/ratio/{'sampled' if span else 'not sampled'}",
                    " ".join(sorted(headers)))
    print(f"{capture.directory}: {len(spans)} of {len(requests)} traces sampled at a ratio of 0.5")


# Requests whose B3 headers name a parent that is sampled, or being debugged.
REMOTE = "multi-sampled|multi-debug|multi-short-id|single-sampled"
KNOWN = [
    *otlp.known_everywhere("1.19.0"),
    # The plugin gives its tracer the version of the opentelemetry-cpp headers.
    (r"traces/.*/scope version", r"1\.19\.0", r"1\.28\.0"),
    # microtel says whether the parent is remote; the original says nothing.
    (rf"traces/fixed/({REMOTE})/remote-parent flags", "0x0", "0x300"),
    (rf"traces/(fixed/(?!({REMOTE})/).+|exit/last-request)/remote-parent flags", "0x0", "0x100"),
    # microtel's parent-based sampler asks its root sampler when the parent is not
    # sampled, so these requests get a span, and the server is told to sample.
    *((f"traces/fixed/{path}", re.escape(otlp.ABSENT), f"trace {digit * 32}, parent {digit * 16}")
      for path, digit in (("multi-unsampled", "2"), ("multi-undecided", "3"),
                          ("single-unsampled", "8"))),
    (rf"headers/({'|'.join(NOT_SAMPLED)})/sampled", "0", "1"),
    (rf"headers/({'|'.join(NOT_SAMPLED)})/has a span", "False", "True"),
    # A microtel span that is not sampled has no ids, so nothing is passed on.
    (r"headers/ratio/not sampled", "x-b3-sampled x-b3-spanid x-b3-traceid", ""),
]

if __name__ == "__main__":
    sys.exit(otlp.compare(load, KNOWN))
