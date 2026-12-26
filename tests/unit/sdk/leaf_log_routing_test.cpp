// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The rule that tells a leaf's log batches from the Provider's own (ICP 0056),
// against the batches the real BatchLogRecordProcessor makes.

#include "microtel/internal/batch.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_encoder.hpp"
#include "microtel/log_record.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "exporter/leaf_log_router.hpp"
#include "exporter/otlp_leaf_log_exporter.hpp"
#include "exporter/otlp_log_exporter.hpp"
#include "fakes/fake_log_exporter.hpp"
#include "fakes/scripted_wire_codec.hpp"
#include "sdk/batch_log_record_processor.hpp"
#include "sdk/diagnostics_counters.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtmk = microtel::testing;
namespace mte = microtel::exporter;
namespace mts = microtel::sdk;

using namespace std::chrono_literals;

namespace
{

mti::InstrumentationScope Lib()
{
    return {.name = "lib", .version = "1"};
}

/// One byte per record.
class CountingEncoder final : public mti::ILogEncoder
{
public:
    [[nodiscard]] mti::EncodedPayload Encode(const mti::LogBatchHandle& batch) override
    {
        const std::size_t n = batch.Records().size();
        return mti::EncodedPayload{std::make_unique<std::byte[]>(n), n};
    }
};

}  // namespace

TEST(LeafLogRoutingTest, NullAndTheProvidersOwnResourceAreItsOwnAndALeafsIsNot)
{
    const auto own = std::make_shared<const mt::Resource>();
    const auto leaf = std::make_shared<const mt::Resource>();
    auto own_owner = std::make_unique<mtmk::FakeLogExporter>();
    auto leaf_owner = std::make_unique<mtmk::FakeLogExporter>();
    const auto& own_exporter = *own_owner;
    const auto& leaf_exporter = *leaf_owner;
    mte::LeafLogRouter router{
        own,
        std::move(own_owner),
        mte::LeafLogRouter::LeafPipeline{.codec = nullptr, .exporter = std::move(leaf_owner)}};
    mts::BatchLogRecordProcessor processor{&router, own, mt::BatchOptions{}};

    processor.OnEmit(mt::LogRecord{}, Lib());           // Logger::Emit
    processor.OnEmit(mt::LogRecord{}, Lib(), nullptr);  // the same, spelled out
    processor.OnEmit(mt::LogRecord{}, Lib(), own);
    processor.OnEmit(mt::LogRecord{}, Lib(), leaf);
    ASSERT_EQ(processor.ForceFlush(5s), mt::Status::Completed);

    ASSERT_EQ(own_exporter.exported.size(), 1U);
    EXPECT_EQ(own_exporter.exported[0].Records().size(), 3U);
    EXPECT_EQ(&own_exporter.exported[0].ResourceRef(), own.get());
    ASSERT_EQ(leaf_exporter.exported.size(), 1U) << "equal to the Provider's, but not the same";
    EXPECT_EQ(leaf_exporter.exported[0].Records().size(), 1U);
    EXPECT_EQ(&leaf_exporter.exported[0].ResourceRef(), leaf.get());
    ASSERT_EQ(processor.Shutdown(5s), mt::Status::Completed);
}

// One 512-record drain from the Provider's two scopes and 510 leaves, handed
// over while a leaf request hangs: nothing is dropped, the Provider's go at
// once, a request each, and the leaves' are joined.
TEST(LeafLogRoutingTest, ADrainOfManyLeavesIsJoinedAndTheProvidersOwnGoesAtOnce)
{
    constexpr std::size_t kLeaves = 510;
    CountingEncoder encoder;
    mts::DiagnosticsCounters sink;  // thread-safe: two exporter workers
    mtmk::ScriptedWireCodec own_codec;
    auto codec_owner = std::make_unique<mtmk::ScriptedWireCodec>();
    auto& leaf_codec = *codec_owner;
    leaf_codec.hold_first = true;
    const auto own = std::make_shared<const mt::Resource>();
    auto leaf_exporter = std::make_unique<mte::OtlpLeafLogExporter>(
        &encoder, &leaf_codec, mte::OtlpLeafLogExporterConfig{}, &sink);
    mte::LeafLogRouter router{
        own,
        std::make_unique<mte::OtlpLogExporter>(
            &encoder, &own_codec, mte::OtlpLogExporterConfig{}, &sink),
        mte::LeafLogRouter::LeafPipeline{.codec = std::move(codec_owner),
                                         .exporter = std::move(leaf_exporter)}};
    mts::BatchLogRecordProcessor processor{&router, own, mt::BatchOptions{}, &sink};

    processor.OnEmit(mt::LogRecord{}, Lib(), std::make_shared<const mt::Resource>());
    ASSERT_EQ(processor.ForceFlush(5s), mt::Status::Completed);
    ASSERT_TRUE(leaf_codec.WaitForSends(1));

    processor.OnEmit(mt::LogRecord{}, Lib());
    for (std::size_t i = 0; i < kLeaves; ++i)
    {
        processor.OnEmit(mt::LogRecord{}, Lib(), std::make_shared<const mt::Resource>());
    }
    processor.OnEmit(mt::LogRecord{}, mti::InstrumentationScope{.name = "lib2", .version = "1"});
    ASSERT_EQ(processor.ForceFlush(5s), mt::Status::Completed);
    EXPECT_TRUE(own_codec.WaitForSends(2)) << "while the leaf request still hangs";
    EXPECT_EQ(leaf_codec.Sent().size(), 1U);

    leaf_codec.Release();
    ASSERT_EQ(router.ForceFlush(5s), mt::Status::Completed);
    EXPECT_EQ(own_codec.Sent(), (std::vector<std::string>(2, std::string(1, '\0'))));
    const auto leaf_sent = leaf_codec.Sent();
    ASSERT_EQ(leaf_sent.size(), 2U);
    EXPECT_EQ(leaf_sent[1].size(), kLeaves) << "one request";
    const auto health = sink.Snapshot();
    EXPECT_EQ(health.drop_counters.at(static_cast<std::size_t>(mt::DropReason::QueueFull)), 0U);
    EXPECT_EQ(health.batches_sent, kLeaves + 3) << "both exporters' counts, added up";
    ASSERT_EQ(processor.Shutdown(5s), mt::Status::Completed);
}
