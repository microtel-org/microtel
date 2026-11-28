// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Behavioural tests for SeriesTable — the series map behind every synchronous
// metric storage (docs/metrics-design.md §9).
//
// Contract under test: `Update` finds an existing series from the borrowed
// span (by hash and probe, without building a key) exactly when the
// `AttributeSet` built from that span equals the series' key, so a lookup
// never creates a second series for one attribute set:
//  - spans in any order find one series;
//  - the empty span is one series;
//  - a span with duplicate keys (looked up by building its set) finds its
//    own series again;
//  - a full table folds new attribute sets into the one overflow series.

#include "sdk/metric_series_table.hpp"

#include "microtel/attribute.hpp"

#include "sdk/metric_attribute_set.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mts = microtel::sdk;

namespace
{

struct Count
{
    int value = 0;
};

struct Row
{
    mts::AttributeSet key;
    int value = 0;
};

mt::KeyValue Kv(std::string key, mt::AttributeValue value)
{
    return mt::KeyValue{.key = std::move(key), .value = std::move(value)};
}

/// Adds one to the series of @p attrs; returns whether the call created it.
bool Bump(mts::SeriesTable<Count>& table, const std::vector<mt::KeyValue>& attrs)
{
    bool created = false;
    table.Update(mt::AttributeSpan{attrs},
                 [&created](Count& point, bool inserted)
                 {
                     created = inserted;
                     ++point.value;
                 });
    return created;
}

std::vector<Row> Rows(mts::SeriesTable<Count>& table)
{
    std::vector<Row> rows;
    table.Collect(std::chrono::system_clock::now(),
                  /*reset=*/false,
                  rows,
                  [](const mts::AttributeSet& key,
                     const Count& point,
                     std::chrono::system_clock::time_point /*previous*/)
                  { return Row{.key = key, .value = point.value}; });
    return rows;
}

}  // namespace

TEST(SeriesTableTest, SpansInAnyOrderShareOneSeries)
{
    mts::SeriesTable<Count> table{mts::kDefaultMaxCardinality, nullptr};
    const std::vector<mt::KeyValue> ordered{
        Kv("a", std::int64_t{1}), Kv("b", std::string{"x"}), Kv("c", 0.5), Kv("d", true)};
    const std::vector<mt::KeyValue> shuffled{
        Kv("d", true), Kv("b", std::string{"x"}), Kv("a", std::int64_t{1}), Kv("c", 0.5)};

    EXPECT_TRUE(Bump(table, ordered));
    EXPECT_FALSE(Bump(table, shuffled));
    EXPECT_FALSE(Bump(table, ordered));

    const auto rows = Rows(table);
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(rows[0].value, 3);
    EXPECT_TRUE(rows[0].key == mts::AttributeSet{mt::AttributeSpan{ordered}});
}

TEST(SeriesTableTest, EmptySpanIsOneSeries)
{
    mts::SeriesTable<Count> table{mts::kDefaultMaxCardinality, nullptr};
    const std::vector<mt::KeyValue> empty;
    const std::vector<mt::KeyValue> one{Kv("a", std::int64_t{1})};

    EXPECT_TRUE(Bump(table, empty));
    EXPECT_TRUE(Bump(table, one));
    EXPECT_FALSE(Bump(table, empty));

    const auto rows = Rows(table);
    ASSERT_EQ(rows.size(), 2U);
    for (const auto& row : rows)
    {
        EXPECT_EQ(row.value, row.key.Pairs().empty() ? 2 : 1);
    }
}

TEST(SeriesTableTest, SpanWithDuplicateKeysFindsItsSeriesAgain)
{
    mts::SeriesTable<Count> table{mts::kDefaultMaxCardinality, nullptr};
    const std::vector<mt::KeyValue> duplicated{
        Kv("a", std::int64_t{1}), Kv("b", true), Kv("a", std::int64_t{2})};
    const std::vector<mt::KeyValue> distinct{
        Kv("a", std::int64_t{1}), Kv("b", true), Kv("c", std::int64_t{2})};

    EXPECT_TRUE(Bump(table, duplicated));
    EXPECT_FALSE(Bump(table, duplicated));
    EXPECT_TRUE(Bump(table, distinct));
    EXPECT_FALSE(Bump(table, distinct));

    const auto rows = Rows(table);
    ASSERT_EQ(rows.size(), 2U);
    EXPECT_EQ(rows[0].value, 2);
    EXPECT_EQ(rows[1].value, 2);
}

TEST(SeriesTableTest, FullTableFoldsNewSetsIntoTheOverflowSeries)
{
    mts::SeriesTable<Count> table{1, nullptr};
    const std::vector<mt::KeyValue> first{Kv("a", std::int64_t{1})};
    const std::vector<mt::KeyValue> second{Kv("a", std::int64_t{2})};
    const std::vector<mt::KeyValue> third{Kv("a", std::int64_t{3})};

    EXPECT_TRUE(Bump(table, first));
    EXPECT_TRUE(Bump(table, second)) << "the first use of the overflow series creates it";
    EXPECT_FALSE(Bump(table, third));
    EXPECT_FALSE(Bump(table, second));
    EXPECT_FALSE(Bump(table, first));

    const auto rows = Rows(table);
    ASSERT_EQ(rows.size(), 2U);
    for (const auto& row : rows)
    {
        const bool overflow = row.key == mts::OverflowAttributeSet();
        EXPECT_EQ(row.value, overflow ? 3 : 2);
    }
}
