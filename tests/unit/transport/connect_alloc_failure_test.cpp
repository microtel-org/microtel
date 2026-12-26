// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Connect under memory pressure (ICP 0057): fail the first allocation, then
// the second, and so on, and after each failure connect again on the same
// transport. An exception must not leave it in Connecting for good.
//
// Replaces global operator new, hence a dedicated binary. Only the calling
// thread's allocations fail: the peer and the I/O thread run in this process.

#include "microtel/error.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/reactor.hpp"
#include "microtel/internal/transport.hpp"
#include "microtel/protocol.hpp"
#include "microtel/status.hpp"

#include "helpers/fake_http1_peer.hpp"
#include "transport/epoll_reactor.hpp"
#include "transport/fallback_transport.hpp"
#include "transport/http1_transport.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <utility>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtt = microtel::transport;

using mt::testing::After;
using mt::testing::FakeHttp1Peer;
using mt::testing::Http1Reply;
using mt::testing::Http1Request;
using mt::testing::Http1Response;

namespace
{

/// This thread's allocations left to succeed before exactly one fails;
/// negative when off.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
thread_local int t_allocations_before_failure = -1;

constexpr std::chrono::seconds kPatience{20};
/// More allocations than any Connect here makes.
constexpr int kMaxAllocations = 500;

}  // namespace

// NOLINTBEGIN(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)
void* operator new(std::size_t size)
{
    if (t_allocations_before_failure >= 0 && t_allocations_before_failure-- == 0)
    {
        throw std::bad_alloc{};
    }
    // NOLINTNEXTLINE(misc-const-correctness)
    if (void* const allocated = std::malloc(size); allocated != nullptr)
    {
        return allocated;
    }
    throw std::bad_alloc{};
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t /*size*/) noexcept
{
    std::free(p);
}
// NOLINTEND(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)

namespace
{

/// Connect with the @p n-th allocation failing.
/// @return whether the failure was reached.
bool ConnectWithFailingAllocation(mti::ITransport& t, const mti::ConnectOptions& opts, int n)
{
    t_allocations_before_failure = n;
    try
    {
        (void)t.Connect(opts);
    }
    catch (const std::bad_alloc&)
    {
        t_allocations_before_failure = -1;
        return true;
    }
    return std::exchange(t_allocations_before_failure, -1) < 0;
}

using MakeTransport = std::function<std::unique_ptr<mti::ITransport>()>;

/// Every allocation of a Connect fails in turn, each on a new transport, which
/// must then connect.
void ExpectConnectSurvivesEveryAllocationFailure(const MakeTransport& make)
{
    FakeHttp1Peer peer{[](const Http1Request& request, std::size_t)
                       {
                           if (request.method == "PRI")
                           {
                               return Http1Reply{.bytes = Http1Response(400),
                                                 .after = After::Close};
                           }
                           return Http1Reply{.bytes = Http1Response(200)};
                       }};
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    mti::ConnectOptions opts;
    opts.endpoint = "http://127.0.0.1:" + std::to_string(port);
    opts.protocol = mt::Protocol::Http;
    opts.insecure = true;
    opts.connect_timeout = kPatience;

    int n = 0;
    bool failed = true;
    for (; failed && n < kMaxAllocations; ++n)
    {
        const auto t = make();
        ASSERT_NE(t, nullptr);
        failed = ConnectWithFailingAllocation(*t, opts, n);
        const auto r = t->Connect(opts);
        ASSERT_TRUE(r.has_value()) << "after allocation " << n << " failed: " << r.error().message;
        ASSERT_EQ(t->Close(kPatience), mt::Status::Completed);
    }
    EXPECT_FALSE(failed);
    EXPECT_GT(n, 1) << "no allocation failed, so nothing was tested";
}

mt::Expected<std::unique_ptr<mti::IReactor>, mt::Error> MakeEpoll()
{
    auto reactor = mtt::EpollReactor::Create();
    if (!reactor)
    {
        return mt::make_unexpected(reactor.error());
    }
    return std::unique_ptr<mti::IReactor>{std::move(*reactor)};
}

}  // namespace

TEST(ConnectAllocFailureTest, Http1)
{
    ExpectConnectSurvivesEveryAllocationFailure(
        []() -> std::unique_ptr<mti::ITransport>
        {
            auto t = mtt::Http1Transport::Create(std::move(*MakeEpoll()));
            return t ? std::move(*t) : nullptr;
        });
}

// HTTP/2 first, then the switch: every allocation of both transports' setup.
TEST(ConnectAllocFailureTest, FallbackToHttp1)
{
    ExpectConnectSurvivesEveryAllocationFailure(
        []() -> std::unique_ptr<mti::ITransport>
        {
            auto t = mtt::FallbackTransport::Create(MakeEpoll);
            return t ? std::move(*t) : nullptr;
        });
}
