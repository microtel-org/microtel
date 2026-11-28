// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/attribute.hpp"

#include <cstddef>
#include <span>
#include <vector>

namespace microtel::sdk
{

/// @brief Owned, order-insensitive attribute set — the key the metric
/// aggregation map is keyed on (M12, `docs/metrics-design.md` §9).
///
/// Built from a borrowed `AttributeSpan` by copying the pairs, sorting them by
/// key (so equality is order-insensitive), and precomputing a hash that is
/// commutative across pairs. Duplicate keys are kept, not merged. `HashOf` /
/// `MatchesSpan` let the aggregation map probe with a borrowed span (an
/// `AttributeProbe`) without first materialising an `AttributeSet`.
///
/// Rule of zero: value-semantic members; copy/move/destroy are implicit.
///
/// @threadsafety Const methods are thread-safe; an instance is otherwise
///               externally synchronised (it lives under the per-instrument
///               lock in the aggregation store).
class AttributeSet
{
public:
    AttributeSet() noexcept = default;

    /// @brief Copy + normalise a borrowed attribute span into an owned key.
    explicit AttributeSet(AttributeSpan attrs);

    [[nodiscard]] std::size_t Hash() const noexcept
    {
        return m_hash;
    }

    [[nodiscard]] std::span<const KeyValue> Pairs() const noexcept
    {
        return {m_pairs.data(), m_pairs.size()};
    }

    /// @note Not `noexcept`: string/variant comparison is not formally
    ///       no-throw (it does not throw in practice).
    [[nodiscard]] bool operator==(const AttributeSet& other) const;

    /// @brief Hash of a borrowed span, equal to `AttributeSet(attrs).Hash()`
    /// for the same (unordered) attributes — enables heterogeneous lookup.
    [[nodiscard]] static std::size_t HashOf(AttributeSpan attrs);

    /// @brief True if this set equals `AttributeSet(attrs)`, without building
    /// it. Used to confirm a hash-bucket hit during lookup.
    /// @pre `HasDistinctKeys(attrs)`. A span with a duplicate key may match a
    ///      set it would not equal; build the set to compare such a span.
    [[nodiscard]] bool MatchesSpan(AttributeSpan attrs) const;

    /// @brief True if no key appears twice in @p attrs: the precondition for
    /// comparing @p attrs by `MatchesSpan` rather than by building a set.
    [[nodiscard]] static bool HasDistinctKeys(AttributeSpan attrs);

private:
    std::vector<KeyValue> m_pairs;  ///< sorted by key
    std::size_t m_hash = 0;
};

/// @brief A lookup key for a map keyed on `AttributeSet`: a borrowed span and
/// its precomputed `AttributeSet::HashOf`, so the hash can be computed before
/// the map's lock is taken and nothing is copied to find an existing entry.
///
/// Compares (through `AttributeSetEqual`) exactly as `AttributeSet(span)`
/// would only when `AttributeSet::HasDistinctKeys(span)`; build the set for
/// any other span.
///
/// @note `span` is borrowed: a probe must not outlive the attributes it views.
struct AttributeProbe
{
    AttributeSpan span;
    std::size_t hash = 0;  ///< `AttributeSet::HashOf(span)`
};

/// @brief Transparent hash functor for unordered containers keyed on
/// `AttributeSet`, which also accepts an `AttributeProbe`.
struct AttributeSetHash
{
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(const AttributeSet& set) const noexcept
    {
        return set.Hash();
    }

    [[nodiscard]] std::size_t operator()(const AttributeProbe& probe) const noexcept
    {
        return probe.hash;
    }
};

/// @brief Transparent equality for unordered containers keyed on
/// `AttributeSet`: with `AttributeSetHash`, it lets `find` take an
/// `AttributeProbe` (heterogeneous lookup).
struct AttributeSetEqual
{
    using is_transparent = void;

    [[nodiscard]] bool operator()(const AttributeSet& lhs, const AttributeSet& rhs) const
    {
        return lhs == rhs;
    }

    [[nodiscard]] bool operator()(const AttributeProbe& probe, const AttributeSet& set) const
    {
        return set.Hash() == probe.hash && set.MatchesSpan(probe.span);
    }

    [[nodiscard]] bool operator()(const AttributeSet& set, const AttributeProbe& probe) const
    {
        return (*this)(probe, set);
    }
};

/// @brief Default maximum number of distinct attribute sets per instrument,
/// matching the OpenTelemetry SDK recommendation.
constexpr std::size_t kDefaultMaxCardinality = 2000;

/// @brief Returns the stable "overflow series" key used when an instrument's
/// cardinality limit is exceeded (OTel attribute: `otel.metric.overflow=true`).
/// @note The returned reference is valid for the lifetime of the process.
[[nodiscard]] const AttributeSet& OverflowAttributeSet();

}  // namespace microtel::sdk
