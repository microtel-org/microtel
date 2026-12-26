// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// libFuzzer harness for the concentrator's logs ingest and its envelope check
// (docs/leaf-metrics-logs-design.md §4.1, §4.3, §6; ICP 0050): SdkLeafReceiver
// with the upb decoder of every signal, handed arbitrary bytes.
//
// Byte 0 is a configuration byte, as in leaf_ingest_fuzz: the transport leaf
// id, the per-leaf time mode, unknown_leaf = reject, and default_time_mode =
// unix. Byte 1 picks IngestRequest::signal (bits 0-1) and whether the rest is
// taken as raw payload bytes or as the description of a structured request
// (bit 2). A structured request is a logs, metrics or trace request, chosen by
// its own data, with every reserved key chosen on its own: signal, contract
// version, sequence number, time keys, drop counts. So IngestRequest::signal,
// `microtel.leaf.signal` and the request type vary independently.
//
// Beyond the standing invariants in tests/fuzz/README.md it asserts, for
// every input:
//
//   1. A payload whose leaf header declares a signal other than
//      IngestRequest::signal is never accepted.
//   2. A structured request that is not a logs request and declares nothing
//      is never accepted as logs. (A leaf's Gauge whose bytes are valid UTF-8
//      does decode as a string body, so a forged `microtel.leaf.signal` is not
//      covered.) A logs request is never accepted as traces, nor yields a
//      point as metrics.
//   3. A rejected payload reports every count as zero, hands nothing on, and
//      moves exactly one of leaf_payload_malformed, leaf_payload_too_large and
//      leaf_unknown, by one, the one its status names.
//   4. An accepted logs payload's two record counts add up to the records an
//      independent decode finds, skipped ones included, and the processor got
//      exactly the accepted ones: each under a Resource with no
//      `microtel.leaf.*` key, within the attribute limit, and, from a leaf,
//      with a string body.
//   5. The same payload again, from a boot its leaf names, is a duplicate: it
//      hands nothing on and loses nothing.
//   6. Each decode arena stayed within its cap, and the cap was the
//      receiver's for that signal.
//
// Seeds under corpus/leaf_logs_ingest_fuzz/ are the leaf's golden logs vectors
// under each IngestRequest::signal, a metrics and a trace one as logs, a full
// node's structured body, structured inputs, and truncations.
//
// Repro:
//   ./build-fuzz/tests/fuzz/leaf_logs_ingest_fuzz <crash_file>

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_leaf_log_processor.hpp"
#include "fakes/fake_span_processor.hpp"
#include "mocks/mock_leaf_metrics_sink.hpp"
#include "mocks/mock_sampler.hpp"
#include "sdk/leaf_logs.hpp"
#include "sdk/leaf_receiver.hpp"
#include "wire/encoder/otlp_encoder.hpp"
#include "wire/encoder/otlp_logs_decoder.hpp"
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
constexpr std::uint32_t kMaxItemsPerPayload = 16;
constexpr std::size_t kMaxAttributes = 4;
// The trace and metrics decode arena cap for kMaxPayloadBytes.
constexpr std::size_t kSharedArenaCap =
    (std::size_t{16} * kMaxPayloadBytes) + (std::size_t{16} * 1024U);
// Bodies that never decode as a Gauge's data points: a string starting with a
// byte whose wire type is 7 is no protobuf message.
constexpr std::array<std::string_view, 3> kBodies{"open", "gone", "wet"};
constexpr std::size_t kMaxItems = 6;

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
    options.max_spans_per_payload = kMaxItemsPerPayload;
    options.max_metric_points_per_payload = kMaxItemsPerPayload;
    options.max_log_records_per_payload = kMaxItemsPerPayload;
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
                                                     mt::LeafSignal::Logs};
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

    /// A value in `[0, count)`, from one byte.
    [[nodiscard]] std::size_t Below(std::size_t count) noexcept
    {
        return Next() % count;
    }

    /// A value in `[lo, hi]`, from eight bytes.
    [[nodiscard]] std::int64_t InRange(std::int64_t lo, std::int64_t hi) noexcept
    {
        constexpr int kBytes = 8;
        constexpr unsigned kByteBits = 8;
        std::uint64_t raw = 0;
        for (int i = 0; i < kBytes; ++i)
        {
            raw = (raw << kByteBits) | Next();
        }
        const std::uint64_t span = static_cast<std::uint64_t>(hi - lo) + 1;
        return lo + static_cast<std::int64_t>(raw % span);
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
    mt::LeafSignal type = mt::LeafSignal::Logs;
    std::size_t items = 0;  ///< spans, metrics or records
    bool declared = false;  ///< carries a leaf header
    /// The declared `microtel.leaf.signal`, if the header carries one.
    std::optional<std::int64_t> declared_signal;
    std::optional<std::int64_t> boot_id;
};

std::optional<std::int64_t> MaybeInt(ByteReader& in, std::int64_t lo, std::int64_t hi)
{
    if (!in.Bool())
    {
        return std::nullopt;
    }
    return in.InRange(lo, hi);
}

/// A Resource with a leaf header whose every key is chosen on its own, or
/// with none at all (a full node's).
std::vector<mt::KeyValue> FuzzedResource(ByteReader& in, Built& built)
{
    std::vector<mt::KeyValue> attrs{{.key = "service.name", .value = std::string{"fuzz"}}};
    built.declared = in.Bool();
    if (!built.declared)
    {
        return attrs;
    }
    constexpr std::int64_t kTime = 1'000'000'000'000;
    attrs.push_back({.key = "microtel.leaf.proto", .value = in.InRange(1, 2)});
    built.declared_signal = MaybeInt(in, 0, 3);
    const auto put = [&attrs](std::string_view key, std::optional<std::int64_t> v)
    {
        if (v.has_value())
        {
            attrs.push_back({.key = std::string{key}, .value = *v});
        }
    };
    put("microtel.leaf.signal", built.declared_signal);
    put("microtel.leaf.seq", MaybeInt(in, -1, 100));
    put("microtel.leaf.time_mode", MaybeInt(in, 0, 3));
    put("microtel.leaf.encode_time", MaybeInt(in, 0, kTime));
    put("microtel.leaf.sync_age", MaybeInt(in, -1, kTime));
    built.boot_id = MaybeInt(in, 0, 3);
    put("microtel.leaf.boot_id", built.boot_id);
    put("microtel.leaf.dropped_logs", MaybeInt(in, -1, 5));
    put("microtel.leaf.truncated_bodies", MaybeInt(in, -1, 5));
    return attrs;
}

std::chrono::system_clock::time_point FuzzedTime(ByteReader& in)
{
    constexpr std::int64_t kMaxNs = 2'000'000'000'000;
    return std::chrono::system_clock::time_point{std::chrono::nanoseconds{in.InRange(0, kMaxNs)}};
}

std::vector<std::byte> ToBytes(const mti::EncodedPayload& p)
{
    return {p.Bytes().begin(), p.Bytes().end()};
}

mt::AttributeValue FuzzedBody(ByteReader& in)
{
    switch (in.Below(8))
    {
        case 0:
            return std::int64_t{7};
        case 1:
            return false;  // encoded as no body
        case 2:
            return std::vector<std::string>{"a", "b"};
        default:
            return std::string{kBodies.at(in.Below(kBodies.size()))};
    }
}

void BuildLogs(ByteReader& in, const std::shared_ptr<const mt::Resource>& resource, Built& built)
{
    std::vector<mt::LogRecord> records(built.items);
    for (auto& record : records)
    {
        record.time = FuzzedTime(in);
        record.observed_time = FuzzedTime(in);
        record.severity_number = static_cast<mt::SeverityNumber>(in.Below(28));
        record.body = FuzzedBody(in);
        record.attributes.assign(in.Below(kMaxAttributes * 2),
                                 mt::KeyValue{.key = "k", .value = true});
        if (in.Bool())
        {
            mt::TraceId::Bytes id{};
            id.fill(1);
            record.trace_id = mt::TraceId{id};
        }
    }
    mtw::OtlpEncoder encoder;
    built.bytes = ToBytes(encoder.Encode(mti::LogBatchHandle{
        std::move(records), resource, mti::InstrumentationScope{.name = "leaf"}}));
}

void BuildMetrics(ByteReader& in, const std::shared_ptr<const mt::Resource>& resource, Built& built)
{
    std::vector<mti::MetricRecord> metrics;
    for (std::size_t i = 0; i < built.items; ++i)
    {
        const mti::NumberPoint point{.attributes = {},
                                     .start_time = FuzzedTime(in),
                                     .time = FuzzedTime(in),
                                     .value = in.InRange(0, 1'000'000),
                                     .exemplars = {}};
        const std::vector<mti::NumberPoint> points(in.Below(3), point);
        mti::MetricData data = mti::GaugeData{.points = points};
        if (in.Bool())
        {
            data = mti::SumData{.temporality = mti::AggregationTemporality::Cumulative,
                                .is_monotonic = true,
                                .points = points};
        }
        metrics.push_back(
            mti::MetricRecord{.name = "m", .description = "", .unit = "", .data = std::move(data)});
    }
    mtw::OtlpEncoder encoder;
    built.bytes = ToBytes(encoder.Encode(mti::MetricBatchHandle{
        std::move(metrics), resource, mti::InstrumentationScope{.name = "leaf"}}));
}

void BuildTraces(ByteReader& in, const std::shared_ptr<const mt::Resource>& resource, Built& built)
{
    std::vector<mti::SpanRecord> spans(built.items);
    for (auto& span : spans)
    {
        mt::TraceId::Bytes t{};
        t.fill(1);
        mt::SpanId::Bytes s{};
        s.fill(1);
        span.context = mt::SpanContext{.trace_id = mt::TraceId{t}, .span_id = mt::SpanId{s}};
        span.name = "op";
        span.start_time = FuzzedTime(in);
        span.end_time = FuzzedTime(in);
    }
    mtw::OtlpEncoder encoder;
    built.bytes = ToBytes(encoder.Encode(
        mti::BatchHandle{std::move(spans), resource, mti::InstrumentationScope{.name = "leaf"}}));
}

Built BuildRequest(std::span<const std::uint8_t> input)
{
    ByteReader in{input};
    Built built;
    built.type = SignalFor(static_cast<unsigned>(in.Below(4)));
    const auto resource = std::make_shared<const mt::Resource>(FuzzedResource(in, built));
    built.items = in.Below(kMaxItems + 1);
    switch (built.type)
    {
        case mt::LeafSignal::Logs:
            BuildLogs(in, resource, built);
            break;
        case mt::LeafSignal::Metrics:
            BuildMetrics(in, resource, built);
            break;
        case mt::LeafSignal::Traces:
            BuildTraces(in, resource, built);
            break;
    }
    return built;
}

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------

/// What the receiver borrows, and what the checks read after the call.
struct Rig
{
    mtw::DecodeArenaStats trace_arena;
    mtw::DecodeArenaStats metrics_arena;
    mtw::DecodeArenaStats logs_arena;
    mtm::FakeSpanProcessor spans;
    mtm::FakeLeafLogProcessor logs;
    mtm::FakeDiagnosticsSink diagnostics;
    mtm::MockSampler sampler;
    mtm::MockLeafMetricsSink metrics;
};

std::unique_ptr<mts::SdkLeafReceiver> MakeReceiver(unsigned selector, Rig& rig)
{
    return std::make_unique<mts::SdkLeafReceiver>(
        OptionsFor(selector),
        mts::LeafReceiverDeps{
            .owner = nullptr,
            .sampler = &rig.sampler,
            .processor = &rig.spans,
            .batch_processor = nullptr,
            .diagnostics = &rig.diagnostics,
            .decoder = std::make_unique<mtw::OtlpTraceDecoder>(&rig.trace_arena),
            .span_limits = {},
            .clock = nullptr,
            .steady_clock = nullptr,
            .metrics_decoder = std::make_unique<mtw::OtlpMetricsDecoder>(&rig.metrics_arena),
            .metrics_sink = &rig.metrics,
            .logs_decoder = std::make_unique<mtw::OtlpLogsDecoder>(&rig.logs_arena),
            .log_owner = nullptr,
            .log_processor = &rig.logs,
            .batch_log_processor = nullptr,
            .log_limits = {.max_attributes = static_cast<std::uint32_t>(kMaxAttributes)},
        });
}

std::uint64_t Drops(const Rig& rig, mt::DropReason reason)
{
    return rig.diagnostics.drop_counters.at(static_cast<std::size_t>(reason));
}

/// Property 3.
void CheckRejected(const mt::IngestResult& r, const Rig& rig)
{
    Require(r.spans_accepted == 0 && r.spans_sampled_out == 0 && r.spans_dropped == 0);
    Require(r.metric_points_accepted == 0 && r.metric_points_dropped == 0);
    Require(r.log_records_accepted == 0 && r.log_records_dropped == 0);
    Require(rig.logs.emitted.empty());
    const std::uint64_t malformed = Drops(rig, mt::DropReason::LeafPayloadMalformed);
    const std::uint64_t too_large = Drops(rig, mt::DropReason::LeafPayloadTooLarge);
    const std::uint64_t unknown = Drops(rig, mt::DropReason::LeafUnknown);
    Require(malformed + too_large + unknown == 1);
    Require((r.status == mt::IngestStatus::Malformed) == (malformed == 1));
    Require((r.status == mt::IngestStatus::TooLarge) == (too_large == 1));
    Require((r.status == mt::IngestStatus::UnknownLeaf) == (unknown == 1));
}

struct Decoded
{
    std::uint64_t records = 0;
    bool from_leaf = false;
};

/// What an independent decode finds.
Decoded DecodeAgain(std::span<const std::byte> payload)
{
    const mtw::OtlpLogsDecoder decoder;
    const auto decoded = decoder.Decode(payload,
                                        mti::LogsDecodeLimits{.max_records = kMaxItemsPerPayload,
                                                              .max_depth = 16,
                                                              .max_arena_bytes = 1U << 24U});
    Require(decoded.has_value());
    Decoded out;
    for (const auto& rl : *decoded)
    {
        out.records += rl.unrepresentable_bodies + mts::DecodedRecords(rl);
        out.from_leaf =
            out.from_leaf || std::ranges::any_of(rl.resource,
                                                 [](const mt::KeyValue& kv)
                                                 { return kv.key.starts_with("microtel.leaf."); });
    }
    return out;
}

/// Property 4.
void CheckAcceptedLogs(const mt::IngestResult& r,
                       std::span<const std::byte> payload,
                       const Rig& rig)
{
    const Decoded decoded = DecodeAgain(payload);
    Require(std::uint64_t{r.log_records_accepted} + r.log_records_dropped == decoded.records);
    Require(rig.logs.emitted.size() == r.log_records_accepted);
    Require(!decoded.from_leaf || r.log_records_dropped == 0);
    for (const auto& emitted : rig.logs.emitted)
    {
        Require(emitted.resource != nullptr);
        Require(std::ranges::none_of(emitted.resource->Attributes(),
                                     [](const mt::KeyValue& kv)
                                     { return kv.key.starts_with("microtel.leaf."); }));
        Require(emitted.record.attributes.size() <= kMaxAttributes);
        Require(!decoded.from_leaf || std::holds_alternative<std::string>(emitted.record.body));
    }
}

/// Properties 1 and 2, for a structured request that was accepted.
void CheckEnvelope(mt::LeafSignal signal, const Built& built, const mt::IngestResult& r)
{
    if (built.declared_signal.has_value())
    {
        // A trace payload declares no signal.
        Require(signal != mt::LeafSignal::Traces &&
                *built.declared_signal == static_cast<std::int64_t>(signal));
    }
    if (signal == mt::LeafSignal::Logs)
    {
        Require(built.type == mt::LeafSignal::Logs || built.declared);
    }
    else if (built.type == mt::LeafSignal::Logs && built.items > 0)
    {
        Require(signal == mt::LeafSignal::Metrics);
        Require(r.metric_points_accepted == 0 && r.metric_points_dropped == 0);
    }
}

/// Property 5.
void CheckAgain(mts::SdkLeafReceiver& receiver, const mt::IngestRequest& request, const Rig& rig)
{
    const std::size_t emitted = rig.logs.emitted.size();
    const auto before = receiver.Stats();
    const auto r = receiver.Ingest(request);
    const auto after = receiver.Stats();
    Require(r.status == mt::IngestStatus::PartiallyAccepted && r.log_records_accepted == 0);
    Require(rig.logs.emitted.size() == emitted);
    Require(after.payloads_duplicate == before.payloads_duplicate + 1);
    Require(after.payloads_lost == before.payloads_lost);
    Require(after.leaf_reported_drops == before.leaf_reported_drops);
    Require(after.leaf_truncated_bodies == before.leaf_truncated_bodies);
}

/// Property 6.
void CheckArenas(const Rig& rig)
{
    const std::pair<mtw::DecodeArenaStats, std::size_t> arenas[] = {
        {rig.trace_arena, kSharedArenaCap},
        {rig.metrics_arena, kSharedArenaCap},
        {rig.logs_arena, mts::LogsArenaCap(kMaxPayloadBytes, kMaxItemsPerPayload)},
    };
    for (const auto& [arena, cap] : arenas)
    {
        Require(arena.cap == 0 || (arena.cap == cap && arena.used <= arena.cap));
    }
}

void CheckResult(const mt::IngestResult& r,
                 const mt::IngestRequest& request,
                 const std::optional<Built>& built,
                 const Rig& rig)
{
    switch (r.status)
    {
        case mt::IngestStatus::Accepted:
        case mt::IngestStatus::PartiallyAccepted:
            if (built.has_value())
            {
                CheckEnvelope(request.signal, *built, r);
            }
            if (request.signal == mt::LeafSignal::Logs)
            {
                CheckAcceptedLogs(r, request.payload, rig);
            }
            else
            {
                Require(rig.logs.emitted.empty());
            }
            break;
        case mt::IngestStatus::Malformed:
        case mt::IngestStatus::TooLarge:
        case mt::IngestStatus::UnknownLeaf:
            CheckRejected(r, rig);
            break;
        case mt::IngestStatus::OutOfMemory:
            break;
        case mt::IngestStatus::Disabled:
        case mt::IngestStatus::ShutDown:
            Require(false);  // a live receiver of every signal never answers these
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
    const std::span<const std::uint8_t> rest{data + kHeader, size - kHeader};
    std::optional<Built> built;
    std::span<const std::byte> payload = std::as_bytes(rest);
    if ((envelope & kStructuredBit) != 0)
    {
        built = BuildRequest(rest);
        payload = built->bytes;
    }

    Rig rig;
    const auto receiver = MakeReceiver(selector, rig);
    const mt::IngestRequest request{.leaf_id = kLeafIds.at(selector & kLeafIdMask),
                                    .payload = payload,
                                    .received_at = std::nullopt,
                                    .signal = SignalFor(envelope)};
    const auto r = receiver->Ingest(request);
    CheckArenas(rig);
    CheckResult(r, request, built, rig);
    const bool accepted =
        r.status == mt::IngestStatus::Accepted || r.status == mt::IngestStatus::PartiallyAccepted;
    if (accepted && request.signal == mt::LeafSignal::Logs && built.has_value() &&
        built->boot_id.value_or(0) != 0)
    {
        CheckAgain(*receiver, request, rig);
    }
    return 0;
}
