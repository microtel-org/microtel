// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/resource.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace microtel::sdk
{

/// Up to this many groups, a drained record finds its group by a scan; past
/// it, through a hash map. An in-process drain has one group per scope, rarely
/// more than a few, and a scan of a handful of pointers beats hashing two
/// strings. A concentrator's has one per leaf in the drain, about fifty at the
/// default batch size and ten spans per payload, where the scan was
/// O(records x groups).
inline constexpr std::size_t kScanGroupLimit = 8;

/// What a drained record is grouped by (ICP 0023, design §3.6). The scope
/// strings are borrowed from the batch.
struct GroupKey
{
    const Resource* resource = nullptr;
    std::string_view name;
    std::string_view version;

    [[nodiscard]] bool operator==(const GroupKey&) const noexcept = default;
};

struct GroupKeyHash
{
    [[nodiscard]] std::size_t operator()(const GroupKey& key) const noexcept
    {
        // boost::hash_combine's mix: the golden-ratio constant and two shifts.
        constexpr auto kGolden = static_cast<std::size_t>(0x9e3779b97f4a7c15ULL);
        constexpr unsigned kLeft = 6;
        constexpr unsigned kRight = 2;
        std::size_t h = std::hash<const Resource*>{}(key.resource);
        for (const std::string_view s : {key.name, key.version})
        {
            h ^= std::hash<std::string_view>{}(s) + kGolden + (h << kLeft) + (h >> kRight);
        }
        return h;
    }
};

/// @brief The group of each record of one drain, in first-seen order.
///
/// A scan while there are at most `kScanGroupLimit` groups, then a hash map.
/// Kept per worker thread and cleared between drains, so a concentrator's
/// map reuses its buckets rather than allocating them for every drain.
class GroupIndex
{
public:
    /// @brief The index of @p key's group, adding it as the next group if it
    ///        is new; a new group's index is the previous group count.
    /// @throws std::bad_alloc if the index cannot grow. The keys and the map
    ///         may then disagree, so call `Clear` before using it again.
    [[nodiscard]] std::size_t FindOrAdd(const GroupKey& key)
    {
        // A group's records tend to arrive together (one leaf payload's
        // spans, a burst from one scope), so the last record's group is
        // tried first.
        if (m_last < m_keys.size() && m_keys[m_last] == key)
        {
            return m_last;
        }
        m_last = m_keys.size() > kScanGroupLimit ? FindOrAddHashed(key) : FindOrAddScanned(key);
        return m_last;
    }

    /// @brief Forget every key, keeping the storage. Required after
    ///        `FindOrAdd` throws.
    void Clear() noexcept
    {
        m_keys.clear();
        m_map.clear();
        m_last = 0;
    }

private:
    [[nodiscard]] std::size_t FindOrAddScanned(const GroupKey& key)
    {
        if (const auto it = std::ranges::find(m_keys, key); it != m_keys.end())
        {
            return static_cast<std::size_t>(std::distance(m_keys.begin(), it));
        }
        m_keys.push_back(key);
        if (m_keys.size() > kScanGroupLimit)
        {
            // Past the limit: every key so far goes into the map.
            for (std::size_t i = 0; i < m_keys.size(); ++i)
            {
                m_map.emplace(m_keys[i], i);
            }
        }
        return m_keys.size() - 1;
    }

    [[nodiscard]] std::size_t FindOrAddHashed(const GroupKey& key)
    {
        const auto [it, added] = m_map.try_emplace(key, m_keys.size());
        if (added)
        {
            m_keys.push_back(key);
        }
        return it->second;
    }

    std::vector<GroupKey> m_keys;                                   ///< by group index
    std::unordered_map<GroupKey, std::size_t, GroupKeyHash> m_map;  ///< past the limit only
    std::size_t m_last = 0;  ///< the group the previous record joined
};

}  // namespace microtel::sdk
