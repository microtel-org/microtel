# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""Each SUT's base images travel with its results.

The SUT Dockerfiles pin their base images by digest. results.json records
them per SUT, so a later snapshot can tell an OS or library update apart from
a code change.
"""

from driver.report import _render_md, build_results


def _sut(name, bases):
    return {
        "name": name, "library": "microtel", "transport": "http",
        "library_version": "", "library_build_flags": "",
        "image_tag": f"bench-sut-{name}", "image_id": "sha256:1",
        "base_images": bases, "samples": [], "cpu": None, "flamegraph_svg": None,
    }


_ENV = {"bench_started_at": "2026-11-29T00:00:00+00:00"}


def test_results_carry_each_suts_base_images():
    doc = build_results({"name": "hot-loop-traces"}, _ENV,
                        [_sut("microtel", ["ubuntu:24.04@sha256:aaaa"])], [])
    assert doc["suts"][0]["base_images"] == ["ubuntu:24.04@sha256:aaaa"]


def test_results_without_base_images_record_an_empty_list():
    sut = _sut("microtel", [])
    del sut["base_images"]
    doc = build_results({"name": "hot-loop-traces"}, _ENV, [sut], [])
    assert doc["suts"][0]["base_images"] == []


def test_markdown_lists_base_images_per_sut():
    doc = build_results({"name": "hot-loop-traces"}, _ENV,
                        [_sut("microtel", ["ubuntu:24.04@sha256:aaaa"]),
                         _sut("go-otel", ["golang:1.24-bookworm@sha256:bbbb",
                                          "debian:bookworm-slim@sha256:cccc"])], [])
    md = _render_md(doc)
    assert "## Base images" in md
    assert "| microtel | `ubuntu:24.04@sha256:aaaa` |" in md
    assert ("| go-otel | `golang:1.24-bookworm@sha256:bbbb`, "
            "`debian:bookworm-slim@sha256:cccc` |") in md
