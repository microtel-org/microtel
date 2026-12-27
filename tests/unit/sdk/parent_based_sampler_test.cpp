// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Behavioural tests for the ParentBased sampler.
//
// Semantics per `include/microtel/sampler.hpp`, the OpenTelemetry defaults
// (ICP 0058, #643):
// - A valid parent context, remote or local, decides: sampled samples and
//   not sampled drops, whatever `root` would say.
// - Without a valid parent, delegates to the configured `root` sampler.
//
// Tests cover the contract surface above plus description formatting.

#include "microtel/internal/sampler.hpp"
#include "microtel/sampler.hpp"
#include "microtel/trace.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>

namespace mt = microtel;

namespace
{

mt::SpanContext MakeParentContext(bool sampled, bool remote = false)
{
    mt::SpanContext sc;
    // Non-zero trace + span ids so SpanContext::IsValid() returns true.
    sc.trace_id = mt::TraceId{std::array<std::uint8_t, mt::TraceId::kSizeBytes>{0x01,
                                                                                0x02,
                                                                                0x03,
                                                                                0x04,
                                                                                0x05,
                                                                                0x06,
                                                                                0x07,
                                                                                0x08,
                                                                                0x09,
                                                                                0x0a,
                                                                                0x0b,
                                                                                0x0c,
                                                                                0x0d,
                                                                                0x0e,
                                                                                0x0f,
                                                                                0x10}};
    sc.span_id = mt::SpanId{std::array<std::uint8_t, mt::SpanId::kSizeBytes>{
        0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18}};
    sc.trace_flags = mt::TraceFlags{sampled ? mt::TraceFlags::kSampled : std::uint8_t{0}};
    sc.remote = remote;
    return sc;
}

mt::internal::SamplingContext MakeCtxWithParent(const mt::SpanContext& parent)
{
    mt::internal::SamplingContext ctx{};
    ctx.parent = parent;
    return ctx;
}

mt::internal::SamplingContext MakeCtxWithoutParent()
{
    return mt::internal::SamplingContext{};  // parent default-constructed → invalid
}

TEST(ParentBasedSampler, FactoryReturnsNonNullHandle)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOnSampler());
    EXPECT_NE(handle.Get(), nullptr);
}

TEST(ParentBasedSampler, NoParentDelegatesToRootAlwaysOn)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOnSampler());
    const auto ctx = MakeCtxWithoutParent();
    EXPECT_EQ(handle.Get()->ShouldSample(ctx).decision,
              mt::internal::SamplingDecision::RecordAndSample);
}

TEST(ParentBasedSampler, NoParentDelegatesToRootAlwaysOff)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOffSampler());
    const auto ctx = MakeCtxWithoutParent();
    EXPECT_EQ(handle.Get()->ShouldSample(ctx).decision, mt::internal::SamplingDecision::Drop);
}

TEST(ParentBasedSampler, SampledParentSamplesRegardlessOfRoot)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOffSampler());
    for (const bool remote : {false, true})
    {
        const auto ctx = MakeCtxWithParent(MakeParentContext(/*sampled=*/true, remote));
        EXPECT_EQ(handle.Get()->ShouldSample(ctx).decision,
                  mt::internal::SamplingDecision::RecordAndSample)
            << "remote parent: " << remote;
    }
}

// #643: this asked the root, so a trace that the caller left out was exported.
TEST(ParentBasedSampler, NotSampledParentDropsRegardlessOfRoot)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOnSampler());
    for (const bool remote : {false, true})
    {
        const auto ctx = MakeCtxWithParent(MakeParentContext(/*sampled=*/false, remote));
        EXPECT_EQ(handle.Get()->ShouldSample(ctx).decision, mt::internal::SamplingDecision::Drop)
            << "remote parent: " << remote;
    }
}

// A context with only one of the two ids is not a parent.
TEST(ParentBasedSampler, InvalidParentDelegatesToRoot)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOnSampler());
    mt::SpanContext parent = MakeParentContext(/*sampled=*/false);
    parent.span_id = mt::SpanId{};
    EXPECT_EQ(handle.Get()->ShouldSample(MakeCtxWithParent(parent)).decision,
              mt::internal::SamplingDecision::RecordAndSample);

    parent = MakeParentContext(/*sampled=*/false);
    parent.trace_id = mt::TraceId{};
    EXPECT_EQ(handle.Get()->ShouldSample(MakeCtxWithParent(parent)).decision,
              mt::internal::SamplingDecision::RecordAndSample);
}

TEST(ParentBasedSampler, DescriptionIncludesRootDescription)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOnSampler());
    ASSERT_NE(handle.Get(), nullptr);
    const std::string desc{handle.Get()->Description()};
    EXPECT_NE(desc.find("ParentBased"), std::string::npos);
    EXPECT_NE(desc.find("AlwaysOnSampler"), std::string::npos);
}

// --- TrySetRatio — ICP 0026 hot reload ----------------------------------

TEST(ParentBasedSampler, TrySetRatioForwardsToTheRoot)
{
    // parentbased_traceidratio is the deployment shape an operator most wants
    // to retune (ICP 0026 §5).
    const auto handle = mt::MakeParentBasedSampler(mt::MakeTraceIdRatioSampler(0.0));
    ASSERT_NE(handle.Get(), nullptr);
    const auto root_ctx = MakeCtxWithoutParent();
    ASSERT_EQ(handle.Get()->ShouldSample(root_ctx).decision, mt::internal::SamplingDecision::Drop);

    EXPECT_TRUE(handle.Get()->TrySetRatio(1.0));
    EXPECT_EQ(handle.Get()->ShouldSample(root_ctx).decision,
              mt::internal::SamplingDecision::RecordAndSample);

    // The ratio is for new traces: one already left out stays out.
    const auto ctx = MakeCtxWithParent(MakeParentContext(/*sampled=*/false));
    EXPECT_EQ(handle.Get()->ShouldSample(ctx).decision, mt::internal::SamplingDecision::Drop);
}

TEST(ParentBasedSampler, TrySetRatioRegeneratesTheCompositeDescription)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeTraceIdRatioSampler(0.25));
    ASSERT_NE(handle.Get(), nullptr);
    ASSERT_TRUE(handle.Get()->TrySetRatio(0.01));

    // A composite embeds its child's description, so it goes stale the moment
    // the ratio moves unless it regenerates too.
    const std::string desc{handle.Get()->Description()};
    EXPECT_NE(desc.find("ParentBased"), std::string::npos);
    EXPECT_NE(desc.find("0.010"), std::string::npos);
    EXPECT_EQ(desc.find("0.250"), std::string::npos);
}

TEST(ParentBasedSampler, TrySetRatioRefusedByARatiolessRootIsRefusedByTheChain)
{
    const auto handle = mt::MakeParentBasedSampler(mt::MakeAlwaysOnSampler());
    ASSERT_NE(handle.Get(), nullptr);
    const std::string before{handle.Get()->Description()};
    EXPECT_FALSE(handle.Get()->TrySetRatio(0.5));
    EXPECT_EQ(std::string{handle.Get()->Description()}, before);
}

}  // namespace
