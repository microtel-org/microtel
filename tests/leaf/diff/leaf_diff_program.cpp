// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// See leaf_diff_program.hpp. The program format is private to this file and
// accepts any byte string: a short input just ends the program early, and an
// out-of-range choice is folded into range with `%`, so a fuzzer never wastes
// an input on a parse error.

#include "leaf/diff/leaf_diff_program.hpp"

#include "microtel/leaf.h"

#include "leaf/vectors/leaf_logs_vectors.h"
#include "leaf/vectors/leaf_metrics_vectors.h"
#include "leaf/vectors/leaf_vectors.h"
#include "leaf_dual.h"

// upb C headers use flexible array members — suppress the pedantic warning.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "opentelemetry/proto/collector/logs/v1/logs_service.upb.h"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.upb.h"
#include "opentelemetry/proto/logs/v1/logs.upb.h"
#include "opentelemetry/proto/metrics/v1/metrics.upb.h"
#include "upb/mem/arena.h"
#pragma GCC diagnostic pop

#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !MICROTEL_LEAF_TRACES || !MICROTEL_LEAF_METRICS || !MICROTEL_LEAF_METRIC_HISTOGRAM ||          \
    !MICROTEL_LEAF_LOGS
#error "leaf_diff_program.cpp needs the dual archive's every signal and metric kind"
#endif

namespace microtel::leaf_diff
{
namespace
{

constexpr std::size_t kMaxOps = 256;
constexpr std::size_t kOutSize = 65536;
constexpr std::size_t kRecordBase = 192;
constexpr std::size_t kRecordStep = 128;
constexpr std::uint8_t kRecordSteps = 32;
constexpr std::uint64_t kClockStart = 1000000000ULL;
constexpr std::uint64_t kClockStep = 1000ULL;
constexpr std::uint64_t kSyncUnix = 1700000000000000000ULL;
constexpr std::uint8_t kFixedStringFrom = 240;
constexpr std::uint8_t kShortStringMax = 16;
constexpr std::size_t kLongString = 300;
constexpr std::size_t kTraceIdBytes = 16;
constexpr std::size_t kSpanIdBytes = 8;
constexpr std::size_t kMaxEventAttrs = 6;
constexpr unsigned kKinds = 6;        // 0 is invalid, 1..5 are OTLP kinds
constexpr unsigned kStatusCodes = 4;  // 3 is invalid
constexpr unsigned kOpCount = 16;
constexpr std::size_t kSeriesBase = 64;
constexpr std::size_t kSeriesStep = 96;
constexpr unsigned kMaxPointAttrs = 6;
constexpr std::size_t kLogBase = 200;
constexpr std::size_t kLogStep = 128;
constexpr std::uint16_t kLogBodyStep = 5;  // a cap of 5 to 35 bytes, or the default
constexpr std::size_t kMaxRawBody = 48;
constexpr unsigned kSeverities = 26;  // 25 is invalid
// counter, up-down counter, gauge i64, gauge f64, histogram
constexpr unsigned kRecordKinds = 5;
constexpr unsigned kBitsPerByte = 8;
constexpr std::uint64_t kSplitMixGamma = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t kSplitMixMul1 = 0xBF58476D1CE4E5B9ULL;
constexpr std::uint64_t kSplitMixMul2 = 0x94D049BB133111EBULL;
constexpr unsigned kSplitMixShift1 = 30;
constexpr unsigned kSplitMixShift2 = 27;
constexpr unsigned kSplitMixShift3 = 31;

// One leaf per backend, in this order; the first is the reference the others
// are compared with.
constexpr std::size_t kSides = 2;
constexpr std::array<microtel_leaf_dual_backend, kSides> kBackends = {MICROTEL_LEAF_DUAL_UPB,
                                                                      MICROTEL_LEAF_DUAL_WIRE};
constexpr std::array<const char*, kSides> kBackendNames = {"upb", "wire"};

constexpr std::array<const char*, 6> kKeys = {
    "k", "http.method", "temp.c", "flag", "count", "unicode.ké"};

constexpr std::array<const char*, 4> kScopes = {"", "fw", "firmware", "日本語"};

constexpr std::array<const char*, 5> kFixedStrings = {
    "", "héllo wörld", "日本語テキスト", "emoji \xF0\x9F\x98\x80", "tab\tand\nnewline"};

constexpr std::string_view kAlphabet = "abcdefghijklmnopqrstuvwxyz0123456789._-/ ";

constexpr microtel_leaf_instrument_desc_t Instrument(const char* name,
                                                     const char* unit,
                                                     microtel_leaf_metric_kind_t kind,
                                                     microtel_leaf_value_type_t type)
{
    return {name,
            std::char_traits<char>::length(name),
            unit,
            unit == nullptr ? 0 : std::char_traits<char>::length(unit),
            kind,
            type,
            nullptr,
            0};
}

constexpr microtel_leaf_instrument_desc_t Histogram(const char* name,
                                                    const std::int64_t* bounds,
                                                    std::size_t bound_count)
{
    return {name,
            std::char_traits<char>::length(name),
            "ms",
            2,
            MICROTEL_LEAF_METRIC_KIND_HISTOGRAM,
            MICROTEL_LEAF_VALUE_INT64,
            bounds,
            bound_count};
}

constexpr auto kTwo53 = static_cast<std::int64_t>(std::uint64_t{1} << 53U);
constexpr auto kTwo54 = static_cast<std::int64_t>(std::uint64_t{1} << 54U);
constexpr auto kTwo60 = static_cast<std::int64_t>(std::uint64_t{1} << 60U);
constexpr auto kTwo62 = static_cast<std::int64_t>(std::uint64_t{1} << 62U);
// Bounds small values reach, and bounds whose doubles round (2^53 + 1 and
// up, ties to even both ways at 2^54 + 2 and 2^54 + 6 and below 2^63, and
// INT64_MAX to 2^63), so a backend that converted otherwise would differ.
// Bounds are never negative, and no two are one double (the attach refuses
// both): below 2^63 the ulp is 2^10, so INT64_MAX - 1535 (2^63 - 1536, a tie
// that stays at 2^63 - 2048) and INT64_MAX - 1024 (up to 2^63 - 1024) are a
// double apart, and one below INT64_MAX's.
constexpr std::array<std::int64_t, 5> kHistogramBounds = {0, 3, 7, 100, kTwo53 + 1};
constexpr std::array<std::int64_t, 15> kWideBounds = {0,
                                                      1,
                                                      2,
                                                      4,
                                                      16,
                                                      kTwo53 - 1,
                                                      kTwo53 + 1,
                                                      kTwo53 + 3,
                                                      kTwo54 + 2,
                                                      kTwo54 + 6,
                                                      kTwo60 + 1,
                                                      kTwo62 + 1,
                                                      INT64_MAX - 1535,
                                                      INT64_MAX - 1024,
                                                      INT64_MAX};

// Every program attaches metrics with this table; a record call picks an index
// one past its end too, which the leaf must refuse alike on every side. The
// first five are in record-kind order (Measure).
constexpr std::array<microtel_leaf_instrument_desc_t, 7> kInstruments = {
    Instrument("c", "1", MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64),
    Instrument("u", nullptr, MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER, MICROTEL_LEAF_VALUE_INT64),
    Instrument("gi", "By", MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_INT64),
    Instrument("gd", "日本", MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE),
    Histogram("h", kHistogramBounds.data(), kHistogramBounds.size()),
    Instrument("c2", nullptr, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64),
    Histogram("h2", kWideBounds.data(), kWideBounds.size()),
};

// Reads the program. Past the end every read is 0.
class Reader
{
public:
    Reader(const std::uint8_t* data, std::size_t size) : m_data(data), m_size(size) {}

    [[nodiscard]] bool Done() const
    {
        return m_pos >= m_size;
    }

    std::uint8_t Byte()
    {
        return m_pos < m_size ? m_data[m_pos++] : 0;
    }

    std::uint64_t U64()
    {
        std::uint64_t v = 0;
        for (unsigned i = 0; i < sizeof(v); ++i)
        {
            v |= static_cast<std::uint64_t>(Byte()) << (kBitsPerByte * i);
        }
        return v;
    }

    std::string Str()
    {
        const std::uint8_t sel = Byte();
        if (sel >= kFixedStringFrom)
        {
            const std::size_t which = sel % (kFixedStrings.size() + 1U);
            return which < kFixedStrings.size() ? std::string(kFixedStrings.at(which))
                                                : std::string(kLongString, 'x');
        }
        std::string s;
        const std::size_t len = sel % kShortStringMax;
        for (std::size_t i = 0; i < len; ++i)
        {
            s.push_back(kAlphabet.at(Byte() % kAlphabet.size()));
        }
        return s;
    }

private:
    const std::uint8_t* m_data;
    std::size_t m_size;
    std::size_t m_pos = 0;
};

struct Clock
{
    std::uint64_t now = kClockStart;
};

std::uint64_t ReadClock(void* ctx)
{
    auto* c = static_cast<Clock*>(ctx);
    const std::uint64_t t = c->now;
    c->now += kClockStep;
    return t;
}

struct Random
{
    std::uint64_t state = 0;
};

// splitmix64: any seed gives a well-mixed, reproducible byte stream.
void FillRandom(void* ctx, std::uint8_t* out, std::size_t len)
{
    auto* r = static_cast<Random*>(ctx);
    for (std::size_t i = 0; i < len; ++i)
    {
        r->state += kSplitMixGamma;
        std::uint64_t z = r->state;
        z = (z ^ (z >> kSplitMixShift1)) * kSplitMixMul1;
        z = (z ^ (z >> kSplitMixShift2)) * kSplitMixMul2;
        z ^= z >> kSplitMixShift3;
        out[i] = static_cast<std::uint8_t>(z);
    }
}

// An attribute whose strings it owns.
struct OwnedKv
{
    std::string key;
    std::string str;
    microtel_leaf_kv_t kv{};

    [[nodiscard]] microtel_leaf_kv_t View() const
    {
        microtel_leaf_kv_t v = kv;
        v.key = key.data();
        v.key_len = key.size();
        if (v.type == MICROTEL_LEAF_VALUE_STRING)
        {
            v.value.s.ptr = str.data();
            v.value.s.len = str.size();
        }
        return v;
    }
};

OwnedKv ReadKv(Reader& r)
{
    OwnedKv o;
    const std::uint8_t k = r.Byte();
    o.key = k % (kKeys.size() + 2U) < kKeys.size() ? std::string(kKeys.at(k % (kKeys.size() + 2U)))
                                                   : r.Str();
    o.kv.type = static_cast<microtel_leaf_value_type_t>(r.Byte() % 4U);
    switch (o.kv.type)
    {
        case MICROTEL_LEAF_VALUE_BOOL:
            o.kv.value.b = r.Byte();  // any non-zero value is true
            break;
        case MICROTEL_LEAF_VALUE_INT64:
            o.kv.value.i = static_cast<std::int64_t>(r.U64());
            break;
        case MICROTEL_LEAF_VALUE_DOUBLE:
        {
            const std::uint64_t bits = r.U64();
            std::memcpy(&o.kv.value.d, &bits, sizeof(bits));
            break;
        }
        default:
            o.str = r.Str();
            break;
    }
    return o;
}

// One leaf with its memory and inputs.
struct Side
{
    microtel_leaf_t leaf{};
    std::vector<std::uint8_t> record;
    std::vector<std::uint8_t> series;
    std::vector<std::uint8_t> logs;
    Clock clock;
    Random random;
};

// What an encode produced: an ExportTraceServiceRequest, an
// ExportMetricsServiceRequest or an ExportLogsServiceRequest.
enum class Payload : std::uint8_t
{
    Traces,
    Metrics,
    Logs
};

bool Decodes(const std::vector<std::uint8_t>& bytes, Payload payload)
{
    upb_Arena* arena = upb_Arena_New();
    const char* data = reinterpret_cast<const char*>(bytes.data());
    bool ok = false;
    switch (payload)
    {
        case Payload::Traces:
            ok = opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_parse(
                     data, bytes.size(), arena) != nullptr;
            break;
        case Payload::Metrics:
            ok = opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_parse(
                     data, bytes.size(), arena) != nullptr;
            break;
        case Payload::Logs:
            ok = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_parse(
                     data, bytes.size(), arena) != nullptr;
            break;
    }
    upb_Arena_Free(arena);
    return ok;
}

struct EncodeResult
{
    microtel_leaf_status_t status = MICROTEL_LEAF_OK;
    std::size_t written = 0;
    std::vector<std::uint8_t> bytes;
    int calls = 0;
};

struct Collector
{
    std::vector<std::uint8_t> bytes;
    int calls = 0;
    bool fail = false;
};

int Collect(void* ctx, const std::uint8_t* bytes, std::size_t len)
{
    auto* c = static_cast<Collector*>(ctx);
    ++c->calls;
    if (c->fail)
    {
        return -1;
    }
    c->bytes.insert(c->bytes.end(), bytes, bytes + len);
    return 0;
}

microtel_leaf_status_t CallEncode(microtel_leaf_t* leaf,
                                  std::uint8_t* out,
                                  std::size_t cap,
                                  std::size_t* written,
                                  Payload payload)
{
    switch (payload)
    {
        case Payload::Traces:
            return microtel_leaf_encode(leaf, out, cap, written);
        case Payload::Metrics:
            return microtel_leaf_metrics_encode(leaf, out, cap, written);
        default:
            return microtel_leaf_logs_encode(leaf, out, cap, written);
    }
}

microtel_leaf_status_t CallEncodeTo(microtel_leaf_t* leaf,
                                    Collector* c,
                                    std::size_t* written,
                                    Payload payload)
{
    switch (payload)
    {
        case Payload::Traces:
            return microtel_leaf_encode_to(leaf, &Collect, c, written);
        case Payload::Metrics:
            return microtel_leaf_metrics_encode_to(leaf, &Collect, c, written);
        default:
            return microtel_leaf_logs_encode_to(leaf, &Collect, c, written);
    }
}

EncodeResult EncodeBuffer(microtel_leaf_t* leaf, std::size_t cap, Payload payload)
{
    EncodeResult r;
    r.bytes.assign(cap, 0);
    std::uint8_t* out = cap == 0 ? nullptr : r.bytes.data();
    r.status = CallEncode(leaf, out, cap, &r.written, payload);
    r.bytes.resize(r.status == MICROTEL_LEAF_OK ? r.written : 0U);
    return r;
}

EncodeResult EncodeStream(microtel_leaf_t* leaf, bool fail, Payload payload)
{
    Collector c;
    c.fail = fail;
    EncodeResult r;
    r.status = CallEncodeTo(leaf, &c, &r.written, payload);
    r.bytes = std::move(c.bytes);
    r.calls = c.calls;
    return r;
}

// The metric points of a successful metrics payload, or 0; its histogram
// points are also added to `histogram_points`.
std::size_t Points(const EncodeResult& r, std::size_t& histogram_points)
{
    if (r.status != MICROTEL_LEAF_OK)
    {
        return 0;
    }
    std::size_t points = 0;
    upb_Arena* arena = upb_Arena_New();
    const auto* req = opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_parse(
        reinterpret_cast<const char*>(r.bytes.data()), r.bytes.size(), arena);
    std::size_t n = 0;
    const auto* rms =
        req == nullptr
            ? nullptr
            : opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_resource_metrics(
                  req, &n);
    std::size_t sn = 0;
    const auto* sms =
        n == 0 ? nullptr
               : opentelemetry_proto_metrics_v1_ResourceMetrics_scope_metrics(rms[0], &sn);
    std::size_t mn = 0;
    const auto* metrics =
        sn == 0 ? nullptr : opentelemetry_proto_metrics_v1_ScopeMetrics_metrics(sms[0], &mn);
    for (std::size_t i = 0; i < mn; ++i)
    {
        std::size_t pn = 0;
        if (opentelemetry_proto_metrics_v1_Metric_has_sum(metrics[i]))
        {
            (void)opentelemetry_proto_metrics_v1_Sum_data_points(
                opentelemetry_proto_metrics_v1_Metric_sum(metrics[i]), &pn);
        }
        else if (opentelemetry_proto_metrics_v1_Metric_has_gauge(metrics[i]))
        {
            (void)opentelemetry_proto_metrics_v1_Gauge_data_points(
                opentelemetry_proto_metrics_v1_Metric_gauge(metrics[i]), &pn);
        }
        else if (opentelemetry_proto_metrics_v1_Metric_has_histogram(metrics[i]))
        {
            (void)opentelemetry_proto_metrics_v1_Histogram_data_points(
                opentelemetry_proto_metrics_v1_Metric_histogram(metrics[i]), &pn);
            histogram_points += pn;
        }
        points += pn;
    }
    upb_Arena_Free(arena);
    return points;
}

// The records of a successful logs payload, or 0.
std::size_t Records(const EncodeResult& r)
{
    if (r.status != MICROTEL_LEAF_OK)
    {
        return 0;
    }
    upb_Arena* arena = upb_Arena_New();
    const auto* req = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_parse(
        reinterpret_cast<const char*>(r.bytes.data()), r.bytes.size(), arena);
    std::size_t n = 0;
    const auto* rls =
        req == nullptr
            ? nullptr
            : opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_resource_logs(req, &n);
    std::size_t sn = 0;
    const auto* sls =
        n == 0 ? nullptr : opentelemetry_proto_logs_v1_ResourceLogs_scope_logs(rls[0], &sn);
    std::size_t records = 0;
    if (sn > 0)
    {
        (void)opentelemetry_proto_logs_v1_ScopeLogs_log_records(sls[0], &records);
    }
    upb_Arena_Free(arena);
    return records;
}

using EncodeResults = std::array<EncodeResult, kSides>;

// Backend `i` against the reference, backend 0.
std::string CompareOne(const EncodeResult& ref, const EncodeResult& other, std::size_t i)
{
    const std::string ref_name = kBackendNames.at(0);
    const std::string name = kBackendNames.at(i);
    if (ref.status != other.status)
    {
        return "status " + ref_name + "=" + std::to_string(ref.status) + " " + name + "=" +
               std::to_string(other.status);
    }
    if (ref.written != other.written)
    {
        return "written " + ref_name + "=" + std::to_string(ref.written) + " " + name + "=" +
               std::to_string(other.written);
    }
    if (ref.status == MICROTEL_LEAF_OK && ref.bytes != other.bytes)
    {
        return ref_name + " and " + name + " bytes differ (" + std::to_string(ref.bytes.size()) +
               " bytes)";
    }
    return {};
}

// `decodable` is false when a log body in the payload may not be valid UTF-8,
// which upb refuses to decode.
std::string Compare(const EncodeResults& results, Payload payload, bool decodable = true)
{
    for (std::size_t i = 1; i < kSides; ++i)
    {
        std::string diff = CompareOne(results.at(0), results.at(i), i);
        if (!diff.empty())
        {
            return diff;
        }
    }
    if (decodable && results.at(0).status == MICROTEL_LEAF_OK &&
        !Decodes(results.at(0).bytes, payload))
    {
        return "payload does not decode";
    }
    return {};
}

// One leaf per backend and the handles the program has seen.
class Program
{
public:
    Program(const std::uint8_t* data, std::size_t size) : m_r(data, size) {}

    Outcome Run()
    {
        if (!Init())
        {
            return m_out;
        }
        for (std::size_t op = 0; op < kMaxOps && !m_r.Done() && m_out.mismatch.empty(); ++op)
        {
            Step(m_r.Byte() % kOpCount);
        }
        return m_out;
    }

private:
    using Statuses = std::array<microtel_leaf_status_t, kSides>;
    using Handles = std::array<microtel_leaf_span_t, kSides>;

    microtel_leaf_t* Leaf(std::size_t i)
    {
        return &m_sides.at(i).leaf;
    }

    // Every leaf must answer every call alike.
    void Same(const char* call, const Statuses& st)
    {
        for (std::size_t i = 1; i < kSides && m_out.mismatch.empty(); ++i)
        {
            if (st.at(i) != st.at(0))
            {
                m_out.mismatch = std::string(call) + ": status " + kBackendNames.at(0) +
                                 "-leaf=" + std::to_string(st.at(0)) + " " + kBackendNames.at(i) +
                                 "-leaf=" + std::to_string(st.at(i));
            }
        }
    }

    // Runs `call` on every leaf, checks that they agree, and returns the first
    // leaf's status.
    template <typename Call>
    microtel_leaf_status_t OnEach(const char* name, const Call& call)
    {
        Statuses st{};
        for (std::size_t i = 0; i < kSides; ++i)
        {
            st.at(i) = call(Leaf(i));
        }
        Same(name, st);
        return st.at(0);
    }

    // The Resource: up to three attributes, read from the program.
    std::vector<microtel_leaf_kv_t> ReadResource(unsigned count)
    {
        for (unsigned i = 0; i < count; ++i)
        {
            m_resource.push_back(ReadKv(m_r));
        }
        std::vector<microtel_leaf_kv_t> views;
        views.reserve(m_resource.size());
        for (const auto& kv : m_resource)
        {
            views.push_back(kv.View());
        }
        return views;
    }

    // The four configuration bytes, less the per-leaf clock and random source.
    static microtel_leaf_config_t Config(const std::array<std::uint8_t, 4>& c,
                                         const std::vector<microtel_leaf_kv_t>& resource)
    {
        const char* scope = kScopes.at((c.at(3) >> 4U) % kScopes.size());
        microtel_leaf_config_t cfg{};
        cfg.struct_size = sizeof(cfg);
        cfg.time_mode = static_cast<microtel_leaf_time_mode_t>(c.at(0) % 3U);
        const bool no_clock =
            cfg.time_mode == MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED && (c.at(0) & 0x4U) != 0;
        cfg.now_ns = no_clock ? nullptr : &ReadClock;
        cfg.random_bytes = &FillRandom;
        cfg.resource = resource.data();
        cfg.resource_count = resource.size();
        cfg.scope_name = scope;
        cfg.scope_name_len = std::strlen(scope);
        cfg.scope_version = "1.0";
        cfg.scope_version_len = 3;
        cfg.max_attributes_per_span = static_cast<std::uint16_t>(c.at(2) % 8U);
        cfg.max_events_per_span = static_cast<std::uint16_t>((c.at(2) >> 3U) % 4U);
        cfg.max_attributes_per_event = static_cast<std::uint16_t>(c.at(3) % 4U);
        cfg.boot_id = c.at(3) >> 6U;
        return cfg;
    }

    bool Init()
    {
        const std::array<std::uint8_t, 4> c = {m_r.Byte(), m_r.Byte(), m_r.Byte(), m_r.Byte()};
        const std::vector<microtel_leaf_kv_t> resource = ReadResource((c.at(3) >> 2U) % 4U);
        microtel_leaf_config_t cfg = Config(c, resource);
        Statuses st{};
        for (std::size_t i = 0; i < m_sides.size(); ++i)
        {
            Side& s = m_sides.at(i);
            s.record.assign(kRecordBase + ((c.at(1) % kRecordSteps) * kRecordStep), 0);
            s.random.state = c.at(0) | (static_cast<std::uint64_t>(c.at(1)) << kBitsPerByte);
            cfg.clock_ctx = &s.clock;
            cfg.random_ctx = &s.random;
            st.at(i) =
                microtel_leaf_init(&s.leaf, sizeof(s.leaf), &cfg, s.record.data(), s.record.size());
        }
        Same("init", st);
        return st.at(0) == MICROTEL_LEAF_OK && m_out.mismatch.empty() && Attach(c);
    }

    // Metrics on every leaf: the series buffer and the per-point cap from the
    // configuration bytes. The buffer sits at an odd offset on purpose.
    bool Attach(const std::array<std::uint8_t, 4>& c)
    {
        microtel_leaf_metrics_config_t mcfg{};
        mcfg.struct_size = sizeof(mcfg);
        mcfg.instruments = kInstruments.data();
        mcfg.instrument_count = kInstruments.size();
        mcfg.max_attributes_per_point = static_cast<std::uint16_t>((c.at(2) >> 5U) % 4U);
        Statuses st{};
        for (std::size_t i = 0; i < m_sides.size(); ++i)
        {
            Side& s = m_sides.at(i);
            s.series.assign(1 + kSeriesBase + ((c.at(1) >> 5U) * kSeriesStep), 0);
            st.at(i) = microtel_leaf_metrics_attach(
                &s.leaf, &mcfg, s.series.data() + 1, s.series.size() - 1);
        }
        Same("metrics_attach", st);
        return st.at(0) == MICROTEL_LEAF_OK && m_out.mismatch.empty() && AttachLogs(c);
    }

    // Logs on every leaf: the log buffer, the body and attribute caps and the
    // severity filter from the same bytes. At an odd offset too.
    bool AttachLogs(const std::array<std::uint8_t, 4>& c)
    {
        microtel_leaf_logs_config_t lcfg{};
        lcfg.struct_size = sizeof(lcfg);
        lcfg.max_body_bytes = static_cast<std::uint16_t>((c.at(2) % 8U) * kLogBodyStep);
        lcfg.max_attributes_per_log = static_cast<std::uint16_t>((c.at(2) >> 5U) % 4U);
        lcfg.min_severity = (c.at(0) & 0x8U) != 0 ? MICROTEL_LEAF_SEVERITY_DEBUG : 0;
        m_min_severity = lcfg.min_severity;
        Statuses st{};
        for (std::size_t i = 0; i < m_sides.size(); ++i)
        {
            Side& s = m_sides.at(i);
            s.logs.assign(3 + kLogBase + ((c.at(1) >> 5U) * kLogStep), 0);
            st.at(i) =
                microtel_leaf_logs_attach(&s.leaf, &lcfg, s.logs.data() + 3, s.logs.size() - 3);
        }
        Same("logs_attach", st);
        return st.at(0) == MICROTEL_LEAF_OK && m_out.mismatch.empty();
    }

    // A handle the program has seen, or 0 (always invalid).
    microtel_leaf_span_t Handle()
    {
        const std::uint8_t b = m_r.Byte();
        return m_handles.empty() ? 0U : m_handles.at(b % m_handles.size());
    }

    void Started(const Statuses& st, const Handles& handles)
    {
        Same("span_start", st);
        for (std::size_t i = 1; i < kSides; ++i)
        {
            if (handles.at(i) != handles.at(0) && m_out.mismatch.empty())
            {
                m_out.mismatch = "span_start: handles differ";
            }
        }
        if (st.at(0) == MICROTEL_LEAF_OK)
        {
            m_handles.push_back(handles.at(0));
        }
    }

    void Start()
    {
        const std::string name = m_r.Str();
        const auto kind = static_cast<microtel_leaf_span_kind_t>(m_r.Byte() % kKinds);
        const std::uint8_t p = m_r.Byte();
        const microtel_leaf_span_t parent = Handle();
        const microtel_leaf_span_t* pp = p % 3U == 0 ? nullptr : &parent;
        Handles handles{};
        Statuses st{};
        for (std::size_t i = 0; i < kSides; ++i)
        {
            st.at(i) = microtel_leaf_span_start(
                Leaf(i), &handles.at(i), name.data(), name.size(), kind, pp);
        }
        Started(st, handles);
    }

    void StartRemote()
    {
        const std::string name = m_r.Str();
        const auto kind = static_cast<microtel_leaf_span_kind_t>(m_r.Byte() % kKinds);
        std::array<std::uint8_t, kTraceIdBytes> trace{};
        std::array<std::uint8_t, kSpanIdBytes> parent{};
        for (auto& v : trace)
        {
            v = m_r.Byte();
        }
        for (auto& v : parent)
        {
            v = m_r.Byte();
        }
        Handles handles{};
        Statuses st{};
        for (std::size_t i = 0; i < kSides; ++i)
        {
            st.at(i) = microtel_leaf_span_start_remote(Leaf(i),
                                                       &handles.at(i),
                                                       name.data(),
                                                       name.size(),
                                                       kind,
                                                       trace.data(),
                                                       parent.data());
        }
        Started(st, handles);
    }

    void SetAttribute()
    {
        const microtel_leaf_span_t h = Handle();
        const OwnedKv owned = ReadKv(m_r);
        const microtel_leaf_kv_t kv = owned.View();
        OnEach("set_attribute",
               [&](microtel_leaf_t* leaf)
               { return microtel_leaf_span_set_attribute(leaf, h, &kv); });
    }

    void AddEvent()
    {
        const microtel_leaf_span_t h = Handle();
        const std::string name = m_r.Str();
        const std::size_t n = m_r.Byte() % kMaxEventAttrs;
        std::vector<OwnedKv> owned;
        std::vector<microtel_leaf_kv_t> kvs;
        owned.reserve(n);
        kvs.reserve(n);
        for (std::size_t i = 0; i < n; ++i)
        {
            owned.push_back(ReadKv(m_r));
        }
        for (const auto& o : owned)
        {
            kvs.push_back(o.View());
        }
        OnEach("add_event",
               [&](microtel_leaf_t* leaf) {
                   return microtel_leaf_span_add_event(
                       leaf, h, name.data(), name.size(), kvs.data(), n);
               });
    }

    void SetStatus()
    {
        const microtel_leaf_span_t h = Handle();
        const auto code = static_cast<microtel_leaf_status_code_t>(m_r.Byte() % kStatusCodes);
        const std::string msg = m_r.Str();
        OnEach("set_status",
               [&](microtel_leaf_t* leaf)
               { return microtel_leaf_span_set_status(leaf, h, code, msg.data(), msg.size()); });
    }

    void End()
    {
        const microtel_leaf_span_t h = Handle();
        OnEach("span_end", [&](microtel_leaf_t* leaf) { return microtel_leaf_span_end(leaf, h); });
    }

    // One measurement of any kind, with up to five attributes that often
    // repeat a key, on an instrument that may not take it.
    void Measure()
    {
        const unsigned kind = m_r.Byte() % kRecordKinds;
        // Usually the kind's own instrument (kInstruments is in kind order),
        // sometimes any index, one past the table included.
        const std::uint8_t which = m_r.Byte();
        const auto inst = static_cast<microtel_leaf_instrument_t>(
            (which & 1U) != 0 ? kind : (which >> 1U) % (kInstruments.size() + 1U));
        const std::uint64_t bits = m_r.U64();
        const std::size_t n = m_r.Byte() % kMaxPointAttrs;
        std::vector<OwnedKv> owned;
        std::vector<microtel_leaf_kv_t> kvs;
        owned.reserve(n);
        kvs.reserve(n);
        for (std::size_t i = 0; i < n; ++i)
        {
            owned.push_back(ReadKv(m_r));
        }
        for (const auto& o : owned)
        {
            kvs.push_back(o.View());
        }
        // A small value usually, so sums do not only wrap; any bits sometimes.
        const std::uint64_t magnitude = (bits & 1U) != 0 ? bits : (bits >> 56U);
        const auto v = static_cast<std::int64_t>((bits & 2U) != 0 ? 0U - magnitude : magnitude);
        double d = 0;
        std::memcpy(&d, &bits, sizeof(d));
        OnEach("record",
               [&](microtel_leaf_t* leaf)
               {
                   switch (kind)
                   {
                       case 0:
                           return microtel_leaf_counter_add(leaf, inst, v, kvs.data(), n);
                       case 1:
                           return microtel_leaf_updown_counter_add(leaf, inst, v, kvs.data(), n);
                       case 2:
                           return microtel_leaf_gauge_set_i64(leaf, inst, v, kvs.data(), n);
                       case 3:
                           return microtel_leaf_gauge_set_f64(leaf, inst, d, kvs.data(), n);
                       default:
                           return microtel_leaf_histogram_record(leaf, inst, v, kvs.data(), n);
                   }
               });
    }

    // A log body: usually a string, sometimes (`raw`) bytes that need not be
    // UTF-8.
    std::string LogBody(bool& raw)
    {
        raw = m_r.Byte() % 4U == 0;
        if (!raw)
        {
            return m_r.Str();
        }
        std::string body;
        const std::size_t len = m_r.Byte() % kMaxRawBody;
        for (std::size_t i = 0; i < len; ++i)
        {
            body.push_back(static_cast<char>(m_r.Byte()));
        }
        return body;
    }

    // One record of any severity, with up to five attributes that often repeat
    // a key, in a span the program has seen (or none, or a stale one) or not.
    void EmitLog()
    {
        const auto severity = static_cast<microtel_leaf_severity_t>(m_r.Byte() % kSeverities);
        const bool in_span = m_r.Byte() % 2U != 0;
        const microtel_leaf_span_t h = in_span ? Handle() : 0U;
        bool raw = false;
        const std::string body = LogBody(raw);
        const std::size_t n = m_r.Byte() % kMaxPointAttrs;
        std::vector<OwnedKv> owned;
        std::vector<microtel_leaf_kv_t> kvs;
        owned.reserve(n);
        kvs.reserve(n);
        for (std::size_t i = 0; i < n; ++i)
        {
            owned.push_back(ReadKv(m_r));
        }
        for (const auto& o : owned)
        {
            kvs.push_back(o.View());
        }
        const microtel_leaf_status_t st =
            OnEach("log_emit",
                   [&](microtel_leaf_t* leaf)
                   {
                       return in_span
                                  ? microtel_leaf_log_emit_in_span(
                                        leaf, h, severity, body.data(), body.size(), kvs.data(), n)
                                  : microtel_leaf_log_emit(
                                        leaf, severity, body.data(), body.size(), kvs.data(), n);
                   });
        // Stored: accepted, and not discarded by the severity filter.
        const bool stored =
            st == MICROTEL_LEAF_OK && static_cast<unsigned>(severity) >= m_min_severity;
        m_raw_pending = m_raw_pending || (raw && stored);
    }

    void Record(const EncodeResults& results, Payload payload)
    {
        ++m_out.encodes;
        if (payload == Payload::Logs)
        {
            m_out.log_records += Records(results.at(0));
        }
        if (payload == Payload::Metrics)
        {
            m_out.metrics_points += Points(results.at(0), m_out.histogram_points);
        }
        const std::string diff =
            Compare(results, payload, payload != Payload::Logs || !m_raw_pending);
        if (payload == Payload::Logs && results.at(0).status == MICROTEL_LEAF_OK)
        {
            m_raw_pending = false;  // the encode emptied the log buffer
        }
        if (!diff.empty() && m_out.mismatch.empty())
        {
            m_out.mismatch = "encode #" + std::to_string(m_out.encodes) + ": " + diff;
        }
    }

    // Each leaf into a buffer of `cap` bytes, with its own backend.
    EncodeResults EncodeBuffers(std::size_t cap, Payload payload)
    {
        EncodeResults results;
        for (std::size_t i = 0; i < kSides; ++i)
        {
            microtel_leaf_dual_select(kBackends.at(i));
            results.at(i) = EncodeBuffer(Leaf(i), cap, payload);
        }
        return results;
    }

    // Asks for the size, then (usually) encodes into a buffer of exactly that
    // size, one byte less, or plenty.
    void Encode(Payload payload)
    {
        const std::uint8_t how = m_r.Byte();
        const std::size_t bound = microtel_leaf_logs_encoded_size(Leaf(0));
        const EncodeResults query = EncodeBuffers(0, payload);
        Record(query, payload);
        const EncodeResult& q = query.at(0);
        // The logs bound holds, and is 0 exactly when there is nothing to send.
        if (payload == Payload::Logs && m_out.mismatch.empty() &&
            (bound < q.written || (bound == 0) != (q.written == 0)))
        {
            m_out.mismatch = "logs_encoded_size " + std::to_string(bound) + " for a payload of " +
                             std::to_string(q.written);
        }
        if (q.status != MICROTEL_LEAF_ERR_BUFFER_SMALL || how % 4U == 0)
        {
            return;
        }
        std::size_t cap = kOutSize;
        if (how % 4U == 1)
        {
            cap = q.written;
        }
        else if (how % 4U == 2)
        {
            cap = q.written - 1U;
        }
        Record(EncodeBuffers(cap, payload), payload);
    }

    // Streaming; a failing sink refuses its first write.
    void EncodeTo(Payload payload)
    {
        const bool fail = m_r.Byte() % 4U == 0;
        EncodeResults results;
        for (std::size_t i = 0; i < kSides; ++i)
        {
            microtel_leaf_dual_select(kBackends.at(i));
            results.at(i) = EncodeStream(Leaf(i), fail, payload);
        }
        Record(results, payload);
    }

    void ClockSync()
    {
        const std::uint64_t back = static_cast<std::uint64_t>(m_r.Byte()) * kClockStep;
        const std::uint64_t unix_ns = kSyncUnix + (m_r.U64() % kSyncUnix);
        const std::uint64_t now = m_sides.at(0).clock.now;
        const std::uint64_t leaf_now = back < now ? now - back : 0U;
        OnEach("clock_sync",
               [&](microtel_leaf_t* leaf)
               { return microtel_leaf_clock_sync(leaf, unix_ns, leaf_now); });
    }

    void AdvanceClock()
    {
        const std::uint64_t by = static_cast<std::uint64_t>(m_r.Byte()) * kClockStep;
        for (auto& s : m_sides)
        {
            s.clock.now += by;
        }
    }

    void Step(unsigned op)
    {
        switch (op)
        {
            case 0:
                Start();
                break;
            case 1:
                StartRemote();
                break;
            case 2:
                SetAttribute();
                break;
            case 3:
                AddEvent();
                break;
            case 4:
                SetStatus();
                break;
            case 5:
                End();
                break;
            case 6:
                Encode(Payload::Traces);
                break;
            case 7:
                EncodeTo(Payload::Traces);
                break;
            case 8:
                ClockSync();
                break;
            case 9:
                AdvanceClock();
                break;
            case 10:
                Measure();
                break;
            case 11:
                Encode(Payload::Metrics);
                break;
            case 12:
                EncodeTo(Payload::Metrics);
                break;
            case 13:
                EmitLog();
                break;
            case 14:
                Encode(Payload::Logs);
                break;
            default:
                EncodeTo(Payload::Logs);
                break;
        }
    }

    Reader m_r;
    std::array<Side, kSides> m_sides;
    std::vector<OwnedKv> m_resource;
    std::vector<microtel_leaf_span_t> m_handles;
    unsigned m_min_severity = 0;
    bool m_raw_pending = false;  // a buffered record's body may not be valid UTF-8
    Outcome m_out;
};

}  // namespace

Outcome RunProgram(const std::uint8_t* data, std::size_t size)
{
    // Side holds a large leaf state; keep the pair off the fuzzer's stack.
    auto program = std::make_unique<Program>(data, size);
    return program->Run();
}

namespace
{

using VectorEncode = microtel_leaf_status_t (*)(std::size_t,
                                                std::uint8_t*,
                                                std::size_t,
                                                std::size_t*);

Outcome CompareEncodes(VectorEncode encode, std::size_t index, Payload payload)
{
    EncodeResults results;
    for (std::size_t i = 0; i < kSides; ++i)
    {
        EncodeResult& r = results.at(i);
        r.bytes.assign(kOutSize, 0);
        microtel_leaf_dual_select(kBackends.at(i));
        r.status = encode(index, r.bytes.data(), r.bytes.size(), &r.written);
        r.bytes.resize(r.status == MICROTEL_LEAF_OK ? r.written : 0U);
    }
    Outcome out;
    out.encodes = 1;
    out.mismatch = Compare(results, payload);
    return out;
}

}  // namespace

Outcome CompareVector(std::size_t index)
{
    return CompareEncodes(&microtel_leaf_test_vector_encode, index, Payload::Traces);
}

Outcome CompareMetricsVector(std::size_t index)
{
    return CompareEncodes(&microtel_leaf_test_metrics_vector_encode, index, Payload::Metrics);
}

Outcome CompareLogsVector(std::size_t index)
{
    return CompareEncodes(&microtel_leaf_test_logs_vector_encode, index, Payload::Logs);
}

}  // namespace microtel::leaf_diff
