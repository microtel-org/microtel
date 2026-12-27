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
    """The id if capture.sh sent it. Whether a generated one is valid is checked elsewhere."""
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
            if path in NOT_SAMPLED:
                capture.check_ids(where, span)
                capture.set(where, f"trace {an_id(span['traceId'])}, "
                                   f"parent {an_id(span.get('parentSpanId', ''))}")
                continue
            if scenario == "ratio":  # one path for all of them
                span = json.loads(json.dumps(span).replace(path, "ratio/N"))
            capture.set_origin(where, entry, scope_entry)
            capture.set_span(where, span, an_id(span.get("parentSpanId", "")))
            capture.set(f"{where}/trace id", an_id(span["traceId"]))

    requests = load_requests(capture)
    for path in FIXED:
        check_headers(capture, path, requests.get(path, {}), spans.get(("fixed", path)))
    check_ratio(capture, requests, {path: span for (s, path), span in spans.items() if s == "ratio"})

    expected = {("fixed", path) for path in FIXED if path not in NOT_SAMPLED}
    expected.add(("exit", "last-request"))
    capture.check(expected <= spans.keys(), f"no span for {sorted(expected - spans.keys())}")
    known = {*expected, *(("fixed", path) for path in NOT_SAMPLED)}
    others = {key for key in spans if key[0] != "ratio"} - known
    capture.check(not others, f"spans for {sorted(others)}, which capture.sh did not request")
    missing = {*FIXED, "last-request"} - requests.keys()
    capture.check(not missing, f"the server never got {sorted(missing)}")
    codes = (directory / "exit-codes.txt").read_text().split()
    capture.check(codes == ["fixed", "0", "ratio", "0", "exit", "0"], f"exit codes are {codes}")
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
        capture.check(path == "ready" or path not in requests, f"the server got {path} twice")
        requests[path] = dict(headers)
    return requests


def names_span(headers, span):
    return (headers.get("x-b3-traceid"), headers.get("x-b3-spanid"),
            headers.get("x-b3-sampled")) == (span["traceId"], span["spanId"], "1")


def check_header_ids(capture, path, headers):
    capture.check(otlp.is_id(headers.get("x-b3-traceid", ""), 32)
                  and otlp.is_id(headers.get("x-b3-spanid", ""), 16),
                  f"{path}: no valid ids in the headers {headers}")


def check_headers(capture, path, headers, span):
    """Compares the headers, and checks them against the span they should name."""
    where = f"headers/{path}"
    check_header_ids(capture, path, headers)
    capture.set(f"{where}/names", " ".join(sorted(headers)))
    capture.set(f"{where}/trace id", an_id(headers.get("x-b3-traceid", "")))
    capture.set(f"{where}/span id", an_id(headers.get("x-b3-spanid", "")))
    capture.set(f"{where}/sampled", headers.get("x-b3-sampled"))
    capture.set(f"{where}/b3", headers.get("b3"))
    capture.set(f"{where}/has a span", span is not None)
    if span is not None:
        capture.check(names_span(headers, span),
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
            if headers:
                check_header_ids(capture, path, headers)
        else:
            capture.check(names_span(headers, span),
                          f"{path}: the headers {headers} do not name its span")
        capture.set(f"headers/ratio/{'sampled' if span else 'not sampled'}",
                    " ".join(sorted(headers)))
    without = sum(not headers for headers in requests.values())
    print(f"{capture.directory}: {len(spans)} of {len(requests)} traces sampled at a ratio of 0.5, "
          f"{without} requests passed on without B3 headers")


# Requests whose B3 headers name a parent that is sampled, or being debugged.
REMOTE = "multi-sampled|multi-debug|multi-short-id|single-sampled"
PARENT_FAULT = otlp.fault(643, "the parent-based sampler samples when the parent is not sampled")
NO_IDS_FAULT = otlp.fault(644, "a span that is not sampled has no ids, so no B3 headers are sent")
KNOWN = [
    *otlp.known_everywhere("1.19.0"),
    (r"traces/.*/scope version", r"1\.19\.0", r"1\.28\.0",
     "the plugin gives its tracer the version of the opentelemetry-cpp headers"),
    (rf"traces/fixed/({REMOTE})/remote-parent flags", "0x0", "0x300", otlp.PARENT_FLAGS),
    (rf"traces/(fixed/(?!({REMOTE})/).+|exit/last-request|ratio)/remote-parent flags",
     "0x0", "0x100", otlp.PARENT_FLAGS),
    # These requests get a span, and the server is told to sample.
    *((f"traces/fixed/{path}", re.escape(otlp.ABSENT), f"trace {digit * 32}, parent {digit * 16}",
       PARENT_FAULT)
      for path, digit in (("multi-unsampled", "2"), ("multi-undecided", "3"),
                          ("single-unsampled", "8"))),
    (rf"headers/({'|'.join(NOT_SAMPLED)})/sampled", "0", "1", PARENT_FAULT),
    (rf"headers/({'|'.join(NOT_SAMPLED)})/has a span", "False", "True", PARENT_FAULT),
    (r"headers/ratio/not sampled", "x-b3-sampled x-b3-spanid x-b3-traceid", "", NO_IDS_FAULT),
]

if __name__ == "__main__":
    sys.exit(otlp.compare(load, KNOWN))
