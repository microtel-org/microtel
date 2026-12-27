# `otelcpp-apps`: real applications on the opentelemetry-cpp shim

Open-source applications instrumented with opentelemetry-cpp, built with
microtel's [shim](../../src/adapters/otelcpp/) in place of its SDK and exporters.
Each directory has the patch, a `capture.sh` that runs one build against a
collector, and a `compare.py` that checks two captures and compares every field.
The results are in
[`docs/otelcpp-shim-applications.md`](../../docs/otelcpp-shim-applications.md).

A comparison ends with a list of microtel's known faults that showed up. They do not
make it fail; an incomplete capture and any other difference do.

You need Podman and Python 3. Run everything from the root of this repository. The
`shim` arguments build against your checkout; without them, the patched builds fetch
microtel from GitHub at the build argument `MICROTEL_GIT_TAG`, `master` by default.
Podman's layer cache does not notice changes in your checkout: after one, add
`--no-cache` to a `shim` build.

```bash
shim=(--security-opt label=disable -v "$PWD:/microtel-src:ro"
    --build-arg MICROTEL_CMAKE_ARGS=-DFETCHCONTENT_SOURCE_DIR_MICROTEL=/microtel-src)
```

### What the applications can reach

These commands build and run other projects' code, always in rootless containers and
never with your home directory or a host socket mounted.

| Step | Network | Your files |
|---|---|---|
| Image builds | The internet, to download dependencies | The application's clone is copied in. With the `shim` arguments, also this whole checkout, read-only, with SELinux separation off for that container |
| hermes's own tests | None | This whole checkout, read-only, with SELinux separation off |
| Captures | A private network with the capture's other containers only, no port on the host | The input files in the application's directory here, read-only. `clp-s` can write to the archive directory once, to make the archive, and only read it after that. The server behind Traffic Server writes the file of requests it got |
| The collector | The same private network | Writes to the output directory, as root in its container |

On SELinux hosts, Podman relabels what the captures mount as `container_file_t`, and it
stays that way: the input files and `collector.yaml` in this checkout, the archive
directory and the output directories. A capture deletes the files that an earlier one
left in its output directory, by name, and nothing else.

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
podman run --rm --network none --security-opt label=disable -v "$PWD:/microtel-src:ro" localhost/hermes:tests \
    bash -c 'make -j2 unit-test && ut/unit-test'
```

## clp-s

`clp-s`, the search tool of [CLP](https://github.com/y-scope/clp), compresses
structured logs and searches the archive. Each search is a process that lives for
less than a second and exports one span, while it shuts telemetry down. The first
capture makes the archive that both builds search. The build with the shim installs
GCC 13, because CLP's build image has GCC 11.4 and microtel needs 13.

```bash
git clone https://github.com/y-scope/clp.git build/apps/clp
git -C build/apps/clp checkout 4365bddba526e785a6739a620cfb03bb8ce99ebb
git -C build/apps/clp submodule update --init --recursive
podman build -f examples/otelcpp-apps/clp/Containerfile -t localhost/clp-s:original build/apps/clp
git -C build/apps/clp apply "$PWD/examples/otelcpp-apps/clp/clp.patch"
podman build "${shim[@]}" --build-arg SHIM=1 \
    -f examples/otelcpp-apps/clp/Containerfile -t localhost/clp-s:microtel build/apps/clp

examples/otelcpp-apps/clp/capture.sh localhost/clp-s:original build/apps/clp-archive build/apps/clp-original
examples/otelcpp-apps/clp/capture.sh localhost/clp-s:microtel build/apps/clp-archive build/apps/clp-microtel
examples/otelcpp-apps/clp/compare.py build/apps/clp-original build/apps/clp-microtel
```

## Traffic Server's otel_tracer plugin

[Apache Traffic Server](https://github.com/apache/trafficserver) is a caching
proxy. Its experimental `otel_tracer` plugin makes a span for each request and
passes the trace on in B3 headers. The original is linked to opentelemetry-cpp
1.19.0, built as the plugin's documentation says. Only the server and this plugin
are built.

```bash
git clone https://github.com/apache/trafficserver.git build/apps/trafficserver
git -C build/apps/trafficserver checkout cb2fd211e1ffc160e45e914125dca13c40d4cc38
podman build -f examples/otelcpp-apps/trafficserver/Containerfile -t localhost/trafficserver:original build/apps/trafficserver
git -C build/apps/trafficserver apply "$PWD/examples/otelcpp-apps/trafficserver/trafficserver.patch"
podman build "${shim[@]}" --build-arg BASE=tools \
    -f examples/otelcpp-apps/trafficserver/Containerfile -t localhost/trafficserver:microtel build/apps/trafficserver

examples/otelcpp-apps/trafficserver/capture.sh localhost/trafficserver:original build/apps/trafficserver-original
examples/otelcpp-apps/trafficserver/capture.sh localhost/trafficserver:microtel build/apps/trafficserver-microtel
examples/otelcpp-apps/trafficserver/compare.py build/apps/trafficserver-original build/apps/trafficserver-microtel
```

## Licences

Each patch changes files that belong to its application, under the
application's own licence, which the top of the patch names, with the notices that
come with it. No application's
source is in this repository.
