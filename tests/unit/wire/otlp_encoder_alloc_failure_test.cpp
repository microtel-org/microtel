// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// OtlpEncoder under a upb allocation failure part-way through an encode
// (docs/error-model.md §7.3: an encoder allocation failure is an empty
// encoding). Each test measures how many allocations one encode makes, then
// fails each of them in turn and checks that the encode returns, with either
// nothing or the complete payload.

#include "wire/encoder/otlp_encoder.hpp"

// upb C headers use flexible array members (C99/C11, not ISO C++).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "upb/mem/arena.h"
#pragma GCC diagnostic pop

#include "microtel/internal/batch.hpp"
#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/log_record.hpp"
#include "microtel/resource.hpp"
#include "microtel/trace.hpp"

#include "fakes/failing_upb_alloc.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtw = microtel::wire;

namespace
{

/// upb's own default maximum block size (third_party/upb/upb/mem/arena.c).
constexpr std::size_t kUpbDefaultMaxBlockSize = std::size_t{32} * 1024U;

/// Records repeated in each batch.
constexpr int kRepeats = 20;

/// Extra Resource attributes: enough that the Resource alone outgrows any
/// initial block the encoder's arena starts with, so the sweep also fails the
/// allocations that set up the scope, not only those for the records.
constexpr int kResourceAttrs = 300;

/// While alive, every upb arena block is only as large as the allocation that
/// needs it, so nearly every arena allocation reaches the block allocator and
/// the sweep can fail each one.
class ScopedOneAllocationBlocks
{
public:
    ScopedOneAllocationBlocks() noexcept
    {
        upb_Arena_SetMaxBlockSize(1);
    }

    ~ScopedOneAllocationBlocks() noexcept
    {
        upb_Arena_SetMaxBlockSize(kUpbDefaultMaxBlockSize);
    }

    ScopedOneAllocationBlocks(const ScopedOneAllocationBlocks&) = delete;
    ScopedOneAllocationBlocks& operator=(const ScopedOneAllocationBlocks&) = delete;
    ScopedOneAllocationBlocks(ScopedOneAllocationBlocks&&) = delete;
    ScopedOneAllocationBlocks& operator=(ScopedOneAllocationBlocks&&) = delete;
};

std::chrono::system_clock::time_point Ns(std::uint64_t ns)
{
    return std::chrono::system_clock::time_point{std::chrono::nanoseconds{ns}};
}

/// One attribute of every kind, arrays included: each takes its own path
/// through the encoder.
std::vector<mt::KeyValue> AllAttrs()
{
    return {
        {.key = "b", .value = true},
        {.key = "i", .value = std::int64_t{-7}},
        {.key = "d", .value = 2.5},
        {.key = "s", .value = std::string{"str"}},
        {.key = "ba", .value = std::vector<bool>{true, false, true}},
        {.key = "ia", .value = std::vector<std::int64_t>{1, -2, 3}},
        {.key = "da", .value = std::vector<double>{0.5, -1.25}},
        {.key = "sa", .value = std::vector<std::string>{"x", "", "zz"}},
    };
}

std::shared_ptr<const mt::Resource> RichResource()
{
    std::vector<mt::KeyValue> attrs = AllAttrs();
    for (int i = 0; i < kResourceAttrs; ++i)
    {
        attrs.push_back({.key = "resource." + std::to_string(i), .value = std::string{"value"}});
    }
    return std::make_shared<const mt::Resource>(std::move(attrs));
}

mt::SpanContext Context()
{
    mt::TraceId::Bytes trace{};
    trace.fill(0x11);
    mt::SpanId::Bytes span{};
    span.fill(0x22);
    mt::SpanContext ctx{.trace_id = mt::TraceId{trace},
                        .span_id = mt::SpanId{span},
                        .trace_flags = mt::TraceFlags{mt::TraceFlags::kSampled}};
    ctx.trace_state = mt::TraceState::FromHeader("vendor=abc");
    return ctx;
}

mti::BatchHandle RichTraceBatch()
{
    mti::SpanRecord rec{.context = Context(),
                        .name = "op",
                        .kind = mt::SpanKind::Client,
                        .status_code = mt::StatusCode::Error,
                        .start_time = Ns(1000),
                        .end_time = Ns(2000)};
    rec.status_description = "boom";
    rec.attributes = AllAttrs();
    mti::SpanEvent ev;
    ev.name = "ev";
    ev.timestamp = Ns(1500);
    ev.attributes = AllAttrs();
    rec.events.push_back(ev);
    mti::SpanLink link;
    link.linked_context = Context();
    link.attributes = AllAttrs();
    rec.links.push_back(link);
    std::vector<mti::SpanRecord> spans(kRepeats, rec);
    return mti::BatchHandle{std::move(spans), RichResource(), {.name = "lib", .version = "1"}};
}

mti::MetricBatchHandle RichMetricBatch()
{
    const std::vector<std::uint64_t> counts{1, 2, 2};
    std::vector<mti::MetricRecord> metrics;
    for (int i = 0; i < kRepeats; ++i)
    {
        metrics.push_back({.name = "sum",
                           .data = mti::SumData{
                               .points = {{.attributes = AllAttrs(), .value = std::int64_t{5}}}}});
        metrics.push_back(
            {.name = "gauge",
             .data = mti::GaugeData{.points = {{.attributes = AllAttrs(), .value = 1.5}}}});
        metrics.push_back(
            {.name = "hist",
             .data = mti::HistogramData{.points = {{.attributes = AllAttrs(),
                                                    .count = 5,
                                                    .bucket_counts = counts,
                                                    .explicit_bounds = {5.0, 10.0}}}}});
        metrics.push_back({.name = "exp",
                           .data = mti::ExponentialHistogramData{
                               .points = {{.attributes = AllAttrs(),
                                           .count = 6,
                                           .positive = {.offset = 5, .bucket_counts = counts},
                                           .negative = {.offset = -2, .bucket_counts = counts}}}}});
    }
    return mti::MetricBatchHandle{
        std::move(metrics), RichResource(), {.name = "m", .version = "2", .schema_url = "s"}};
}

mti::LogBatchHandle RichLogBatch()
{
    mt::LogRecord rec{};
    rec.time = Ns(10);
    rec.severity_text = "WARN";
    rec.body = std::vector<std::string>{"a", "b"};
    rec.attributes = AllAttrs();
    rec.trace_id = Context().trace_id;
    rec.span_id = Context().span_id;
    rec.event_name = "evt";
    std::vector<mt::LogRecord> records(kRepeats, rec);
    return mti::LogBatchHandle{std::move(records), RichResource(), {.name = "lg", .version = "3"}};
}

std::vector<std::byte> BytesOf(const mti::EncodedPayload& payload)
{
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

/// Fail each of the encode's upb allocations in turn. Every attempt must
/// return; one short of its allocations yields nothing, and one with all of
/// them yields exactly the unfailed payload.
template <typename Batch>
void SweepAllocationFailures(const Batch& batch)
{
    const ScopedOneAllocationBlocks one_allocation_blocks;
    mtw::OtlpEncoder encoder;

    std::vector<std::byte> complete;
    std::size_t needed = 0;
    {
        const microtel::testing::ScopedCountdownUpbAlloc unlimited{
            std::numeric_limits<std::size_t>::max()};
        complete = BytesOf(encoder.Encode(batch));
        needed = microtel::testing::ScopedCountdownUpbAlloc::Granted();
    }
    ASSERT_FALSE(complete.empty());
    ASSERT_GT(needed, 0U) << "the batch fits the arena's initial block; the sweep tests nothing";

    for (std::size_t allowed = 0; allowed <= needed; ++allowed)
    {
        mti::EncodedPayload payload;
        {
            const microtel::testing::ScopedCountdownUpbAlloc countdown{allowed};
            payload = encoder.Encode(batch);
        }
        if (allowed < needed)
        {
            EXPECT_EQ(payload.Size(), 0U) << "allocation " << allowed << " of " << needed;
        }
        else
        {
            EXPECT_EQ(BytesOf(payload), complete);
        }
    }
}

}  // namespace

TEST(OtlpEncoderAllocFailureTest, ATraceEncodeThatLosesAnyAllocationIsEmpty)
{
    SweepAllocationFailures(RichTraceBatch());
}

TEST(OtlpEncoderAllocFailureTest, AMetricEncodeThatLosesAnyAllocationIsEmpty)
{
    SweepAllocationFailures(RichMetricBatch());
}

TEST(OtlpEncoderAllocFailureTest, ALogEncodeThatLosesAnyAllocationIsEmpty)
{
    SweepAllocationFailures(RichLogBatch());
}
