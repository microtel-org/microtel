# Concentrator metrics memory

Measurements for [#568](https://github.com/microtel-org/microtel/issues/568)
at `3d81260` on x86-64 Linux, Clang 22.1.8, libstdc++ 16, glibc 2.43,
RelWithDebInfo, without sanitizers. The receiver allocates an arena for
each decode. The queue retains decoded points between collections.

## Decode arena

| Points | OTLP payload (bytes) | Arena (bytes) |
| ---: | ---: | ---: |
| 1 | 91 | 4,096 |
| 8 | 424 | 4,096 |
| 64 | 3,056 | 22,144 |
| 256 | 12,080 | 106,128 |
| 512 | 24,116 | 171,696 |

To reproduce, include `<iostream>` and run this probe in
[`otlp_metrics_decoder_test.cpp`](../../tests/unit/wire/otlp_metrics_decoder_test.cpp)
after the fixture helpers. Each payload contains one cumulative counter
with two Boolean attributes per point.

```cpp
TEST(Measure, Arena)
{
    for (const int n : {1, 8, 64, 256, 512})
    {
        const auto bytes = AttributedPoints(n, 2);
        std::cout << n << " " << bytes.size() << " " << ArenaUse(bytes) << '\n';
    }
}
```

`ArenaUse` includes the 4,096-byte stack block and every additional block
requested by upb. It excludes the C++ result. The receiver allows
`16 × max_payload_bytes + 16,384` bytes per decode, or 1,064,960 bytes
with the default 64 KiB payload limit. The probe uses the test's generous
limit to measure demand independently of that cap.

## Pass-through queue

At the default 8,192-point limit, the shape of the traffic matters.
Each queued payload carries a resource, scope and metric even when it
holds only one point.

| Payloads | Points per payload | Retained heap (bytes) |
| --- | ---: | ---: |
| 16 leaf snapshots | 512 | 665,840 |
| 1,024 leaf snapshots | 8 | 1,319,664 |
| 8,192 full-node payloads | 1 | 4,587,520 |

These are examples for an unlabelled integer sum with an empty resource.
The point limit does not cap retained bytes. Larger attributes and
histogram buckets can increase memory use. The figures exclude the
184-byte queue object, receiver table, exporter queue and transient
allocations during collection.

To reproduce, include `<malloc.h>` and `<iostream>` in
[`leaf_metrics_queue_test.cpp`](../../tests/unit/sdk/leaf_metrics_queue_test.cpp)
and add this probe. Run only `Measure.Queue` in a fresh process for
each value of `n` (512, 8, 1) with
`GLIBC_TUNABLES=glibc.malloc.tcache_count=0`. The delta measures glibc
heap space in use after the last offer, before draining. Each snapshot
uses a distinct leaf ID. Full-node payloads share an ID and queue in order.

```cpp
TEST(Measure, Queue)
{
    constexpr unsigned n = 512;
    mts::LeafMetricsQueue q({.max_points = 8192, .max_leaves = 1024}, nullptr);
    const auto before = mallinfo2().uordblks;
    for (unsigned i = 0; i < 8192 / n; ++i)
    {
        if (!q.Offer(n == 1 ? NodePayload(1) : Snapshot({.id = std::to_string(i)}, 1, n)))
        {
            FAIL();
        }
    }
    const auto after = mallinfo2().uordblks;
    EXPECT_EQ(q.Points(), 8192U);
    std::cout << after - before << '\n';
}
```
