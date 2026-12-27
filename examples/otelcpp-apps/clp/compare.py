#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Compare the OTLP that capture.sh recorded from two builds of clp-s.

    compare.py <original-dir> <shim-dir>

Each search is one process and one span, named by its query id.
"""

import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
import otlp  # noqa: E402

SEARCHES = {"everything", "exact", "wildcard-or", "numbers", "null-exists", "any-column",
            "time-range", "outside-time", "no-such-column", "not-in-dictionary", "missing-archive",
            "otel-variables"}
# No collector answers these two.
LOST = {"refused", "unanswered"}
LOG_RECORDS = 40
# clp-s gives its shutdown one second. A search that nobody answers takes at least that.
SHUTDOWN_MS = 1000
# If it takes this long, the process waited for the export after the shutdown gave up.
WAITED_MS = 5000


def load(directory):
    capture = otlp.Capture(directory)
    names = []
    for entry, scope_entry in capture.scopes("traces"):
        for span in scope_entry["spans"]:
            found = otlp.attributes(span["attributes"])
            # A search that cannot open its archive ends before the query is recorded.
            name = found.get("clp.query.query_id", "stringValue:missing-archive")
            name = name.removeprefix("stringValue:")
            names.append(name)
            path = f"traces/{name}"
            capture.set_origin(path, entry, scope_entry)
            capture.set_span(path, span, span.get("parentSpanId", ""))
    capture.check(sorted(names) == sorted(SEARCHES),
                  f"spans for {sorted(names)}, not for {sorted(SEARCHES)}")

    ran = {}
    for line in (directory / "searches.txt").read_text().splitlines():
        name, status, lines, milliseconds = re.fullmatch(
            r"(\S+) status=(\d+) lines=(\d+) ms=(\d+)", line).groups()
        ran[name] = int(milliseconds)
        capture.set(f"output/{name}/exit status", status)
        capture.set(f"output/{name}/lines", lines)
        matching = capture.fields.get(
            f"traces/{name}/attributes/clp.query.num_archive_records_matching_query")
        capture.check(matching in (None, f"intValue:{lines}"),
                      f"{name}: the span counts {matching} matching records, clp-s printed {lines}")
        capture.check(matching is not None or name in LOST | {"missing-archive"},
                      f"{name}: its span does not count the matching records")
    capture.check(ran.keys() == SEARCHES | LOST, f"not every search ran: {sorted(ran)}")
    capture.check(capture.fields.get("output/everything/lines") == str(LOG_RECORDS),
                  "the search for everything did not print every record")
    check_unanswered(capture, ran.get("unanswered", 0))
    print(f"{directory}: {len(names)} spans; a search took {min(ran.values(), default=0)} ms at least, "
          + ", ".join(f"{name} {ran.get(name)} ms" for name in sorted(LOST)))
    return capture


def check_unanswered(capture, milliseconds):
    """The silent collector was sent a request, and clp-s waited for the answer."""
    asked = (capture.directory / "silent.log").read_text().splitlines()
    # opentelemetry-cpp sends the request, microtel the start of an HTTP/2 connection.
    capture.check(asked in (["POST /v1/traces HTTP/1.1"], ["PRI * HTTP/2.0"]),
                  f"the silent collector was sent {asked}")
    capture.check(milliseconds >= SHUTDOWN_MS,
                  f"the unanswered search took only {milliseconds} ms")
    capture.faults[otlp.fault(648, "ending the process waits for an export that a collector does "
                                   "not answer (the original does it too)")] += (
        milliseconds >= WAITED_MS)


KNOWN = [
    *otlp.known_everywhere("1.27.0"),
    otlp.LOCAL_PARENT,
    (r"traces/.*/random flag", "2", "0",
     otlp.fault(632, "the W3C flag for a random trace id is not set")),
]

if __name__ == "__main__":
    sys.exit(otlp.compare(load, KNOWN))
