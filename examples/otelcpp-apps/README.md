# `otelcpp-apps`: real applications on the opentelemetry-cpp shim

Open-source applications instrumented with opentelemetry-cpp, built with
microtel's [shim](../../src/adapters/otelcpp/) in place of its SDK and exporters.
Each directory has the patch, a `capture.sh` that runs one build against a
collector, and a `compare.py` that checks two captures and compares every field.
The results are in
[`docs/otelcpp-shim-applications.md`](../../docs/otelcpp-shim-applications.md).

You need Podman and Python 3. The applications run on a private container network
without access to the host's network or the internet; the builds download their
dependencies. Run everything from the root of this repository. The `shim`
arguments build against your checkout; without them, the patched builds fetch
microtel from GitHub at the build argument `MICROTEL_GIT_TAG`, `master` by default.
Podman's layer cache does not notice changes in your checkout: after one, add
`--no-cache` to a `shim` build.

```bash
shim=(--security-opt label=disable -v "$PWD:/microtel-src:ro"
    --build-arg MICROTEL_CMAKE_ARGS=-DFETCHCONTENT_SOURCE_DIR_MICROTEL=/microtel-src)
```

## hermes

[hermes](https://github.com/jgomezselles/hermes) is an HTTP/2 load generator: it
sends requests to a server at a fixed rate and reports the response times. (Other
programs share the name.) Its mock server, also from its repository, exports a span
of its own for each request, which shows whether the trace context arrived.

```bash
git clone https://github.com/jgomezselles/hermes.git build/apps/hermes
git -C build/apps/hermes checkout f39acb08b6beef8b138e3bbb0f556f4aa9e4bc20
podman build -f build/apps/hermes/docker/Dockerfile -t localhost/hermes:original build/apps/hermes
podman build -f build/apps/hermes/docker/server-mock/Dockerfile -t localhost/hermes-server-mock build/apps/hermes
git -C build/apps/hermes apply "$PWD/examples/otelcpp-apps/hermes/hermes.patch"
podman build "${shim[@]}" -f build/apps/hermes/docker/Dockerfile -t localhost/hermes:microtel build/apps/hermes

examples/otelcpp-apps/hermes/capture.sh localhost/hermes:original localhost/hermes-server-mock build/apps/hermes-original
examples/otelcpp-apps/hermes/capture.sh localhost/hermes:microtel localhost/hermes-server-mock build/apps/hermes-microtel
examples/otelcpp-apps/hermes/compare.py build/apps/hermes-original build/apps/hermes-microtel
```

hermes's own tests, on the shim:

```bash
podman build "${shim[@]}" --target builder -f build/apps/hermes/docker/Dockerfile -t localhost/hermes:tests build/apps/hermes
podman run --rm --security-opt label=disable -v "$PWD:/microtel-src:ro" localhost/hermes:tests \
    bash -c 'make -j2 unit-test && ut/unit-test'
```

## clp-s

`clp-s`, the search tool of [CLP](https://github.com/y-scope/clp), compresses
structured logs and searches the archive. Each search is a process that lives for
less than a second and exports one span, while it shuts telemetry down. The first
capture makes the archive that both builds search. The build with the shim installs
GCC 13, because CLP's build image has GCC 11.4 and microtel needs 13.

```bash
git clone --recurse-submodules https://github.com/y-scope/clp.git build/apps/clp
git -C build/apps/clp checkout 4365bddba526e785a6739a620cfb03bb8ce99ebb
podman build -f examples/otelcpp-apps/clp/Containerfile -t localhost/clp-s:original build/apps/clp
git -C build/apps/clp apply "$PWD/examples/otelcpp-apps/clp/clp.patch"
podman build "${shim[@]}" --build-arg SHIM=1 \
    -f examples/otelcpp-apps/clp/Containerfile -t localhost/clp-s:microtel build/apps/clp

examples/otelcpp-apps/clp/capture.sh localhost/clp-s:original build/apps/clp-archive build/apps/clp-original
examples/otelcpp-apps/clp/capture.sh localhost/clp-s:microtel build/apps/clp-archive build/apps/clp-microtel
examples/otelcpp-apps/clp/compare.py build/apps/clp-original build/apps/clp-microtel
```

## Licences

Each patch changes files that belong to its application, under the
application's own licence, which the top of the patch names. No application's
source is in this repository.
