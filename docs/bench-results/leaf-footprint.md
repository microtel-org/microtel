# Leaf footprint

Flash, RAM and stack of the experimental microtel leaf, for both encoder
backends on the same targets, as ICP 0031 gate 4 requires (design:
[`leaf-concentrator-design.md`](../leaf-concentrator-design.md) §7.6) and issue
#351 extends. The `leaf-footprint` CI job produces the size and static-stack
tables on every PR, one cell per target and backend, in its job summary; the
`leaf-target` job runs the leaf's tests on the same targets and reports the
measured stack. This file records them for the release.

**v1.4.0 figures**, measured 2026-11-29 at `ad2031f` with
`ci/scripts/leaf-footprint.sh` and `ci/scripts/leaf-target.sh` in an
`ubuntu:24.04` container using the same apt toolchains as CI:
`arm-none-eabi-gcc` 13.2.1 (newlib-nano), `aarch64-linux-gnu-gcc` 13.3.0,
`i686-linux-gnu-gcc` 13.3.0, and QEMU 8.2.2. v1.4.0 replaces the nanopb
backend with `wire`, which writes protobuf itself
([ICP 0051](../icps/0051-leaf-wire-encoder-backend.md)); `wire` is the default
and nanopb is gone. Every figure below is new. The v1.2 nanopb figures are in
this file's history at the v1.3.0 tag.

## Side by side

The same minimal trace-only probe on every target, both backends. Flash is
`.text` + `.rodata` + `.data` of the leaf's own archives; caller RAM is what the
application allocates for the leaf; worst-case stack is the deepest public entry
point (`microtel_leaf_encode` / `microtel_leaf_encode_to`), from the static call
graph, with the stack measured under QEMU for the probe beside it.

| Target | Backend | Flash | .bss | Leaf static RAM (.data + .bss) | Caller RAM | Worst-case stack (static) | Stack measured, probe encode |
|---|---|---:|---:|---:|---:|---:|---:|
| Cortex-M0+ | wire | **6,629** | 0 | 0 | 512 | 808 | 816 |
| Cortex-M0+ | upb | **14,590** ¹ | 1 | 65 | 2,560 | 3,264 | — ² |
| Cortex-M4 | wire | **6,455** | 0 | 0 | 512 | 792 | 780 |
| Cortex-M4 | upb | **14,284** | 1 | 65 | 2,560 | 2,944 | 1,900 |
| aarch64 Linux | wire | **11,205** | 0 | 0 | 512 | 1,344 | 1,300 |
| aarch64 Linux | upb | **23,618** | 1 | 769 | 2,560 | 5,296 | 3,220 |

All in bytes. The targets are [ICP 0051](../icps/0051-leaf-wire-encoder-backend.md)'s
Decision 3 for `wire` on a Cortex-M0+ (flash below 7,500 bytes, stack below
512) and ICP 0031's for upb on a Cortex-A / Linux-on-ARM target (flash below
30 KB). `wire` meets its flash target on both Cortex-M cores and misses the
stack one: its 808-byte encode is 2,744 bytes below nanopb's 3,552, which is
the decision's fallback, and on that basis nanopb was removed. `wire` on
aarch64 (11,205) is over 7,500, but that target is for a Cortex-M. **They are
targets, not gates.**

For comparison, nanopb measured 2026-11-28 with the same toolchains, before it
was removed: 9,430 bytes of flash on Cortex-M0+, 9,190 on Cortex-M4 and 16,018
on aarch64, with a 3,552-byte encode stack on Cortex-M0+.

¹ upb links on ARMv6-M only with an `__atomic_compare_exchange_4`, which
newlib does not ship: the core has no exclusive load / store, so GCC compiles
upb's C11 atomics (its arena's reference count) to libatomic calls, and the
link otherwise fails with `undefined reference to
'__atomic_compare_exchange_4'`. The probe supplies a plain compare-and-swap
(firmware would mask interrupts around it). Cortex-M4 has `LDREX` / `STREX` and
needs nothing. `wire` has no atomics.

² Not run: the QEMU Cortex-M0 board (micro:bit) has 16 KiB of RAM, and the
upb runner's golden vectors encode through the heap. The upb runner does run on
the Cortex-M4 board.

Totals for a firmware are flash as above; RAM = leaf static RAM + caller RAM +
the stack of the deepest entry point on the calling thread.

### After the shared-core split (#565, unreleased)

#565 split `leaf_core.c` and each backend into per-signal files
([`leaf-metrics-logs-design.md`](../leaf-metrics-logs-design.md) §1.1, §1.4).
The trace-only default build, measured 2026-11-29 with the same image and
toolchains as above, against v1.4.0:

| Target | Backend | Flash | .bss | Caller RAM | Worst-case stack (static) | Stack measured, probe encode |
|---|---|---:|---:|---:|---:|---:|
| Cortex-M0+ | wire | **6,575** (−54) | 0 | 512 | 800 (−8) | 808 (−8) |
| Cortex-M0+ | upb | **15,004** (+414) | 1 | 2,560 | 3,240 (−24) | — |
| Cortex-M4 | wire | **6,469** (+14) | 0 | 512 | 776 (−16) | 764 (−16) |
| Cortex-M4 | upb | **14,740** (+456) | 1 | 2,560 | 2,920 (−24) | 1,876 (−24) |
| aarch64 Linux | wire | **11,625** (+420) | 0 | 512 | 1,360 (+16) | 1,316 (+16) |
| aarch64 Linux | upb | **24,918** (+1,300) | 1 | 2,560 | 5,312 (+16) | 3,236 (+16) |

- **The gate holds.** The trace-only gate of the design's §5 is Cortex-M0+
  `wire` flash ≤ 6,700 bytes, caller RAM 512 and a static encode stack no
  deeper than v1.4.0's 808. The golden vectors and every public global are
  unchanged.
- **What a file boundary costs.** A call between two files is a real call,
  and the compiler can no longer inline or specialise across it. On Cortex-M
  that is a few bytes a boundary, and the helpers each signal calls once stay
  `static inline` in the private headers. aarch64's prologues are larger,
  hence +420 bytes for `wire`.
- **upb pays more.** upb's generated accessors and its message helpers are
  `static inline` in its headers. Each of the backend's two files now keeps
  its own out-of-line copy of the ones the compiler does not inline. upb is
  not gated.

### The metrics-only profile (#566, unreleased)

Leaf metrics, with the counter, up-down counter and gauge kinds and traces
compiled out (`--profile metrics`;
[`leaf-metrics-logs-design.md`](../leaf-metrics-logs-design.md) §5). The
probe attaches three instruments (one of each kind) and records one series
each, with one int64 attribute, then streams the payload. Measured 2026-11-30
with the same image and toolchains as above:

| Target | Backend | Flash | Leaf static RAM (.data + .bss) | Caller RAM | Encode stack (static) | Record-call stack (static) | Encode measured | Record call measured |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Cortex-M0+ | wire | **4,666** | 0 | 512 | 744 | 288 | 752 | 304 |
| Cortex-M0+ | upb | **13,807** ¹ | 101 | 2,560 | 3,464 | 288 | — ² | — ² |
| Cortex-M4 | wire | **4,722** | 0 | 512 | 744 | 272 | 728 | 284 |
| Cortex-M4 | upb | **13,683** | 101 | 2,560 | 3,092 | 272 | 2,044 | 284 |
| aarch64 Linux | wire | **7,848** | 0 | 512 | 1,312 | 384 | 1,300 | 372 |
| aarch64 Linux | upb | **22,131** | 1,185 | 2,560 | 5,728 | 384 | 3,636 | 372 |

- **Within the design's budget.** §5 sets the metrics-only `wire` target on
  Cortex-M0+ at ≤ 6,000 bytes of flash and ≤ 640 of caller RAM (a target,
  not a gate): 4,666 and 512. The design estimated 4,800–5,400 and an encode
  stack of about 800.
- **Caller RAM** is `microtel_leaf_t` (256), a record buffer holding only the
  Resource and scope (48), and the series buffer (208: a header of at most
  32 bytes, and per series 16 bytes and its packed attribute); upb adds its
  2 KiB encode scratch.
- **The record calls** append to the series table with no compaction, so
  each is shallower than `span_set_attribute` (528 static on Cortex-M0+): the
  deepest, the up-down counter's, is 288.
- **The encode** nests one level deeper than a span's (Request >
  ResourceMetrics > ScopeMetrics > Metric > Sum > NumberDataPoint > KeyValue >
  AnyValue), so `leaf-stack.py` allows upb's `encode_message` eight levels for
  this profile. The measured encode is also taken on every kind with
  attributes (`metrics_encode_to_rich`): 752 on Cortex-M0+ `wire`, 728 on
  Cortex-M4 `wire`, 2,024 on Cortex-M4 upb. On i686 the measured encode is
  980 `wire` and 2,992 upb, and the record call 420.
- **The trace-only `wire` build is unchanged** by #566: Cortex-M0+ 6,575
  bytes and 800 static, the same size for every symbol, and Cortex-M4 6,469,
  with the same public symbols and golden vectors.
- **upb now sets every double from its bit pattern** (#566): passed by value
  on i686, an x87 load quiets a signalling NaN, and upb's bytes then differed
  from `wire`'s. The trace-only upb leaf grows by the mini-table field lookup
  that does it: Cortex-M0+ 15,110 (+106), Cortex-M4 14,830 (+90), aarch64
  25,178 (+260); its stack is unchanged.

### The histogram kind (#567, unreleased)

The metrics-only profile with `MICROTEL_LEAF_METRIC_HISTOGRAM=1`
(`--profile metrics-histogram`): the probe adds a fourth instrument, a
histogram with four bounds, and records one series of it with the same
attribute. Measured 2026-12-01 with the same image and toolchains as above.
No profile links a soft-float routine, and every figure above is unchanged.

| Target | Backend | Flash | Leaf static RAM | Caller RAM | Encode stack (static) | `histogram_record` stack (static) | Encode measured | `histogram_record` measured |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Cortex-M0+ | wire | **5,918** | 0 | 592 | 784 | 296 | 792 | 328 |
| Cortex-M0+ | upb | **15,430** ¹ | 101 | 2,640 | 3,520 | 296 | — ² | — ² |
| Cortex-M4 | wire | **5,812** | 0 | 592 | 784 | 272 | 768 | 284 |
| Cortex-M4 | upb | **15,168** | 101 | 2,640 | 3,148 | 272 | 2,040 | 284 |
| aarch64 Linux | wire | **9,530** | 0 | 592 | 1,424 | 384 | 1,412 | 372 |
| aarch64 Linux | upb | **24,232** | 1,185 | 2,640 | 5,840 | 384 | 3,660 | 372 |

- **Within the design's budget.** §5 sets ≤ 7,000 bytes of flash and ≤ 768
  of caller RAM for this profile on Cortex-M0+ `wire` (a target, not a
  gate): 5,918 and 592, 1,252 bytes over the profile without the kind.
- **No soft float.** The leaf converts the sum, min, max and bounds to
  doubles in integer arithmetic (sign, leading-bit search, round to nearest
  even; bit for bit C's `(double)`), 132 bytes on Cortex-M0+. The first
  measurement used the compiler's conversion: on ARMv6-M libgcc's
  `__aeabi_l2d` is the generic `__floatdidf`, which converts through
  `__aeabi_i2d`, `__aeabi_ui2d`, `__aeabi_dmul` and `__aeabi_dadd`, 3,540
  bytes, and the profile was 9,300 bytes, over target (Cortex-M0+ upb
  18,768; Cortex-M4, where libgcc's assembly `_arm_addsubdf3` is 888 bytes,
  6,568 `wire` and 15,936 upb). On aarch64, which has an FPU, the integer
  conversion costs 100 bytes over the instruction (9,346 and 24,048 before).
  `leaf-footprint.sh` fails if any profile links a soft-float routine, and
  `leaf-stack.py` if any entry point reaches one.
- **The attach checks the bounds as doubles too** (OTLP's `explicit_bounds`
  must increase strictly, and above 2^53 distinct integers can be one
  double): 28 bytes on Cortex-M0+ (5,890 before), 24 on Cortex-M4 and 84 on
  aarch64. `metrics_attach` now calls the conversion: 140 bytes static on
  Cortex-M0+ (80 before) and 144 measured (96), 116 measured on Cortex-M4
  (88), 132 on aarch64 (108) and 200 on i686 (120), all far below the
  encode's.
- **The record path** is integer-only: `histogram_record` is 296 bytes
  static on Cortex-M0+ (the counter's path now shows the histogram's
  creation too, 296 against 280 without the kind, since one `record` serves
  every kind).
- **The encode** holds three words of histogram view per frame, not the
  values: 784 static on Cortex-M0+ `wire`, 40 more than without the kind,
  and within the 808 of the trace-only gate. On i686 the measured encode is
  1,044 `wire` and 3,024 upb, and `histogram_record` 420.
- **Series size.** A histogram series is a counter's 16 bytes and
  attributes plus 16 for its min and max and 4 per bucket: 36 bytes of
  aggregate with four bounds. The count is not stored: it is the buckets'
  sum, in 64 bits, so it always agrees with them. The sum is the series'
  8-byte value, a `uint64_t` (the values are not negative).
- **Without the kind nothing changes:** with `MICROTEL_LEAF_METRIC_HISTOGRAM=0`
  every object of the trace-only and the metrics-only Cortex-M0+ builds
  disassembles identically to #566's, and every figure above is the same.

### Logs, and every signal together (#569, unreleased)

Leaf logs with everything else compiled out (`--profile logs`), and traces,
metrics of every kind and logs in one leaf (`--profile all`;
[`leaf-metrics-logs-design.md`](../leaf-metrics-logs-design.md) §5). The logs
probe emits two records with 32-byte bodies, one of them with an int64
attribute, and streams the payload; in the all-on probe, which also does what
the traces and the histogram probes do, the second record is in a span. Measured
2026-12-26 with the same image and toolchains as above:

| Profile | Target | Backend | Flash | Leaf static RAM | Caller RAM | Logs encode stack (static) | `log_emit` stack (static) | Logs encode measured | `log_emit` measured |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| logs | Cortex-M0+ | wire | **3,927** | 0 | 480 | 616 | 184 | 632 | 200 |
| logs | Cortex-M0+ | upb | **11,851** ¹ | 53 | 2,528 | 2,824 | 184 | — ² | — ² |
| logs | Cortex-M4 | wire | **3,999** | 0 | 480 | 624 | 168 | 632 | 180 |
| logs | Cortex-M4 | upb | **11,733** | 53 | 2,528 | 2,556 | 168 | 1,780 | 180 |
| logs | aarch64 Linux | wire | **6,755** | 0 | 480 | 1,136 | 288 | 1,124 | 276 |
| logs | aarch64 Linux | upb | **19,451** | 641 | 2,528 | 4,720 | 288 | 3,172 | 276 |
| all | Cortex-M0+ | wire | **12,490** | 0 | 1,000 | 904 | 336 | 688 | 248 |
| all | Cortex-M0+ | upb | **26,132** ¹ | 137 | 3,048 | 3,464 | 336 | — ² | — ² |
| all | Cortex-M4 | wire | **12,370** | 0 | 1,000 | 860 | 328 | 636 | 220 |
| all | Cortex-M4 | upb | **26,114** | 137 | 3,048 | 3,108 | 328 | 1,804 | 220 |
| all | aarch64 Linux | wire | **21,970** | 72 | 1,000 | 1,616 | 560 | 1,188 | 404 |
| all | aarch64 Linux | upb | **42,426** | 1,665 | 3,048 | 5,744 | 560 | 3,156 | 404 |

- **Within the design's budgets.** On Cortex-M0+ `wire`, §5 sets logs only at
  ≤ 5,500 bytes of flash and ≤ 640 of caller RAM (3,927 and 480), and
  every signal at ≤ 12,500 and ≤ 1,536 (12,490 and 1,000). The all-on flash has
  10 bytes to spare. Both are targets, not gates.
- **upb with every signal on aarch64** is 42,426 bytes, over ICP 0031's 30 KB,
  a target set for a trace-only leaf.
- **The trace-only and metrics-only profiles are unchanged:** every size and
  every entry point's static stack above is the same, except that the
  metrics-only profiles on aarch64 are 4 bytes larger.
- **Several signals share code** where one signal has its own: the wire
  backend's request writer, the payload header and the attribute set. That
  keeps the all-on leaf in its budget; the first form, a copy per signal, was
  12,958. The request writer calls each signal's code through a pointer, and the
  static figure takes the deepest signal's for all three, so the traces and
  logs encodes' figures in the all-on profile are upper bounds. On aarch64
  Linux the three pointer tables are relocated, which is the 72 bytes of
  static RAM.
- **Caller RAM** is `microtel_leaf_t` (256), the record buffer (48, or 256 with
  a span), the log buffer (176, or 200 with traces, whose attach asks for room
  for a record's ids) and, for all, the series buffer (288); upb adds its 2 KiB
  encode scratch.
- **No profile links a soft-float routine or, with `wire`, a heap allocator.**

## What is measured

[`examples/leaf/size_probe.c`](../../examples/leaf/size_probe.c) is a minimal
trace-only firmware: it initialises a leaf in static memory, builds one span
with one attribute, and streams the payload to a sink. The leaf is built
standalone (`cmake -S leaf`, `MinSizeRel`, so `-Os`, with
`-ffunction-sections -fdata-sections`) and the probe is linked with
`--gc-sections`. The size tables count the input sections from the leaf's own
archives that survive the link: the leaf core, its backend, and the vendored
encoder's runtime and generated tables. libc and the probe itself are not
counted. Unwind tables (`.eh_frame`, on by default for Linux targets: 2,064
bytes wire and 3,696 upb on aarch64) are not counted either; build with
`-fno-asynchronous-unwind-tables` to drop them.

## Flash by part

| Target | Backend | part | .text | .rodata | .data | .bss |
|---|---|---|---:|---:|---:|---:|
| Cortex-M0+ | wire | leaf core | 5,032 | 186 | 0 | 0 |
| | | leaf backend | 1,408 | 3 | 0 | 0 |
| Cortex-M0+ | upb | leaf core | 5,032 | 186 | 0 | 0 |
| | | leaf backend | 2,426 | 318 | 4 | 0 |
| | | upb runtime | 5,446 | 110 | 8 | 1 |
| | | upb mini-tables | 0 | 1,008 | 52 | 0 |
| Cortex-M4 | wire | leaf core | 4,854 | 186 | 0 | 0 |
| | | leaf backend | 1,412 | 3 | 0 | 0 |
| Cortex-M4 | upb | leaf core | 4,854 | 186 | 0 | 0 |
| | | leaf backend | 2,538 | 318 | 4 | 0 |
| | | upb runtime | 5,206 | 110 | 8 | 1 |
| | | upb mini-tables | 0 | 1,008 | 52 | 0 |
| aarch64 | wire | leaf core | 8,452 | 186 | 0 | 0 |
| | | leaf backend | 2,564 | 3 | 0 | 0 |
| aarch64 | upb | leaf core | 8,452 | 186 | 0 | 0 |
| | | leaf backend | 4,192 | 18 | 8 | 0 |
| | | upb runtime | 9,144 | 150 | 168 | 1 |
| | | upb mini-tables | 0 | 708 | 592 | 0 |

`wire` has no runtime or tables beside the backend: the leaf archive is its
whole closure. The upb mini-tables land in `.data` on aarch64 because they hold
pointers, which a position-independent Linux executable relocates at load; on
Cortex-M they stay in flash.

Whole probe images (`<target>-size`: text / data / bss, including libc start-up
and the probe's static leaf state, record buffer and scratch): Cortex-M0+
wire 8,552 / 12 / 1,012, upb 19,192 / 156 / 3,080; Cortex-M4 wire
8,492 / 12 / 1,012, upb 22,904 / 156 / 3,080; aarch64 wire
16,412 / 692 / 528, upb 32,777 / 1,616 / 2,584.

## RAM

The leaf has no static state of its own with `wire` (0 bytes `.data` +
`.bss`, on every target); upb's runtime keeps 65 bytes there on a Cortex-M. Everything else is
memory the caller owns and sizes:

| Caller-owned | Bytes | Notes |
|---|---:|---|
| `microtel_leaf_t` | 256 | fixed, both backends |
| record buffer | 256 | what the probe's Resource, scope and one span with one attribute need (a little over 192) |
| upb encode scratch | 2,048 | upb only; without it the upb backend uses the heap. `wire` needs none and never uses the heap |
| output buffer | 0 | the probe streams with `microtel_leaf_encode_to`; a buffer encode needs the payload size (204 bytes here) |

## Stack

Worst-case stack per public entry point, in bytes. **Static** is the deepest
path through the call graph, an upper bound; **measured** is what the probe
used under QEMU, by stack painting.

| Entry point | M0+ wire static | M0+ wire measured | M4 wire static | M4 wire measured | M4 upb static | M4 upb measured | aarch64 wire static | aarch64 wire measured | aarch64 upb static | aarch64 upb measured |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `init` | 248 | 264 | 208 | 220 | 208 | 220 | 368 | 356 | 368 | 356 |
| `span_start` | 608 | 552 | 600 | 508 | 600 | 508 | 864 | 660 | 864 | 660 |
| `span_set_attribute` | 528 | 552 | 520 | 524 | 520 | 524 | 704 | 660 | 704 | 660 |
| `span_end` | 456 | 480 | 440 | 444 | 440 | 444 | 576 | 564 | 576 | 564 |
| `encode_to`, probe | 808 | 816 | 792 | 780 | 2,944 | 1,900 | 1,344 | 1,300 | 5,296 | 3,220 |
| `encode_to`, span with an event with attributes | | 816 | | 780 | | 2,036 | | 1,300 | | 3,460 |

The other entry points, static: `span_start_remote` 456 (M0+, M4) and 656
(aarch64), `span_add_event` 488 and 704, `span_set_status` 480–496 and 736,
`clock_sync` 32–48, `encoded_size` 680 and 1,088; the same for both backends.
Upb on Cortex-M0+, static: `encode_to` 3,264. On 32-bit x86 (i686, from the
`leaf-target` job) the measured probe `encode_to` is 1,044 wire and 2,640 upb.

The encode is the deepest entry point on every target, and its stack comes from
the backend. `wire` does not recurse: it sizes each submessage before writing
it, through one function per message level (`span_size`, `event_size`,
`attrs_size`, ...), so its depth is fixed by the trace message's nesting and
its call graph is a DAG. upb recurses inside its encoder, over messages the
backend has built in the arena beforehand.

### How the static figure is computed

[`ci/scripts/leaf-stack.py`](../../ci/scripts/leaf-stack.py) reads the call
graph GCC writes with `-fcallgraph-info=su`: each function's frame size (the
`-fstack-usage` figure) and its call edges, for the leaf core, its backend and
the vendored encoder. It walks from every public entry point to the deepest
path. Function-pointer calls are resolved from a table in the script: the
application's callbacks (clock, random source, write sink) are not counted;
upb's allocator calls reach its allocators, and `wire` makes no indirect call
but the write sink's. Recursion is allowed only where the script declares it
(upb's `encode_message`, seven levels for traces and eight for metrics;
nothing for `wire`). An unresolved
indirect call or an undeclared cycle fails the job. libc (`memcpy`, `memset`, ...) has no call-graph data and counts as 0,
which is why a measured figure can exceed the static one by a few bytes
(up to 24, for `init`, `span_set_attribute`, `span_end` and the `wire` encode
on Cortex-M).

The static figure takes the largest frame at every level, for any span shape;
the measured one is a real run. Size a thread's stack from the static figure.

### How the measured figure is taken

The target runner (`tests/leaf/target/leaf_target_test.c`, below) paints the
stack below the calling frame with a pattern, calls the entry point with its
arguments already in static memory, and finds the lowest word overwritten. It
can under-read by the few bytes of one helper frame. Run on the probe scenario
(`init`, `span_start`, `span_set_attribute`, `span_end`, `encode_to`,
`encode`) and on a span with an event with attributes, the deepest nesting.

A figure is only a measurement if the call left untouched paint below it. The
runner fails if a measured call, or any of its tests, writes into the bottom
256 bytes of the painted region: the figure would then be the region's size,
not the call's stack, and on bare metal the stack may have run on into
`.bss`. The Cortex-M0 board has 16 KiB of RAM, and the runner's linker script
(`tests/leaf/target/microbit.ld`) requires at least 4,608 bytes of stack.

## Tests on the targets

The `leaf-target` job runs the leaf's tests on every PR, on:

| Target | How | What runs |
|---|---|---|
| Cortex-M0+ | bare metal, `-mcpu=cortex-m0plus`, on QEMU's micro:bit (a Cortex-M0: QEMU 8.2 has no M0+; both are ARMv6-M, with no unaligned access) | the C runner, wire |
| Cortex-M4 | bare metal on QEMU's MPS2 AN386 | the C runner, wire and upb |
| aarch64 | Linux user mode under `qemu-aarch64` | the gtest leaf suite (both backends, and the backend byte-identity test) and the C runner |
| i686 | 32-bit x86 Linux (`size_t` is 32 bits), static, run natively | the same |

The C runner has no test framework, no heap and no stdio: output and exit go
over Arm semihosting. It checks all 13 golden vectors byte for byte, each
twice at different output offsets, and a subset of the leaf API tests (init
guards, short buffer, streaming against buffer encode, a failing write, record
buffer exhaustion and recovery, stale handles), with record and output buffers
at byte offsets 1 to 3 as well as aligned. With `--profile metrics` it checks
the 5 metrics golden vectors instead, and the metrics tests: attribute keys
and string values of 1, 3, 5 and 7 bytes with repeated and reordered keys, in
record, series and output buffers at every offset 0 to 3 (the same bytes as
the plain calls into aligned buffers), a short buffer, streaming and a failing
write, a full series table, and the kind and attach guards. With
`--profile metrics-histogram` it also checks the histogram's golden vector,
histogram series in those offset and duplicate checks, the bucket edges and
the bounds' doubles against constant bit patterns (the integer-only
conversion on each core), and the attach's bounds checks: 91 checks on every
target (90 with upb). On the Cortex-M0 board a control
program does one unaligned word load and must fault, which shows that the
emulated core traps what a real M0 / M0+ would. **Every test passes on every
target; the leaf does no unaligned access.**

## Closure

The `leaf-footprint` job runs `ci/scripts/symbol-scan.sh` over the installed
archives with the target's `nm`: no C++ runtime symbol, every global prefixed
`microtel_`, and for `wire` no reference to `malloc`, `calloc`, `realloc`,
`free`, `aligned_alloc` or `posix_memalign`. All six cells are clean.

## Reproducing

```bash
ci/scripts/leaf-footprint.sh [--profile metrics|metrics-histogram] cortex-m0plus [wire|upb]  # or cortex-m4, aarch64
ci/scripts/leaf-target.sh [--profile metrics|metrics-histogram] cortex-m0plus               # or cortex-m4, aarch64, i686
```

`leaf-footprint.sh` needs `arm-none-eabi-gcc` with newlib (apt
`gcc-arm-none-eabi libnewlib-arm-none-eabi`) or `aarch64-linux-gnu-gcc` (apt
`gcc-aarch64-linux-gnu`), CMake, Ninja and Python 3. `leaf-target.sh` also
needs `qemu-system-arm` for the Cortex-M targets, `g++-aarch64-linux-gnu` and
`qemu-user` for aarch64, `gcc-i686-linux-gnu g++-i686-linux-gnu` for i686, and
`git` for the aarch64 and i686 gtest builds, which fetch googletest.
Other compiler versions give somewhat different numbers.
