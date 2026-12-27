// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// `MakeForkAware` (issue #666). What it is for, letting go of an inherited
// Provider, is tests/integration/sdk/fork_destroy_test.cpp's subject.

#include "sdk/fork_aware.hpp"

#include "helpers/forked_child.hpp"
#include "sdk/provider_registry.hpp"

#include <gtest/gtest.h>

#include <memory>

namespace mts = microtel::sdk;

using microtel::testing::kChildSucceeded;
using microtel::testing::RunInForkedChild;

namespace
{

/// Counts its destructions.
class Counted
{
public:
    explicit Counted(int& destroyed) noexcept : m_destroyed(&destroyed) {}
    ~Counted()
    {
        ++*m_destroyed;
    }
    Counted(const Counted&) = delete;
    Counted& operator=(const Counted&) = delete;
    Counted(Counted&&) = delete;
    Counted& operator=(Counted&&) = delete;

private:
    int* m_destroyed;
};

}  // namespace

TEST(ForkAwareTest, LastReferenceDestroysInTheSameProcess)
{
    int destroyed = 0;
    auto object = mts::MakeForkAware<Counted>(destroyed);
    auto other = object;
    object.reset();
    EXPECT_EQ(destroyed, 0);
    other.reset();
    EXPECT_EQ(destroyed, 1);
}

TEST(ForkAwareTest, ChildAbandonsWhatItInheritedAndDestroysItsOwn)
{
    int destroyed = 0;
    auto object = mts::MakeForkAware<Counted>(destroyed);

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      object.reset();
                      if (destroyed != 0)
                      {
                          return 1;
                      }
                      (void)mts::MakeForkAware<Counted>(destroyed);
                      return destroyed == 1 ? 0 : 2;
                  }),
              kChildSucceeded);

    object.reset();
    EXPECT_EQ(destroyed, 1);
}

// The process id has not changed here, as in a child that was given an
// ancestor's: the count of handler runs has to tell.
TEST(ForkAwareTest, HandlerRunAloneMarksAFork)
{
    int destroyed = 0;
    auto first = mts::MakeForkAware<Counted>(destroyed);
    auto second = mts::MakeForkAware<Counted>(destroyed);
    const mts::ProcessMark mark;
    EXPECT_FALSE(mark.Inherited());

    mts::MarkForkedChildProviders();

    EXPECT_TRUE(mark.Inherited());
    EXPECT_FALSE(mts::ProcessMark{}.Inherited());
    first.reset();
    second.reset();
    EXPECT_EQ(destroyed, 0);
}
