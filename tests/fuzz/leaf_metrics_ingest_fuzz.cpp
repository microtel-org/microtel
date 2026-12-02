// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

// Fuzz harness for the concentrator's metrics ingest and its envelope check —
// docs/leaf-metrics-logs-design.md §4.1, §4.3, §6 ("the new fuzz targets
// mutate the signal key and the request type independently"); ICP 0050.
//
// Drives `SdkLeafReceiver::Ingest` with the real upb trace and metrics
// decoders, a recording span processor and a recording metrics sink. Byte 0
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
// absent or any of 0-3), the points or spans, and their shapes. The names it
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
//      an independent decode finds, Summary's included; every batch the sink
//      was offered carries a Resource with no `microtel.leaf.*` key and has
//      `start <= time` on every point.
//   6. Each decode arena stayed within its cap, and the cap was
//      16 x max_payload_bytes + 16 KiB.
//
// Seeds under corpus/leaf_metrics_ingest_fuzz/ are the leaf's golden metrics
// and trace vectors under each IngestRequest::signal, structured inputs, and
// truncations of each.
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
#include "mocks/mock_leaf_metrics_sink.hpp"
#include "mocks/mock_sampler.hpp"
#include "sdk/leaf_receiver.hpp"
#include "wire/encoder/otlp_encoder.hpp"
#include "wire/encoder/otlp_metrics_decoder.hpp"
#include "wire/encoder/otlp_trace_decoder.hpp"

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

#include <fuzzer/FuzzedDataProvider.h>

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
// The decode arena cap the receiver must pass for kMaxPayloadBytes.
constexpr std::size_t kArenaCap = (std::size_t{16} * kMaxPayloadBytes) + (std::size_t{16} * 1024U);
// Names that never decode as the other request type: a two-byte metric name
// is never a 16-byte trace id, and a span name starting with a byte whose
// wire type is 7 (invalid) never parses as the Gauge a metric's field 5 is.
constexpr std::array<std::string_view, 3> kMetricNames{"m0", "m1", "m2"};
constexpr std::array<std::string_view, 3> kSpanNames{"op", "go", "work"};
constexpr std::size_t kMaxItems = 6;
constexpr std::size_t kMaxBounds = 4;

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
    switch (envelope & kSignalMask)
    {
        case 0:
            return mt::LeafSignal::Traces;
        case 2:
            return mt::LeafSignal::Logs;
        default:
            return mt::LeafSignal::Metrics;
    }
}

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
    /// The declared `microtel.leaf.signal`, if the header carries one.
    std::optional<std::int64_t> declared_signal;
};

std::optional<std::int64_t> MaybeInt(FuzzedDataProvider& fdp, std::int64_t lo, std::int64_t hi)
{
    if (!fdp.ConsumeBool())
    {
        return std::nullopt;
    }
    return fdp.ConsumeIntegralInRange<std::int64_t>(lo, hi);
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
std::vector<mt::KeyValue> FuzzedResource(FuzzedDataProvider& fdp, Built& built)
{
    std::vector<mt::KeyValue> attrs{{.key = "service.name", .value = std::string{"fuzz"}}};
    if (!fdp.ConsumeBool())
    {
        return attrs;
    }
    constexpr std::int64_t kTime = 1'000'000'000'000;
    Put(attrs, "microtel.leaf.proto", MaybeInt(fdp, 0, 3));
    built.declared_signal = MaybeInt(fdp, 0, 3);
    Put(attrs, "microtel.leaf.signal", built.declared_signal);
    Put(attrs, "microtel.leaf.seq", MaybeInt(fdp, -1, 100));
    Put(attrs, "microtel.leaf.time_mode", MaybeInt(fdp, 0, 3));
    Put(attrs, "microtel.leaf.encode_time", MaybeInt(fdp, 0, kTime));
    Put(attrs, "microtel.leaf.sync_age", MaybeInt(fdp, -1, kTime));
    Put(attrs, "microtel.leaf.boot_id", MaybeInt(fdp, 0, 3));
    Put(attrs, "microtel.leaf.dropped_measurements", MaybeInt(fdp, 0, 5));
    return attrs;
}

std::chrono::system_clock::time_point FuzzedTime(FuzzedDataProvider& fdp)
{
    constexpr std::int64_t kMaxNs = 2'000'000'000'000;
    return std::chrono::system_clock::time_point{
        std::chrono::nanoseconds{fdp.ConsumeIntegralInRange<std::int64_t>(0, kMaxNs)}};
}

mti::AggregationTemporality FuzzedTemporality(FuzzedDataProvider& fdp)
{
    return fdp.ConsumeBool() ? mti::AggregationTemporality::Cumulative
                             : mti::AggregationTemporality::Delta;
}

mti::MetricData FuzzedData(FuzzedDataProvider& fdp, std::size_t points)
{
    const auto start = FuzzedTime(fdp);
    const auto time = FuzzedTime(fdp);
    const mti::NumberPoint number{.attributes = {},
                                  .start_time = start,
                                  .time = time,
                                  .value = std::int64_t{1},
                                  .exemplars = {}};
    switch (fdp.ConsumeIntegralInRange<int>(0, 3))
    {
        case 0:
            return mti::SumData{.temporality = FuzzedTemporality(fdp),
                                .is_monotonic = fdp.ConsumeBool(),
                                .points = std::vector<mti::NumberPoint>(points, number)};
        case 1:
            return mti::GaugeData{.points = std::vector<mti::NumberPoint>(points, number)};
        case 2:
        {
            mti::HistogramPoint h;
            h.start_time = start;
            h.time = time;
            h.explicit_bounds.assign(fdp.ConsumeIntegralInRange<std::size_t>(0, kMaxBounds), 1.0);
            h.bucket_counts.assign(fdp.ConsumeIntegralInRange<std::size_t>(0, kMaxBounds + 1), 0);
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

Built BuildMetrics(FuzzedDataProvider& fdp,
                   std::shared_ptr<const mt::Resource> resource,
                   Built built)
{
    std::vector<mti::MetricRecord> metrics;
    const auto n = fdp.ConsumeIntegralInRange<std::size_t>(0, kMetricNames.size());
    for (std::size_t i = 0; i < n; ++i)
    {
        const auto points = fdp.ConsumeIntegralInRange<std::size_t>(0, kMaxItems);
        built.items += points;
        metrics.push_back(mti::MetricRecord{.name = std::string{kMetricNames.at(i)},
                                            .description = "",
                                            .unit = "",
                                            .data = FuzzedData(fdp, points)});
    }
    mtw::OtlpEncoder encoder;
    built.bytes = ToBytes(encoder.Encode(mti::MetricBatchHandle{
        std::move(metrics), std::move(resource), mti::InstrumentationScope{.name = "leaf"}}));
    built.metrics_request = true;
    return built;
}

Built BuildTraces(FuzzedDataProvider& fdp,
                  std::shared_ptr<const mt::Resource> resource,
                  Built built)
{
    std::vector<mti::SpanRecord> spans;
    built.items = fdp.ConsumeIntegralInRange<std::size_t>(0, kMaxItems);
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
    built.bytes = ToBytes(encoder.Encode(mti::BatchHandle{
        std::move(spans), std::move(resource), mti::InstrumentationScope{.name = "leaf"}}));
    return built;
}

Built BuildRequest(std::span<const std::uint8_t> input)
{
    FuzzedDataProvider fdp{input.data(), input.size()};
    Built built;
    const bool metrics = fdp.ConsumeBool();
    auto resource = std::make_shared<const mt::Resource>(FuzzedResource(fdp, built));
    return metrics ? BuildMetrics(fdp, std::move(resource), std::move(built))
                   : BuildTraces(fdp, std::move(resource), std::move(built));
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

/// Points, Summary's included, an independent decode finds.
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
    std::uint64_t n = 0;
    for (const auto& rm : *decoded)
    {
        n += rm.summary_points;
        for (const auto& scope : rm.scopes)
        {
            for (const auto& m : scope.metrics)
            {
                std::visit([&n](const auto& data) { n += data.points.size(); }, m.data);
            }
        }
    }
    return n;
}

void CheckBatch(const mts::LeafMetricsBatch& batch)
{
    Require(batch.resource != nullptr);
    for (const auto& kv : batch.resource->Attributes())
    {
        Require(!kv.key.starts_with("microtel.leaf."));
    }
    for (const auto& scope : batch.scopes)
    {
        for (const auto& m : scope.metrics)
        {
            std::visit(
                [](const auto& data)
                {
                    for (const auto& p : data.points)
                    {
                        Require(p.start_time <= p.time);
                    }
                },
                m.data);
        }
    }
}

void CheckAcceptedMetrics(const mt::IngestResult& r,
                          std::span<const std::byte> payload,
                          const mtm::MockLeafMetricsSink& sink)
{
    const auto decoded = DecodedPoints(payload);
    Require(decoded.has_value());
    Require(std::uint64_t{r.metric_points_accepted} + r.metric_points_dropped ==
            decoded.value_or(0));
    Require(r.spans_accepted == 0 && r.spans_sampled_out == 0 && r.spans_dropped == 0);
    for (const auto& batch : sink.offered)
    {
        CheckBatch(batch);
    }
}

void CheckAccepted(const mt::IngestResult& r,
                   mt::LeafSignal signal,
                   std::span<const std::byte> payload,
                   const mtm::MockLeafMetricsSink& sink)
{
    if (signal == mt::LeafSignal::Metrics)
    {
        CheckAcceptedMetrics(r, payload, sink);
        return;
    }
    Require(r.metric_points_accepted == 0 && r.metric_points_dropped == 0);
    Require(sink.offered.empty());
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
    const std::span<const std::uint8_t> rest{data + kHeader, size - kHeader};

    std::optional<Built> built;
    std::span<const std::byte> payload;
    if ((envelope & kStructuredBit) != 0)
    {
        built = BuildRequest(rest);
        payload = built->bytes;
    }
    else
    {
        // libFuzzer hands over bytes as uint8_t; the receiver takes std::byte.
        payload = std::as_bytes(rest);
    }

    mtw::OtlpTraceDecoder::ArenaStats trace_arena;
    mtw::OtlpMetricsDecoder::ArenaStats metrics_arena;
    mtm::FakeSpanProcessor processor;
    mtm::FakeDiagnosticsSink diagnostics;
    mtm::MockSampler sampler;
    mtm::MockLeafMetricsSink metrics_sink;
    mts::SdkLeafReceiver receiver{
        OptionsFor(selector),
        mts::LeafReceiverDeps{
            .owner = nullptr,
            .sampler = &sampler,
            .processor = &processor,
            .batch_processor = nullptr,
            .diagnostics = &diagnostics,
            .decoder = std::make_unique<mtw::OtlpTraceDecoder>(&trace_arena),
            .span_limits = {},
            .clock = nullptr,
            .steady_clock = nullptr,
            .metrics_decoder = std::make_unique<mtw::OtlpMetricsDecoder>(&metrics_arena),
            .metrics_sink = &metrics_sink,
        }};

    const auto r = receiver.Ingest(mt::IngestRequest{.leaf_id = kLeafIds.at(selector & kLeafIdMask),
                                                     .payload = payload,
                                                     .received_at = std::nullopt,
                                                     .signal = signal});
    for (const auto& arena : {trace_arena, metrics_arena})
    {
        if (arena.cap != 0)
        {
            Require(arena.cap == kArenaCap);
            Require(arena.used <= arena.cap);
        }
    }

    // Property 1.
    Require((r.status == mt::IngestStatus::Disabled) == (signal == mt::LeafSignal::Logs));
    const bool accepted =
        r.status == mt::IngestStatus::Accepted || r.status == mt::IngestStatus::PartiallyAccepted;
    CheckEnvelope(signal, built, accepted);
    switch (r.status)
    {
        case mt::IngestStatus::Accepted:
        case mt::IngestStatus::PartiallyAccepted:
            CheckAccepted(r, signal, payload, metrics_sink);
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
    return 0;
}
