// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

// Fuzz harness for the concentrator's metrics ingest and its envelope check —
// docs/leaf-metrics-logs-design.md §4.1, §4.3, §6 ("the new fuzz targets
// mutate the signal key and the request type independently"); ICP 0050.
//
// Drives `SdkLeafReceiver::Ingest` with the real upb trace and metrics
// decoders, a recording span processor and the real leaf metrics queue,
// drained after the call as a collection would. Byte 0
// selects the configuration, as in leaf_ingest_fuzz:
//
//   bits 0-1  the transport leaf id: "", "can0:0x1a4", "boiler-7" or "x"
//   bits 2-3  the time mode configured for the two named leaves:
//             auto, concentrator-stamped, sync-relative or boot-relative
//   bit  4    unknown_leaf = reject (the two named leaves are configured)
//   bit  5    default_time_mode = unix (a full node's payload, ICP 0036)
//
// Byte 1 selects the envelope:
//
//   bits 0-1  IngestRequest::signal: traces, metrics, logs, metrics
//   bit  2    structured: the rest of the input describes a request, built
//             with the real encoder; clear, the rest is the payload as is
//
// A structured input picks, independently, the request type (a trace or a
// metrics request), every reserved key (`microtel.leaf.signal` included:
// absent or any of 0-3), the points or spans, and their shapes, and, for a
// metrics request, up to two more ResourceMetrics. The names it
// gives metrics and spans can never decode as the other type, so a
// structured request that carries anything decodes only as its own type.
//
// Beyond the standing invariants in tests/fuzz/README.md it asserts, for
// every input:
//
//   1. Disabled exactly when IngestRequest::signal is logs.
//   2. A payload whose leaf header declares a signal other than
//      IngestRequest::signal is never accepted.
//   3. A structured request of another type than IngestRequest::signal that
//      carries a span or a point is never accepted.
//   4. A rejected payload reports every count as zero and moves exactly one
//      of leaf_payload_malformed, leaf_payload_too_large and leaf_unknown, by
//      one, the one its status names.
//   5. An accepted metrics payload's two point counts add up to the points
//      an independent decode finds, Summary's and sum-less ones included.
//      A drain of the queue then yields exactly the accepted points, each
//      batch under a Resource with no `microtel.leaf.*` key, with `start <=
//      time` on every point and no metric without one; the queue, smaller
//      than a payload may be, counts whatever it refused as `queue_full`,
//      within the dropped count.
//   6. An accepted metrics payload holds at least one ResourceMetrics, and
//      only one if any has a leaf header (#640).
//   7. Each decode arena stayed within its cap, and the cap was
//      16 x max_payload_bytes + 16 KiB.
//
// Seeds under corpus/leaf_metrics_ingest_fuzz/ are the leaf's golden metrics
// and trace vectors under each IngestRequest::signal, structured inputs,
// payloads of several ResourceMetrics, and truncations of each.
//
// Repro:
//   ./build-fuzz/tests/fuzz/leaf_metrics_ingest_fuzz <crash_file>

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_span_processor.hpp"
#include "mocks/mock_sampler.hpp"
#include "sdk/leaf_metrics.hpp"
#include "sdk/leaf_metrics_queue.hpp"
#include "sdk/leaf_receiver.hpp"
#include "sdk/leaf_resource.hpp"
#include "wire/encoder/otlp_encoder.hpp"
#include "wire/encoder/otlp_metrics_decoder.hpp"
#include "wire/encoder/otlp_trace_decoder.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mts = microtel::sdk;
namespace mtm = microtel::testing;
namespace mtw = microtel::wire;

namespace
{

constexpr std::array<std::string_view, 4> kLeafIds{"", "can0:0x1a4", "boiler-7", "x"};
constexpr unsigned kLeafIdMask = 0x03U;
constexpr unsigned kModeShift = 2U;
constexpr unsigned kModeMask = 0x03U;
constexpr unsigned kRejectBit = 0x10U;
constexpr unsigned kUnixDefaultBit = 0x20U;
constexpr unsigned kSignalMask = 0x03U;
constexpr unsigned kStructuredBit = 0x04U;
// Small enough that the fuzzer reaches the size limits.
constexpr std::uint32_t kMaxPayloadBytes = 4096;
constexpr std::uint32_t kMaxSpans = 16;
constexpr std::uint32_t kMaxPoints = 16;
// Below kMaxPoints, so the queue refuses some payloads whole.
constexpr std::uint32_t kQueuedPoints = 12;
// The decode arena cap the receiver must pass for kMaxPayloadBytes.
constexpr std::size_t kArenaCap = (std::size_t{16} * kMaxPayloadBytes) + (std::size_t{16} * 1024U);
// Names that never decode as the other request type: a two-byte metric name
// is never a 16-byte trace id, and a span name starting with a byte whose
// wire type is 7 (invalid) never parses as the Gauge a metric's field 5 is.
constexpr std::array<std::string_view, 3> kMetricNames{"m0", "m1", "m2"};
constexpr std::array<std::string_view, 3> kSpanNames{"op", "go", "work"};
constexpr std::size_t kMaxItems = 6;
constexpr std::size_t kMaxBounds = 4;
constexpr std::size_t kMaxMoreResourceMetrics = 2;

void Require(bool condition)
{
    if (!condition)
    {
        std::abort();
    }
}

mt::LeafReceiverOptions OptionsFor(unsigned selector)
{
    const unsigned mode_bits = (selector >> kModeShift) & kModeMask;
    const std::optional<mt::LeafTimeMode> mode =
        mode_bits == 0 ? std::nullopt : std::optional{static_cast<mt::LeafTimeMode>(mode_bits - 1)};
    mt::LeafReceiverOptions options;
    options.max_payload_bytes = kMaxPayloadBytes;
    options.max_spans_per_payload = kMaxSpans;
    options.max_metric_points_per_payload = kMaxPoints;
    options.unknown_leaf = (selector & kRejectBit) != 0 ? mt::UnknownLeafPolicy::Reject
                                                        : mt::UnknownLeafPolicy::Accept;
    if ((selector & kUnixDefaultBit) != 0)
    {
        options.default_time_mode = mt::LeafTimeMode::Unix;
    }
    for (const std::string_view id : {kLeafIds[1], kLeafIds[2]})
    {
        options.leaves.emplace_back(std::string{id},
                                    mt::LeafConfig{.time_mode = mode, .resource = {}});
    }
    return options;
}

mt::LeafSignal SignalFor(unsigned envelope)
{
    constexpr std::array<mt::LeafSignal, 4> kSignals{mt::LeafSignal::Traces,
                                                     mt::LeafSignal::Metrics,
                                                     mt::LeafSignal::Logs,
                                                     mt::LeafSignal::Metrics};
    return kSignals.at(envelope & kSignalMask);
}

/// Reads the structured part of an input a byte at a time; past its end every
/// read is 0, so any input describes some request.
class ByteReader
{
public:
    explicit ByteReader(std::span<const std::uint8_t> bytes) noexcept : m_bytes(bytes) {}

    [[nodiscard]] bool Bool() noexcept
    {
        return (Next() & 1U) != 0;
    }

    /// A value in `[lo, hi]`, from eight bytes.
    template <typename T>
    [[nodiscard]] T InRange(T lo, T hi) noexcept
    {
        constexpr int kBytes = 8;
        constexpr unsigned kByteBits = 8;
        std::uint64_t raw = 0;
        for (int i = 0; i < kBytes; ++i)
        {
            raw = (raw << kByteBits) | Next();
        }
        const auto span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo) + 1;
        return static_cast<T>(static_cast<std::uint64_t>(lo) + (span == 0 ? raw : raw % span));
    }

private:
    [[nodiscard]] std::uint8_t Next() noexcept
    {
        return m_pos < m_bytes.size() ? m_bytes[m_pos++] : 0;
    }

    std::span<const std::uint8_t> m_bytes;
    std::size_t m_pos = 0;
};

// ---------------------------------------------------------------------------
// Structured requests
// ---------------------------------------------------------------------------

/// What a structured input built.
struct Built
{
    std::vector<std::byte> bytes;
    bool metrics_request = false;
    /// The span or point count, so an empty request (whose type no decode can
    /// tell) is known.
    std::size_t items = 0;
    /// The declared `microtel.leaf.signal`, if a header carries one; the last,
    /// for a request of several ResourceMetrics.
    std::optional<std::int64_t> declared_signal;
};

std::optional<std::int64_t> MaybeInt(ByteReader& fdp, std::int64_t lo, std::int64_t hi)
{
    if (!fdp.Bool())
    {
        return std::nullopt;
    }
    return fdp.InRange<std::int64_t>(lo, hi);
}

void Put(std::vector<mt::KeyValue>& attrs, std::string_view key, std::optional<std::int64_t> v)
{
    if (v.has_value())
    {
        attrs.push_back({.key = std::string{key}, .value = *v});
    }
}

/// A Resource with a leaf header whose every key is chosen on its own, or
/// with none at all (a full node's).
std::vector<mt::KeyValue> FuzzedResource(ByteReader& fdp, Built& built)
{
    std::vector<mt::KeyValue> attrs{{.key = "service.name", .value = std::string{"fuzz"}}};
    if (!fdp.Bool())
    {
        return attrs;
    }
    constexpr std::int64_t kTime = 1'000'000'000'000;
    Put(attrs, "microtel.leaf.proto", MaybeInt(fdp, 0, 3));
    const auto signal = MaybeInt(fdp, 0, 3);
    built.declared_signal = signal.has_value() ? signal : built.declared_signal;
    Put(attrs, "microtel.leaf.signal", signal);
    Put(attrs, "microtel.leaf.seq", MaybeInt(fdp, -1, 100));
    Put(attrs, "microtel.leaf.time_mode", MaybeInt(fdp, 0, 3));
    Put(attrs, "microtel.leaf.encode_time", MaybeInt(fdp, 0, kTime));
    Put(attrs, "microtel.leaf.sync_age", MaybeInt(fdp, -1, kTime));
    Put(attrs, "microtel.leaf.boot_id", MaybeInt(fdp, 0, 3));
    Put(attrs, "microtel.leaf.dropped_measurements", MaybeInt(fdp, 0, 5));
    return attrs;
}

std::chrono::system_clock::time_point FuzzedTime(ByteReader& fdp)
{
    constexpr std::int64_t kMaxNs = 2'000'000'000'000;
    return std::chrono::system_clock::time_point{
        std::chrono::nanoseconds{fdp.InRange<std::int64_t>(0, kMaxNs)}};
}

mti::AggregationTemporality FuzzedTemporality(ByteReader& fdp)
{
    return fdp.Bool() ? mti::AggregationTemporality::Cumulative
                      : mti::AggregationTemporality::Delta;
}

mti::MetricData FuzzedData(ByteReader& fdp, std::size_t points)
{
    const auto start = FuzzedTime(fdp);
    const auto time = FuzzedTime(fdp);
    const mti::NumberPoint number{.attributes = {},
                                  .start_time = start,
                                  .time = time,
                                  .value = std::int64_t{1},
                                  .exemplars = {}};
    switch (fdp.InRange<int>(0, 3))
    {
        case 0:
            return mti::SumData{.temporality = FuzzedTemporality(fdp),
                                .is_monotonic = fdp.Bool(),
                                .points = std::vector<mti::NumberPoint>(points, number)};
        case 1:
            return mti::GaugeData{.points = std::vector<mti::NumberPoint>(points, number)};
        case 2:
        {
            mti::HistogramPoint h;
            h.start_time = start;
            h.time = time;
            h.explicit_bounds.assign(fdp.InRange<std::size_t>(0, kMaxBounds), 1.0);
            h.bucket_counts.assign(fdp.InRange<std::size_t>(0, kMaxBounds + 1), 0);
            return mti::HistogramData{.temporality = FuzzedTemporality(fdp),
                                      .points = std::vector<mti::HistogramPoint>(points, h)};
        }
        default:
        {
            mti::ExponentialHistogramPoint e;
            e.start_time = start;
            e.time = time;
            return mti::ExponentialHistogramData{
                .temporality = FuzzedTemporality(fdp),
                .points = std::vector<mti::ExponentialHistogramPoint>(points, e)};
        }
    }
}

std::vector<std::byte> ToBytes(const mti::EncodedPayload& p)
{
    return {p.Bytes().begin(), p.Bytes().end()};
}

/// Add one ResourceMetrics to @p built's request: joined by concatenation, as
/// the exporter joins them. @return false when it has no metric: the encoder
/// then writes nothing, its Resource included.
bool AddResourceMetrics(ByteReader& fdp,
                        const std::shared_ptr<const mt::Resource>& resource,
                        Built& built)
{
    std::vector<mti::MetricRecord> metrics;
    const auto n = fdp.InRange<std::size_t>(0, kMetricNames.size());
    for (std::size_t i = 0; i < n; ++i)
    {
        const auto points = fdp.InRange<std::size_t>(0, kMaxItems);
        built.items += points;
        metrics.push_back(mti::MetricRecord{.name = std::string{kMetricNames.at(i)},
                                            .description = "",
                                            .unit = "",
                                            .data = FuzzedData(fdp, points)});
    }
    mtw::OtlpEncoder encoder;
    const auto bytes = ToBytes(encoder.Encode(mti::MetricBatchHandle{
        std::move(metrics), resource, mti::InstrumentationScope{.name = "leaf"}}));
    built.bytes.insert(built.bytes.end(), bytes.begin(), bytes.end());
    return !bytes.empty();
}

Built BuildMetrics(ByteReader& fdp,
                   const std::shared_ptr<const mt::Resource>& resource,
                   Built built)
{
    built.metrics_request = true;
    if (!AddResourceMetrics(fdp, resource, built))
    {
        built.declared_signal.reset();
    }
    // Read last, so an input that ends here is the one ResourceMetrics.
    const auto more = fdp.InRange<std::size_t>(0, kMaxMoreResourceMetrics);
    for (std::size_t i = 0; i < more; ++i)
    {
        const auto declared = built.declared_signal;
        const auto next = std::make_shared<const mt::Resource>(FuzzedResource(fdp, built));
        if (!AddResourceMetrics(fdp, next, built))
        {
            built.declared_signal = declared;
        }
    }
    return built;
}

Built BuildTraces(ByteReader& fdp, const std::shared_ptr<const mt::Resource>& resource, Built built)
{
    std::vector<mti::SpanRecord> spans;
    built.items = fdp.InRange<std::size_t>(0, kMaxItems);
    for (std::size_t i = 0; i < built.items; ++i)
    {
        mti::SpanRecord span;
        mt::TraceId::Bytes t{};
        t.fill(static_cast<std::uint8_t>(i + 1));
        mt::SpanId::Bytes s{};
        s.fill(static_cast<std::uint8_t>(i + 1));
        span.context = mt::SpanContext{.trace_id = mt::TraceId{t}, .span_id = mt::SpanId{s}};
        span.name = std::string{kSpanNames.at(i % kSpanNames.size())};
        span.start_time = FuzzedTime(fdp);
        span.end_time = FuzzedTime(fdp);
        spans.push_back(std::move(span));
    }
    mtw::OtlpEncoder encoder;
    built.bytes = ToBytes(encoder.Encode(
        mti::BatchHandle{std::move(spans), resource, mti::InstrumentationScope{.name = "leaf"}}));
    return built;
}

Built BuildRequest(std::span<const std::uint8_t> input)
{
    ByteReader fdp{input};
    Built built;
    const bool metrics = fdp.Bool();
    const auto resource = std::make_shared<const mt::Resource>(FuzzedResource(fdp, built));
    return metrics ? BuildMetrics(fdp, resource, std::move(built))
                   : BuildTraces(fdp, resource, std::move(built));
}

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------

std::uint64_t Drops(const mtm::FakeDiagnosticsSink& sink, mt::DropReason reason)
{
    return sink.drop_counters.at(static_cast<std::size_t>(reason));
}

void CheckRejected(const mt::IngestResult& r, const mtm::FakeDiagnosticsSink& sink)
{
    Require(r.spans_accepted == 0 && r.spans_sampled_out == 0 && r.spans_dropped == 0);
    Require(r.metric_points_accepted == 0 && r.metric_points_dropped == 0);
    const std::uint64_t malformed = Drops(sink, mt::DropReason::LeafPayloadMalformed);
    const std::uint64_t too_large = Drops(sink, mt::DropReason::LeafPayloadTooLarge);
    const std::uint64_t unknown = Drops(sink, mt::DropReason::LeafUnknown);
    Require(malformed + too_large + unknown == 1);
    Require((r.status == mt::IngestStatus::Malformed) == (malformed == 1));
    Require((r.status == mt::IngestStatus::TooLarge) == (too_large == 1));
    Require((r.status == mt::IngestStatus::UnknownLeaf) == (unknown == 1));
}

/// Points, Summary's and sum-less ones included, an independent decode finds
/// in an accepted payload; its ResourceMetrics are checked too.
std::optional<std::uint64_t> DecodedPoints(std::span<const std::byte> payload)
{
    const mtw::OtlpMetricsDecoder decoder;
    const auto decoded = decoder.Decode(payload,
                                        mti::MetricsDecodeLimits{.max_points = kMaxPoints,
                                                                 .max_depth = 16,
                                                                 .max_arena_bytes = 1U << 24U});
    if (!decoded.has_value())
    {
        return std::nullopt;
    }
    Require(!decoded->empty());
    std::uint64_t n = 0;
    for (const auto& rm : *decoded)
    {
        Require(decoded->size() == 1 || !mts::ReadWireInfo(rm.resource).declared);
        n += rm.summary_points + rm.points_without_sum + mts::DecodedPoints(rm);
    }
    return n;
}

/// The points of @p m, after checking each has `start <= time`.
std::uint64_t CheckPoints(const mti::MetricRecord& m)
{
    return std::visit(
        [](const auto& data)
        {
            for (const auto& p : data.points)
            {
                Require(p.start_time <= p.time);
            }
            Require(!data.points.empty());
            return static_cast<std::uint64_t>(data.points.size());
        },
        m.data);
}

/// One collection: every handle checked; @return the points it carried.
std::uint64_t DrainAndCheck(mts::LeafMetricsQueue& queue)
{
    std::vector<mti::MetricBatchHandle> handles;
    queue.DrainInto(handles);
    std::uint64_t points = 0;
    for (const auto& handle : handles)
    {
        for (const auto& kv : handle.ResourceRef().Attributes())
        {
            Require(!kv.key.starts_with("microtel.leaf."));
        }
        for (const auto& metric : handle.Metrics())
        {
            points += CheckPoints(metric);
        }
    }
    Require(queue.Points() == 0);
    return points;
}

void CheckAcceptedMetrics(const mt::IngestResult& r,
                          std::span<const std::byte> payload,
                          mts::LeafMetricsQueue& queue,
                          const mtm::FakeDiagnosticsSink& diagnostics)
{
    const auto decoded = DecodedPoints(payload);
    Require(decoded.has_value());
    Require(std::uint64_t{r.metric_points_accepted} + r.metric_points_dropped ==
            decoded.value_or(0));
    Require(r.spans_accepted == 0 && r.spans_sampled_out == 0 && r.spans_dropped == 0);
    Require(DrainAndCheck(queue) == r.metric_points_accepted);
    Require(Drops(diagnostics, mt::DropReason::QueueFull) <= r.metric_points_dropped);
}

void CheckAccepted(const mt::IngestResult& r,
                   mt::LeafSignal signal,
                   std::span<const std::byte> payload,
                   mts::LeafMetricsQueue& queue,
                   const mtm::FakeDiagnosticsSink& diagnostics)
{
    if (signal == mt::LeafSignal::Metrics)
    {
        CheckAcceptedMetrics(r, payload, queue, diagnostics);
        return;
    }
    Require(r.metric_points_accepted == 0 && r.metric_points_dropped == 0);
    Require(DrainAndCheck(queue) == 0);
}

/// Properties 2 and 3: the envelope's three parts agree on every accepted
/// payload.
void CheckEnvelope(mt::LeafSignal signal, const std::optional<Built>& built, bool accepted)
{
    if (!accepted || !built.has_value())
    {
        return;
    }
    if (built->declared_signal.has_value())
    {
        // A trace payload declares no signal; a metrics one declares 1.
        Require(signal == mt::LeafSignal::Metrics && *built->declared_signal == 1);
    }
    if (built->items > 0)
    {
        Require(built->metrics_request == (signal == mt::LeafSignal::Metrics));
    }
}

/// What the receiver borrows, and what the checks read after the call.
struct Rig
{
    mtw::DecodeArenaStats trace_arena;
    mtw::DecodeArenaStats metrics_arena;
    mtm::FakeSpanProcessor processor;
    mtm::FakeDiagnosticsSink diagnostics;
    mtm::MockSampler sampler;
    mts::LeafMetricsQueue metrics_queue{
        mts::LeafMetricsQueueLimits{.max_points = kQueuedPoints, .max_leaves = 4}, &diagnostics};
};

std::unique_ptr<mts::SdkLeafReceiver> MakeReceiver(unsigned selector, Rig& rig)
{
    return std::make_unique<mts::SdkLeafReceiver>(
        OptionsFor(selector),
        mts::LeafReceiverDeps{
            .owner = nullptr,
            .sampler = &rig.sampler,
            .processor = &rig.processor,
            .batch_processor = nullptr,
            .diagnostics = &rig.diagnostics,
            .decoder = std::make_unique<mtw::OtlpTraceDecoder>(&rig.trace_arena),
            .span_limits = {},
            .clock = nullptr,
            .steady_clock = nullptr,
            .metrics_decoder = std::make_unique<mtw::OtlpMetricsDecoder>(&rig.metrics_arena),
            .metrics_sink = &rig.metrics_queue,
        });
}

/// The payload of an input: built from its description, or taken as is.
std::span<const std::byte> PayloadOf(unsigned envelope,
                                     std::span<const std::uint8_t> rest,
                                     std::optional<Built>& built)
{
    if ((envelope & kStructuredBit) == 0)
    {
        // libFuzzer hands over bytes as uint8_t; the receiver takes std::byte.
        return std::as_bytes(rest);
    }
    built = BuildRequest(rest);
    return built->bytes;
}

void CheckArenas(const mtw::DecodeArenaStats& traces, const mtw::DecodeArenaStats& metrics)
{
    for (const auto& arena : {traces, metrics})
    {
        if (arena.cap != 0)
        {
            Require(arena.cap == kArenaCap);
            Require(arena.used <= arena.cap);
        }
    }
}

void CheckStatus(const mt::IngestResult& r,
                 mt::LeafSignal signal,
                 std::span<const std::byte> payload,
                 const mtm::FakeDiagnosticsSink& diagnostics,
                 mts::LeafMetricsQueue& queue)
{
    switch (r.status)
    {
        case mt::IngestStatus::Accepted:
        case mt::IngestStatus::PartiallyAccepted:
            CheckAccepted(r, signal, payload, queue, diagnostics);
            break;
        case mt::IngestStatus::Malformed:
        case mt::IngestStatus::TooLarge:
        case mt::IngestStatus::UnknownLeaf:
            CheckRejected(r, diagnostics);
            break;
        case mt::IngestStatus::OutOfMemory:
        case mt::IngestStatus::Disabled:
            break;
        case mt::IngestStatus::ShutDown:
            Require(false);  // a live, running receiver never answers this
            break;
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    constexpr std::size_t kHeader = 2;
    if (size < kHeader)
    {
        return 0;
    }
    const unsigned selector = data[0];
    const unsigned envelope = data[1];
    const mt::LeafSignal signal = SignalFor(envelope);
    std::optional<Built> built;
    const std::span<const std::byte> payload =
        PayloadOf(envelope, std::span<const std::uint8_t>{data + kHeader, size - kHeader}, built);

    Rig rig;
    const auto receiver = MakeReceiver(selector, rig);
    const auto r =
        receiver->Ingest(mt::IngestRequest{.leaf_id = kLeafIds.at(selector & kLeafIdMask),
                                           .payload = payload,
                                           .received_at = std::nullopt,
                                           .signal = signal});
    CheckArenas(rig.trace_arena, rig.metrics_arena);
    // Property 1.
    Require((r.status == mt::IngestStatus::Disabled) == (signal == mt::LeafSignal::Logs));
    CheckEnvelope(signal,
                  built,
                  r.status == mt::IngestStatus::Accepted ||
                      r.status == mt::IngestStatus::PartiallyAccepted);
    CheckStatus(r, signal, payload, rig.diagnostics, rig.metrics_queue);
    return 0;
}
