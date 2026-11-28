"""Emit + flush: the time from a sample's first emit to its last item exported.

Flush latency alone rewards a slower caller: a sample emits its items while
the pipeline exports in the background, then times ForceFlush on whatever is
left. A faster emit phase leaves more for the flush, so flush latency rises
while the time to deliver the sample stays the same.
"""

from driver.report import _render_md, _summarize


def _sample(duration_ns, flush_ns):
    return {
        "spans_emitted": 10_000,
        "spans_dropped": {"total": 0},
        "latency_p50_ns": 200, "latency_p95_ns": 400, "latency_p99_ns": 800,
        "latency_min_ns": 100, "latency_max_ns": 9_000,
        "duration_ns": duration_ns,
        "flush_ns": flush_ns,
        "sink": {"spans_received": 10_000, "bytes_received": None},
    }


def test_summary_adds_emit_and_flush_per_sample():
    samples = [_sample(4_000_000, 3_000_000), _sample(5_000_000, 1_000_000),
               _sample(4_500_000, 2_000_000)]
    stats = _summarize(samples)["emit_flush_ns"]
    # Per-sample sums are 7.0, 6.0 and 6.5 ms; the median is of the sums.
    assert stats["median"] == 6_500_000


def test_summary_omits_emit_flush_without_both_parts():
    no_flush = _sample(4_000_000, None)
    del no_flush["flush_ns"]
    assert _summarize([no_flush])["emit_flush_ns"] is None


def test_markdown_shows_emit_plus_flush_below_flush():
    doc = {
        "profile": {"name": "hot-loop-traces"},
        "suts": [{"name": "microtel",
                  "summary": _summarize([_sample(4_000_000, 3_000_000)])}],
    }
    md = _render_md(doc)
    flush_at = md.index("Flush latency p50 (ns)")
    total_at = md.index("Emit + flush p50 (ns)")
    assert flush_at < total_at
    assert "| Emit + flush p50 (ns) | 7000000 [7000000–7000000] |" in md
