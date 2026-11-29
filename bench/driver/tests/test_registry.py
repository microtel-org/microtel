# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent.parent.parent))

from driver.registry import load, filter_b0, get

REGISTRY = Path(__file__).parent.parent.parent / "sut" / "registry.yaml"


def test_load_registry():
    suts = load(REGISTRY)
    names = [s.name for s in suts]
    assert "microtel" in names
    assert "otelcpp-grpc" in names


def test_b0_filter():
    suts = load(REGISTRY)
    b0 = filter_b0(suts)
    names = [s.name for s in b0]
    assert "microtel" in names
    assert "otelcpp-grpc" in names
    assert "otelcpp-http" in names  # enabled in B1


def test_library_transport_derived():
    suts = load(REGISTRY)
    microtel = get(suts, "microtel")
    assert microtel is not None
    assert microtel.library == "microtel"
    assert microtel.transport == "http"

    otelcpp = get(suts, "otelcpp-grpc")
    assert otelcpp is not None
    assert otelcpp.library == "otelcpp"
    assert otelcpp.transport == "grpc"


def test_get_missing_returns_none():
    suts = load(REGISTRY)
    assert get(suts, "nonexistent") is None


def test_control_port():
    suts = load(REGISTRY)
    for s in suts:
        assert s.ports.control == 19090


# --- base images (pinned by digest, recorded in results.json) ---------------

from driver.registry import base_images

REPO_ROOT = Path(__file__).parent.parent.parent.parent


def test_base_images_skips_stage_names_and_flags(tmp_path):
    dockerfile = tmp_path / "Dockerfile"
    dockerfile.write_text(
        "ARG X=1\n"
        "FROM ubuntu:24.04@sha256:aaaa AS deps\n"
        "FROM deps AS build\n"
        "from --platform=linux/amd64 debian:bookworm-slim@sha256:bbbb as runtime\n"
        "FROM ubuntu:24.04@sha256:aaaa AS again\n")
    assert base_images(dockerfile) == [
        "ubuntu:24.04@sha256:aaaa",
        "debian:bookworm-slim@sha256:bbbb",
    ]


def test_base_images_missing_file_is_empty(tmp_path):
    assert base_images(tmp_path / "nope") == []


def test_every_sut_base_image_is_pinned_by_digest():
    # A floating tag lets an OS or library update move every SUT between two
    # snapshots with no code change, and nothing records which one ran.
    for sut in load(REGISTRY):
        refs = base_images(REPO_ROOT / sut.dockerfile)
        assert refs, f"{sut.name}: no FROM line in {sut.dockerfile}"
        for ref in refs:
            assert "@sha256:" in ref, f"{sut.name}: base image {ref} is not pinned by digest"
