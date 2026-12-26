// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests: TransportShutdown (`src/exporter/transport_shutdown.hpp`), as
// `Provider::Connect` uses it (ICP 0057). The exporter workers' use of it is
// in otlp_exporter_test.cpp.

#include "exporter/transport_shutdown.hpp"

#include "microtel/status.hpp"

#include "mocks/mock_transport.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <future>

namespace mt = microtel;
namespace mte = microtel::exporter;
namespace mtmk = microtel::testing;

namespace
{

constexpr std::chrono::milliseconds kNow{0};
constexpr std::chrono::seconds kPatience{20};

}  // namespace

TEST(TransportShutdownTest, NoUsers_ProviderCloses)
{
    mtmk::MockTransport transport;
    mte::TransportShutdown shutdown{transport};
    ASSERT_TRUE(shutdown.TryEnter());
    shutdown.Leave();
    EXPECT_EQ(transport.close_call_count, 0) << "leaving must not close before Shutdown";
    EXPECT_EQ(shutdown.Close(kNow), mt::Status::Completed);
    EXPECT_EQ(transport.close_call_count, 1);
}

TEST(TransportShutdownTest, AfterClose_NobodyEnters)
{
    mtmk::MockTransport transport;
    mte::TransportShutdown shutdown{transport};
    (void)shutdown.Close(kNow);
    EXPECT_FALSE(shutdown.TryEnter());
}

TEST(TransportShutdownTest, UserOutlastsTheTimeout_UserCloses)
{
    mtmk::MockTransport transport;
    mte::TransportShutdown shutdown{transport};
    ASSERT_TRUE(shutdown.TryEnter());
    EXPECT_EQ(shutdown.Close(kNow), mt::Status::TimedOut);
    EXPECT_FALSE(shutdown.TryEnter());
    EXPECT_EQ(transport.close_call_count, 0) << "closed under a user";
    shutdown.Leave();
    EXPECT_EQ(transport.close_call_count, 1);
}

TEST(TransportShutdownTest, UserLeavesInTime_ProviderWaitsForItAndCloses)
{
    mtmk::MockTransport transport;
    mte::TransportShutdown shutdown{transport};
    ASSERT_TRUE(shutdown.TryEnter());
    auto closed = std::async(std::launch::async, [&shutdown] { return shutdown.Close(kPatience); });
    while (shutdown.TryEnter())  // until Close has begun
    {
        shutdown.Leave();
    }
    shutdown.Leave();
    EXPECT_EQ(closed.get(), mt::Status::Completed);
    EXPECT_EQ(transport.close_call_count, 1);
}
