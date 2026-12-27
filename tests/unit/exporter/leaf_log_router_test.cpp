// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LeafLogRouter (ICP 0056): which log batches go to which exporter, and that
// the leaves' cannot hold up or crowd out the Provider's own.

#include "exporter/leaf_log_router.hpp"

#include "microtel/internal/exporter.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_encoder.hpp"
#include "microtel/internal/log_exporter.hpp"
#include "microtel/resource.hpp"
#include "microtel/status.hpp"

#include "exporter/otlp_leaf_log_exporter.hpp"
#include "exporter/otlp_log_exporter.hpp"
#include "fakes/fake_log_exporter.hpp"
#include "fakes/scripted_wire_codec.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtmk = microtel::testing;
namespace mte = microtel::exporter;

using namespace std::chrono_literals;

namespace
{

using ResourcePtr = std::shared_ptr<const mt::Resource>;

ResourcePtr NewResource()
{
    return std::make_shared<const mt::Resource>();
}

mti::LogBatchHandle Batch(const ResourcePtr& resource, const std::string& name)
{
    return mti::LogBatchHandle{std::vector<mt::LogRecord>(1),
                               resource,
                               mti::InstrumentationScope{.name = name, .version = "1"}};
}

/// A router over two fakes, which the test reads.
struct FakeRig
{
    explicit FakeRig(ResourcePtr own_resource)
    {
        auto own_owner = std::make_unique<mtmk::FakeLogExporter>();
        auto leaves_owner = std::make_unique<mtmk::FakeLogExporter>();
        own = own_owner.get();
        leaves = leaves_owner.get();
        router = std::make_unique<mte::LeafLogRouter>(
            std::move(own_resource),
            std::move(own_owner),
            mte::LeafLogRouter::LeafPipeline{.codec = nullptr,
                                             .exporter = std::move(leaves_owner)});
    }

    mtmk::FakeLogExporter* own = nullptr;
    mtmk::FakeLogExporter* leaves = nullptr;
    std::unique_ptr<mte::LeafLogRouter> router;
};

/// Encodes a batch as its scope's name followed by ';'.
class NameEncoder final : public mti::ILogEncoder
{
public:
    [[nodiscard]] mti::EncodedPayload Encode(const mti::LogBatchHandle& batch) override
    {
        const std::string text = batch.Scope().name + ";";
        auto bytes = std::make_unique<std::byte[]>(text.size());
        std::memcpy(bytes.get(), text.data(), text.size());
        return mti::EncodedPayload{std::move(bytes), text.size()};
    }
};

using Names = std::vector<std::string>;

}  // namespace

TEST(LeafLogRouterTest, RoutesByTheIdentityOfTheResource)
{
    const ResourcePtr own = NewResource();
    const FakeRig rig{own};

    EXPECT_EQ(rig.router->Export(Batch(own, "sdk")), mti::ExportResult::Success);
    EXPECT_EQ(rig.router->Export(Batch(NewResource(), "leaf")), mti::ExportResult::Success)
        << "equal attributes, another object: a leaf's";

    ASSERT_EQ(rig.own->exported.size(), 1U);
    EXPECT_EQ(rig.own->exported[0].Scope().name, "sdk");
    ASSERT_EQ(rig.leaves->exported.size(), 1U);
    EXPECT_EQ(rig.leaves->exported[0].Scope().name, "leaf");
}

TEST(LeafLogRouterTest, WithoutAResourceToCompareEveryBatchIsTheProviders)
{
    const FakeRig rig{nullptr};
    (void)rig.router->Export(Batch(NewResource(), "a"));
    (void)rig.router->Export(Batch(NewResource(), "b"));
    EXPECT_EQ(rig.own->exported.size(), 2U);
    EXPECT_TRUE(rig.leaves->exported.empty());
}

TEST(LeafLogRouterTest, TheExportResultIsTheChosenExporters)
{
    const ResourcePtr own = NewResource();
    const FakeRig rig{own};
    rig.leaves->export_result = mti::ExportResult::Dropped;
    EXPECT_EQ(rig.router->Export(Batch(own, "sdk")), mti::ExportResult::Success);
    EXPECT_EQ(rig.router->Export(Batch(NewResource(), "leaf")), mti::ExportResult::Dropped);
}

TEST(LeafLogRouterTest, FlushAndShutdownReachBothAndReturnTheWorse)
{
    const FakeRig rig{NewResource()};
    rig.leaves->force_flush_result = mt::Status::Failed;
    rig.own->shutdown_result = mt::Status::TimedOut;
    EXPECT_EQ(rig.router->ForceFlush(1s), mt::Status::Failed);
    EXPECT_EQ(rig.router->Shutdown(1s), mt::Status::TimedOut);
    EXPECT_EQ(rig.own->force_flush_call_count, 1);
    EXPECT_EQ(rig.leaves->force_flush_call_count, 1);
    EXPECT_EQ(rig.own->shutdown_call_count, 1);
    EXPECT_EQ(rig.leaves->shutdown_call_count, 1);
}

namespace
{

/// Records the timeout each call was given, and takes `takes` over it.
class SlowLogExporter final : public mti::ILogExporter
{
public:
    explicit SlowLogExporter(std::chrono::milliseconds takes,
                             std::vector<std::chrono::milliseconds>& given)
        : m_takes(takes), m_given(&given)
    {
    }

    [[nodiscard]] mti::ExportResult Export(mti::LogBatchHandle&& batch) noexcept override
    {
        const mti::LogBatchHandle taken = std::move(batch);
        return mti::ExportResult::Success;
    }
    [[nodiscard]] mt::Status ForceFlush(std::chrono::milliseconds timeout) noexcept override
    {
        return Take(timeout);
    }
    [[nodiscard]] mt::Status Shutdown(std::chrono::milliseconds timeout) noexcept override
    {
        return Take(timeout);
    }

private:
    mt::Status Take(std::chrono::milliseconds timeout) noexcept
    {
        m_given->push_back(timeout);
        std::this_thread::sleep_for(m_takes);
        return mt::Status::Completed;
    }

    std::chrono::milliseconds m_takes;
    std::vector<std::chrono::milliseconds>* m_given;
};

/// What each exporter was given by a ForceFlush, then a Shutdown, of
/// @p timeout, when the Provider's own takes @p own_takes over each.
struct Given
{
    std::vector<std::chrono::milliseconds> own;
    std::vector<std::chrono::milliseconds> leaves;
};
Given TimeoutsGiven(std::chrono::milliseconds timeout, std::chrono::milliseconds own_takes)
{
    Given given;
    mte::LeafLogRouter router{
        NewResource(),
        std::make_unique<SlowLogExporter>(own_takes, given.own),
        mte::LeafLogRouter::LeafPipeline{
            .codec = nullptr, .exporter = std::make_unique<SlowLogExporter>(0ms, given.leaves)}};
    EXPECT_EQ(router.ForceFlush(timeout), mt::Status::Completed);
    EXPECT_EQ(router.Shutdown(timeout), mt::Status::Completed);
    return given;
}

}  // namespace

TEST(LeafLogRouterTest, TheLeavesGetWhatTheProvidersOwnLeftOfTheTimeout)
{
    const Given given = TimeoutsGiven(10s, 50ms);
    EXPECT_EQ(given.own, (std::vector<std::chrono::milliseconds>{10s, 10s}));
    ASSERT_EQ(given.leaves.size(), 2U);
    for (const auto timeout : given.leaves)
    {
        EXPECT_LE(timeout, 10s - 50ms);
        EXPECT_GT(timeout, 0ms);
    }
}

TEST(LeafLogRouterTest, WithTheTimeoutUsedUpTheLeavesAreStillCalledWithZero)
{
    const Given given = TimeoutsGiven(20ms, 40ms);
    EXPECT_EQ(given.own, (std::vector<std::chrono::milliseconds>{20ms, 20ms}));
    EXPECT_EQ(given.leaves, (std::vector<std::chrono::milliseconds>{0ms, 0ms}));
}

namespace
{

/// The router over the two real exporters.
struct RealRig
{
    explicit RealRig(const mte::OtlpLeafLogExporterConfig& leaf_cfg = {})
    {
        auto codec = std::make_unique<mtmk::ScriptedWireCodec>();
        leaf_codec = codec.get();
        auto leaves = std::make_unique<mte::OtlpLeafLogExporter>(&encoder, leaf_codec, leaf_cfg);
        router = std::make_unique<mte::LeafLogRouter>(
            own_resource,
            std::make_unique<mte::OtlpLogExporter>(
                &encoder, &own_codec, mte::OtlpLogExporterConfig{}),
            mte::LeafLogRouter::LeafPipeline{.codec = std::move(codec),
                                             .exporter = std::move(leaves)});
    }

    NameEncoder encoder;
    mtmk::ScriptedWireCodec own_codec;
    ResourcePtr own_resource = NewResource();
    ResourcePtr leaf_resource = NewResource();
    mtmk::ScriptedWireCodec* leaf_codec = nullptr;
    std::unique_ptr<mte::LeafLogRouter> router;
};

}  // namespace

TEST(LeafLogRouterTest, AHeldLeafRequestDoesNotHoldUpTheProvidersOwnLogs)
{
    RealRig rig;
    rig.leaf_codec->hold_first = true;
    (void)rig.router->Export(Batch(rig.leaf_resource, "leaf1"));
    ASSERT_TRUE(rig.leaf_codec->WaitForSends(1));

    (void)rig.router->Export(Batch(rig.leaf_resource, "leaf2"));
    (void)rig.router->Export(Batch(rig.own_resource, "sdk1"));
    (void)rig.router->Export(Batch(rig.leaf_resource, "leaf3"));
    (void)rig.router->Export(Batch(rig.own_resource, "sdk2"));
    EXPECT_TRUE(rig.own_codec.WaitForSends(2)) << "sent while the leaves' request hangs";
    EXPECT_EQ(rig.leaf_codec->Sent().size(), 1U);

    rig.leaf_codec->Release();
    ASSERT_EQ(rig.router->ForceFlush(5s), mt::Status::Completed);
    EXPECT_EQ(rig.own_codec.Sent(), (Names{"sdk1;", "sdk2;"})) << "one request per batch";
    EXPECT_EQ(rig.leaf_codec->Sent(), (Names{"leaf1;", "leaf2;leaf3;"})) << "joined, in order";
}

TEST(LeafLogRouterTest, AFullLeafQueueLeavesTheProvidersOwnQueueItsWholeRoom)
{
    mte::OtlpLeafLogExporterConfig leaf_cfg;
    leaf_cfg.max_queued_records = 4;
    RealRig rig{leaf_cfg};
    rig.leaf_codec->hold_first = true;
    rig.own_codec.hold_first = true;
    (void)rig.router->Export(Batch(rig.leaf_resource, "leaf"));
    (void)rig.router->Export(Batch(rig.own_resource, "sdk"));
    ASSERT_TRUE(rig.leaf_codec->WaitForSends(1));
    ASSERT_TRUE(rig.own_codec.WaitForSends(1));
    for (int i = 0; i < 4; ++i)
    {
        ASSERT_EQ(rig.router->Export(Batch(rig.leaf_resource, "leaf")), mti::ExportResult::Success);
    }
    ASSERT_EQ(rig.router->Export(Batch(rig.leaf_resource, "leaf")), mti::ExportResult::Dropped);

    const std::size_t room = mte::OtlpLogExporterConfig{}.max_queue_size;
    for (std::size_t i = 0; i < room; ++i)
    {
        ASSERT_EQ(rig.router->Export(Batch(rig.own_resource, "sdk")), mti::ExportResult::Success);
    }
    EXPECT_EQ(rig.router->Export(Batch(rig.own_resource, "sdk")), mti::ExportResult::Dropped);
    rig.leaf_codec->Release();
    rig.own_codec.Release();
    EXPECT_EQ(rig.router->ForceFlush(5s), mt::Status::Completed);
}
