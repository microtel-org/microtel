// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/attribute.hpp"
#include "microtel/internal/clock.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/resource.hpp"

#include "sdk/leaf_boot.hpp"
#include "sdk/leaf_time.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace microtel::sdk
{

/// @brief Hash for string-keyed maps looked up by `std::string_view`, so a
///        lookup costs no key copy.
struct TransparentStringHash
{
    using is_transparent = void;
    [[nodiscard]] std::size_t operator()(std::string_view s) const noexcept
    {
        return std::hash<std::string_view>{}(s);
    }
};

/// How many negative settings answers the receiver keeps (issue #343): enough
/// to spare the resolver a repeat question from a handful of unconfigured
/// leaves, small enough that a flood of ids costs little.
inline constexpr std::uint32_t kUnknownLeafCacheSize = 256;
/// How long a negative answer is used before the resolver is asked again, so
/// a leaf configured later is accepted within this time.
inline constexpr std::chrono::seconds kUnknownLeafTtl{60};

/// @brief A leaf's effective configuration: its static `leaves` entry with
///        the resolver's answer merged over it (§4.3). Resolved once per table
///        entry and shared, immutable, by every payload of that leaf.
struct LeafSettings
{
    /// Whether the static table or the resolver knows the leaf; an unknown
    /// leaf is governed by `unknown_leaf` (§4.4).
    bool configured = false;
    /// Unset: the receiver's `default_time_mode` (§5.1).
    std::optional<LeafTimeMode> time_mode;
    /// Layer 3 of §4.4: the configured Resource, file then code then resolver.
    std::vector<KeyValue> resource;
};

/// @brief A boot-relative payload's sample for its leaf's anchor (§5.4).
struct AnchorSample
{
    std::int64_t offset = 0;  ///< `b = R - E`
    std::int64_t at = 0;      ///< `R`
    std::int64_t window = 0;  ///< `boot_anchor_window`, in nanoseconds
};

/// @brief The Resource of a payload whose sequence is not decided yet: cached
///        only if it is accepted, so that a stale or duplicate one changes
///        nothing (`docs/leaf-metrics-logs-design.md` §4.3).
struct ResourceOffer
{
    std::uint64_t declared_hash = 0;
    std::shared_ptr<const Resource> resource;
};

/// @brief What `LeafTable::ObserveBoot` decided about one payload.
struct BootUpdate
{
    BootDecision decision;
    /// Which of the leaf's table entries decided it: a leaf evicted and met
    /// again has a later one, and its boot epochs start afresh in it.
    std::uint64_t incarnation = 0;
    /// The anchor `B` after the payload's sample, when it brought one and was
    /// taken; for a late logs payload, the anchor as it was, if there is one.
    /// Unset for a stale or dropped payload, which touches no anchor.
    std::optional<std::int64_t> anchor;
    /// The leaf's Resource, when the payload brought one and was accepted.
    std::shared_ptr<const Resource> resource;
};

/// @brief A leaf-table entry that was evicted.
struct EvictedLeaf
{
    std::string id;
    std::uint64_t incarnation = 0;  ///< as `BootUpdate::incarnation`
};

/// @brief What `LeafTable::Lookup` found for one leaf.
struct LeafHit
{
    /// As `LeafTable::Settings` returns them: null when there is no entry or
    /// it has none.
    std::shared_ptr<const LeafSettings> settings;
    /// As `LeafTable::Find` returns it: null on a miss or a changed
    /// declaration.
    std::shared_ptr<const Resource> resource;
};

/// @brief The leaf receiver's bounded per-leaf state
///        (`docs/leaf-concentrator-design.md` §4.5).
///
/// One entry per leaf id: the leaf's settings (so a resolver is asked once
/// per entry), its resolved Resource with a hash of the Resource the leaf
/// declared (so a changed declaration, a firmware update, is noticed and
/// resolved again), its boot-relative anchor (§5.4), and when it was last
/// seen, and its boot and sequence state with the cached metrics start
/// (`docs/leaf-metrics-logs-design.md` §4.3). Eviction loses only this cached
/// state: the next payload from that leaf resolves its settings and Resource
/// again, re-anchors and starts a new boot epoch, and a queued record keeps
/// its Resource alive through its own `shared_ptr`.
///
/// Two bounds, both applied when an entry is inserted, so an idle
/// concentrator costs no timer thread:
/// - `idle_timeout`: entries not seen for longer than it are evicted first;
/// - `max_leaves`: inserting into a full table then evicts the least recently
///   seen.
///
/// Every call that may insert takes an optional `evicted` list, to which it
/// appends the entries it evicted, so the caller can drop what it holds for
/// them once the lock is released (the leaf metrics queue's snapshots,
/// `docs/leaf-metrics-logs-design.md` §4.2).
///
/// @threadsafety Thread-safe. One mutex, held only for the lookup or update
///               itself and never across a call out, so the receiver's
///               "at most one non-leaf lock" rule holds
///               (`docs/threading-model.md` §4 rule 2).
class LeafTable
{
public:
    using TimePoint = internal::TimePointSteady;

    /// @param max_leaves   the most entries the table holds; at least 1.
    /// @param idle_timeout entries not seen for longer than this are evicted
    ///                     on the next insert; zero or negative disables it.
    explicit LeafTable(
        std::uint32_t max_leaves,
        std::chrono::nanoseconds idle_timeout = std::chrono::nanoseconds::zero()) noexcept;

    /// @brief The settings cached for @p id, marking the entry seen at @p now.
    /// @return the settings, or nullptr if there is no entry or it has none.
    /// @throws std::bad_alloc if the lookup key cannot be built.
    [[nodiscard]] std::shared_ptr<const LeafSettings> Settings(std::string_view id, TimePoint now);

    /// @brief `Settings` and `Find` in one acquisition of the lock: what
    ///        `Ingest` reads for a leaf it has seen, so a cached leaf costs one
    ///        lock, not two. Marks the entry seen at @p now; inserts nothing.
    /// @throws std::bad_alloc if the lookup key cannot be built.
    [[nodiscard]] LeafHit Lookup(std::string_view id, std::uint64_t declared_hash, TimePoint now);

    /// @brief Cache @p settings for @p id, inserting an entry if there is none.
    ///
    /// If the entry already has settings — another thread resolved the same
    /// leaf first (§3.5) — these are discarded and the existing ones returned.
    ///
    /// @return the settings now cached for @p id.
    /// @throws std::bad_alloc if the entry cannot be allocated.
    [[nodiscard]] std::shared_ptr<const LeafSettings> AdoptSettings(
        std::string_view id,
        std::shared_ptr<const LeafSettings> settings,
        TimePoint now,
        std::vector<EvictedLeaf>* evicted = nullptr);

    /// @brief The cached Resource for @p id, if it was resolved from a
    ///        declaration with the same @p declared_hash. Marks the entry seen.
    /// @return the Resource, or nullptr on a miss or a changed declaration.
    /// @throws std::bad_alloc if the lookup key cannot be built.
    [[nodiscard]] std::shared_ptr<const Resource> Find(std::string_view id,
                                                       std::uint64_t declared_hash,
                                                       TimePoint now = {});

    /// @brief Cache @p resource for @p id, inserting an entry if there is none.
    ///
    /// If an entry for @p id with the same @p declared_hash is already there —
    /// another thread resolved the same leaf first (§3.5) — this insert is
    /// discarded and the existing Resource is returned, so both threads
    /// enqueue under one Resource. An entry with a different hash is replaced.
    ///
    /// @return the Resource now cached for @p id.
    /// @throws std::bad_alloc if the entry cannot be allocated.
    [[nodiscard]] std::shared_ptr<const Resource> Insert(
        std::string_view id,
        std::uint64_t declared_hash,
        std::shared_ptr<const Resource> resource,
        TimePoint now = {},
        std::vector<EvictedLeaf>* evicted = nullptr);

    /// @brief `Insert` for an accepted payload, which must not fail: caches
    ///        @p offer's Resource only if @p id still has an entry, so nothing
    ///        is allocated or evicted. An entry evicted meanwhile is left to
    ///        the leaf's next payload.
    /// @return the Resource now cached for @p id, or @p offer's own.
    [[nodiscard]] std::shared_ptr<const Resource> Cache(std::string_view id,
                                                        const ResourceOffer& offer,
                                                        TimePoint now) noexcept;

    /// @brief Decide what one payload is against @p id's boot and sequence
    ///        state (`docs/leaf-metrics-logs-design.md` §4.3), update it, and
    ///        add the payload's boot-relative @p sample to the anchor (§5.4),
    ///        inserting an entry if there is none (the leaf was evicted after
    ///        its settings were read).
    ///
    /// One acquisition of the lock, so no payload's sample can land in an
    /// epoch other than the one it was decided in. The anchor is keyed on the
    /// boot epoch: a reboot discards the previous boot's samples whether or
    /// not the leaf sends a `boot_id`. A payload that is not accepted — a
    /// previous boot's, a duplicate, a late one — adds no sample. Nor does a
    /// late logs payload that is accepted: it gets the anchor as it is.
    ///
    /// @param start_candidate the metrics start the payload sets if it is the
    ///        first accepted of its boot epoch to offer one.
    /// @param offer the payload's Resource, cached as `Insert` would if the
    ///        payload is accepted; borrowed, null for none.
    /// @throws std::bad_alloc if the entry cannot be allocated.
    [[nodiscard]] BootUpdate ObserveBoot(std::string_view id,
                                         const BootObservation& observation,
                                         std::optional<std::int64_t> start_candidate,
                                         const std::optional<AnchorSample>& sample,
                                         TimePoint now,
                                         std::vector<EvictedLeaf>* evicted = nullptr,
                                         const ResourceOffer* offer = nullptr);

    /// @brief How many leaves the table holds now.
    [[nodiscard]] std::uint64_t Size() const noexcept;

    /// @brief How many entries have been evicted, for room or for idleness, ever.
    [[nodiscard]] std::uint64_t Evicted() const noexcept;

    /// @brief How many evicted entries held a cached metrics start, which the
    ///        leaf's next payload sets again (`metric_starts_remapped`).
    [[nodiscard]] std::uint64_t StartsRemapped() const noexcept;

private:
    struct Entry
    {
        std::string id;
        std::uint64_t incarnation = 0;
        std::shared_ptr<const LeafSettings> settings;
        std::uint64_t declared_hash = 0;
        std::shared_ptr<const Resource> resource;
        BootAnchor anchor;
        LeafBootState boot;
        TimePoint last_seen{};
    };
    using Recency = std::list<Entry>;  ///< front = most recently seen

    /// `Insert`'s rule for one entry. Lock held.
    [[nodiscard]] static const std::shared_ptr<const Resource>& Adopt(
        Entry& entry,
        std::uint64_t declared_hash,
        std::shared_ptr<const Resource> resource) noexcept;

    /// The entry for @p id marked seen at @p now, or nullptr. Lock held.
    [[nodiscard]] Entry* Touch(std::string_view id, TimePoint now);
    /// The entry for @p id marked seen, inserted if absent after evicting the
    /// idle entries and, if still full, the least recently seen. Lock held.
    [[nodiscard]] Entry& TouchOrInsert(std::string_view id,
                                       TimePoint now,
                                       std::vector<EvictedLeaf>* evicted);
    /// Evict the least recently seen entry. Lock held; the table is not empty.
    void EvictOldest(std::vector<EvictedLeaf>* evicted);
    /// Evict every entry idle for longer than the timeout. Lock held.
    void EvictIdle(TimePoint now, std::vector<EvictedLeaf>* evicted);

    std::uint32_t m_max_leaves;
    std::chrono::nanoseconds m_idle_timeout;
    mutable std::mutex m_mu;
    Recency m_recency;
    std::unordered_map<std::string, Recency::iterator, TransparentStringHash, std::equal_to<>>
        m_index;
    std::uint64_t m_evicted = 0;
    std::uint64_t m_starts_remapped = 0;
    std::uint64_t m_incarnations = 0;  ///< entries ever inserted
};

/// @brief The leaf ids whose settings answer was "not configured", for a
///        receiver that rejects unknown leaves (issue #343; design §4.5).
///
/// Kept apart from the `LeafTable`, so a burst of unknown ids can evict only
/// other negative answers, never a leaf the receiver accepts along with its
/// Resource and boot anchor. An answer is used for at most `ttl` from when it
/// was cached, however often the leaf is seen, so a leaf configured later is
/// accepted within that time; when the cache is full, the oldest answer goes.
/// Losing an answer costs only a repeat resolver call.
///
/// @threadsafety Thread-safe. One mutex, held only for the lookup or update
///               itself; never taken together with the `LeafTable`'s.
class UnknownLeafCache
{
public:
    using TimePoint = internal::TimePointSteady;

    /// @param capacity the most answers kept; at least 1.
    /// @param ttl      how long an answer is used after it is cached.
    UnknownLeafCache(std::uint32_t capacity, std::chrono::nanoseconds ttl) noexcept;

    /// @brief Whether @p id has a negative answer no older than the TTL at
    ///        @p now. An expired answer is dropped.
    /// @throws std::bad_alloc if the lookup key cannot be built.
    [[nodiscard]] bool Contains(std::string_view id, TimePoint now);

    /// @brief Cache a negative answer for @p id at @p now, first dropping the
    ///        expired answers and then, if still full, the oldest. If @p id
    ///        already has one (two threads raced on it), that one is kept.
    /// @throws std::bad_alloc if the entry cannot be allocated.
    void Insert(std::string_view id, TimePoint now);

    /// @brief How many answers the cache holds now.
    [[nodiscard]] std::uint64_t Size() const noexcept;

private:
    struct Answer
    {
        std::string id;
        TimePoint at{};
    };
    using Age = std::list<Answer>;  ///< front = oldest

    /// Drop the answer at @p it. Lock held.
    void Erase(Age::iterator it) noexcept;

    std::uint32_t m_capacity;
    std::chrono::nanoseconds m_ttl;
    mutable std::mutex m_mu;
    Age m_age;
    std::unordered_map<std::string, Age::iterator, TransparentStringHash, std::equal_to<>> m_index;
};

}  // namespace microtel::sdk
