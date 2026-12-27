// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Issue #666 through the shim: opentelemetry-cpp's global providers are
// statics, so after RegisterGlobally even a forked child that never touches
// telemetry lets go of the inherited Provider when it exits.

#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"

#include "adapters/otelcpp/global_registration.hpp"
#include "helpers/forked_child.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <thread>
#include <utility>

#include <opentelemetry/logs/provider.h>
#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/trace/provider.h>

namespace mt = microtel;
namespace shim = microtel::adapters::otelcpp;
namespace otel_metrics = opentelemetry::metrics;

using mt::testing::kChildSucceeded;
using mt::testing::RunInForkedChild;

MICROTEL_SANITIZERS_AFTER_THREADED_FORK();

namespace
{

/// A Provider registered globally, with all three of its pipelines running.
class ShimForkTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto provider = mt::SdkBuilder{}
                            .WithEndpoint("http://127.0.0.1:9")
                            .WithMetricInterval(std::chrono::milliseconds{50})
                            .Build();
        ASSERT_TRUE(provider.has_value()) << provider.error().message;
        shim::RegisterGlobally(std::move(*provider));
        opentelemetry::trace::Provider::GetTracerProvider()
            ->GetTracer("app")
            ->StartSpan("op")
            ->End();
        opentelemetry::logs::Provider::GetLoggerProvider()->GetLogger("app");
        m_gauge =
            otel_metrics::Provider::GetMeterProvider()->GetMeter("app")->CreateInt64ObservableGauge(
                "gauge");
    }

    void TearDown() override
    {
        m_gauge = {};
        shim::UnregisterGlobally();
    }

    opentelemetry::nostd::shared_ptr<otel_metrics::ObservableInstrument> m_gauge;
};

/// What the callback below is told and tells.
struct SlowCallback
{
    std::atomic<bool> running{false};
    std::atomic<bool> finish{false};
};

// NOLINTNEXTLINE(performance-unnecessary-value-param) — the signature is the API's
void Observe(otel_metrics::ObserverResult /*result*/, void* state)
{
    auto* const callback = static_cast<SlowCallback*>(state);
    callback->running.store(true);
    while (!callback->finish.load())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

TEST_F(ShimForkTest, NormalExitAfterRegisterGlobally)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe) — running static destructors is the test
    EXPECT_EQ(RunInForkedChild([]() -> int { std::exit(0); }), kChildSucceeded);
}

TEST_F(ShimForkTest, UnregisterGloballyInTheChild)
{
    EXPECT_EQ(RunInForkedChild(
                  []() -> int
                  {
                      shim::UnregisterGlobally();
                      std::exit(0);  // NOLINT(concurrency-mt-unsafe)
                  }),
              kChildSucceeded);
}

// Removing a callback waits for a collection that is running it. In the child
// that collection never ends.
TEST_F(ShimForkTest, ObservableReleasedWhileItsCallbackRunsInTheParent)
{
    SlowCallback callback;
    m_gauge->AddCallback(&Observe, &callback);
    while (!callback.running.load())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      m_gauge->RemoveCallback(&Observe, &callback);
                      m_gauge = {};
                      shim::UnregisterGlobally();
                      return 0;
                  }),
              kChildSucceeded);
    callback.finish.store(true);
    m_gauge->RemoveCallback(&Observe, &callback);
}

// The instrument holds the last reference to its callbacks, because the
// Provider went first, and another thread is changing them at the fork.
TEST_F(ShimForkTest, ObservableOutlivesItsProviderWhileCallbacksChange)
{
    shim::UnregisterGlobally();
    std::atomic<bool> stop{false};
    std::thread changer{[&]
                        {
                            std::array<SlowCallback, 64> states;
                            while (!stop.load())
                            {
                                for (auto& state : states)
                                {
                                    m_gauge->AddCallback(&Observe, &state);
                                }
                                for (auto& state : states)
                                {
                                    m_gauge->RemoveCallback(&Observe, &state);
                                }
                            }
                        }};
    constexpr int kForks = 100;
    for (int i = 0; i < kForks; ++i)
    {
        EXPECT_EQ(RunInForkedChild(
                      [&]
                      {
                          m_gauge->AddCallback(&Observe, nullptr);
                          m_gauge->RemoveCallback(&Observe, nullptr);
                          m_gauge = {};
                          return 0;
                      },
                      std::chrono::seconds{2}),
                  kChildSucceeded);
    }
    stop.store(true);
    changer.join();
}

}  // namespace
