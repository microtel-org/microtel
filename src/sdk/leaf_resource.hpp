// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/attribute.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/resource.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

/// @file
/// The pure parts of the leaf receiver: reading the reserved wire attributes
/// (`docs/leaf-concentrator-design.md` §3.8), the payload checks of §3.4 that
/// need them, and the Resource merge of §4.4 with the budget of §4.5.

namespace microtel::sdk
{

/// The prefix of every reserved wire attribute (§3.8). Keys under it are read
/// and removed before a leaf's Resource is resolved.
inline constexpr std::string_view kLeafReservedPrefix = "microtel.leaf.";

/// The wire-contract version of a trace payload (§3.4).
inline constexpr std::int64_t kLeafProtoVersion = 1;

/// The wire-contract version of a metrics or logs payload (ICP 0050
/// Decision 4).
inline constexpr std::int64_t kLeafSignalsProtoVersion = 2;

/// Longest leaf id accepted, in bytes (§3.7, `max_leaf_id_bytes`).
inline constexpr std::size_t kMaxLeafIdBytes = 128;

/// @brief The reserved attributes of one ResourceSpans, ResourceMetrics or
///        ResourceLogs
///        (§3.8; `docs/leaf-metrics-logs-design.md` §2.3).
struct LeafWireInfo
{
    std::optional<std::int64_t> proto;
    std::optional<std::int64_t> signal;
    std::optional<std::int64_t> seq;
    std::optional<std::int64_t> time_mode;
    std::optional<std::int64_t> encode_time;
    std::optional<std::int64_t> sync_age;
    std::optional<std::int64_t> boot_id;
    std::optional<std::int64_t> dropped_spans;
    std::optional<std::int64_t> dropped_items;
    std::optional<std::int64_t> dropped_measurements;
    std::optional<std::int64_t> dropped_logs;
    /// Log bodies the leaf cut short. Read, so that a wrong type is refused,
    /// but reported nowhere: the records themselves are delivered.
    std::optional<std::int64_t> truncated_bodies;
    /// A reserved key this concentrator knows carried a non-integer value.
    bool wrong_type = false;
    /// Any `microtel.leaf.*` key was present, known or not. A ResourceSpans
    /// with none is undeclared: a full node's (ICP 0036).
    bool declared = false;
};

/// @brief Read the reserved attributes out of a declared Resource.
[[nodiscard]] LeafWireInfo ReadWireInfo(const std::vector<KeyValue>& resource) noexcept;

/// @brief The time mode a payload of @p signal declares, if its reserved
///        attributes pass §3.4: the envelope, a `time_mode` in range, and the
///        attributes §5 requires for that mode.
///
/// The envelope (ICP 0050 Decisions 4-5): a trace payload declares
/// `microtel.leaf.proto` 1 and no `microtel.leaf.signal`; a metrics or logs
/// payload declares proto 2, its own signal (1 or 2) and a
/// `microtel.leaf.seq` of at least 1. A boot-relative trace payload needs a
/// `boot_id`; a metrics or logs one carries it only when it is non-zero.
///
/// A payload with no reserved key at all is admitted provisionally as
/// `LeafTimeMode::Unix`, which `TimeModeAllowed` then accepts only from a
/// sender configured `Unix` (ICP 0036, §5.6). `Unix` is never read from the
/// wire: a declared `time_mode` of 3 is malformed.
/// @return nullopt when the payload is malformed.
[[nodiscard]] std::optional<LeafTimeMode> CheckWireInfo(const LeafWireInfo& info,
                                                        LeafSignal signal) noexcept;

/// @brief Whether a leaf whose config says @p configured may send a payload in
///        @p declared mode (§5.1). Unset is `auto`: every declared mode is
///        allowed. A set mode allows itself and `ConcentratorStamped`, which
///        every mode degrades to. An undeclared payload (@p declared `Unix`)
///        is allowed only when @p configured is `Unix`, never under `auto`
///        (ICP 0036).
[[nodiscard]] bool TimeModeAllowed(LeafTimeMode declared,
                                   std::optional<LeafTimeMode> configured) noexcept;

/// @brief A hash of the leaf-declared Resource, reserved keys excluded, so a
///        changed declaration is noticed and resolved again (§4.5). The
///        reserved keys change with every payload (`encode_time`) and must
///        not count.
[[nodiscard]] std::uint64_t HashDeclaredResource(const std::vector<KeyValue>& resource) noexcept;

/// @brief What one attribute costs against `max_leaf_resource_bytes`: its key
///        plus its value, a string by its bytes, a numeric or boolean value by
///        its width, an array by the sum of its elements (§4.5).
[[nodiscard]] std::size_t AttributeBytes(const KeyValue& kv) noexcept;

/// @brief The layers of a leaf's Resource, lowest precedence first (§4.4).
struct LeafResourceLayers
{
    /// 1. `leaf_defaults.resource`.
    const std::vector<KeyValue>* defaults = nullptr;
    /// 2. The leaf's own Resource from the payload; reserved keys are skipped.
    const std::vector<KeyValue>* declared = nullptr;
    /// 3. The leaf's configured `resource`, or nullptr for an unconfigured leaf.
    const std::vector<KeyValue>* configured = nullptr;
    /// 4. `leaf_id_attribute`; empty to write no id.
    std::string_view id_key;
    std::string_view leaf_id;
    /// `max_leaf_resource_bytes`, or `max_node_resource_bytes` for an entry
    /// whose effective time mode is `Unix` (ICP 0036).
    std::size_t budget = 0;
};

/// @brief A resolved leaf Resource and what the budget cost.
struct ResolvedLeafResource
{
    std::shared_ptr<const Resource> resource;
    /// Leaf-declared attributes dropped to stay within the budget.
    std::uint64_t attributes_dropped = 0;
};

/// @brief Merge the layers into one Resource (§4.4), with `service.name` set
///        to `unknown_service` if no layer names it.
///
/// Leaf-declared attributes are admitted in payload order while the merged
/// Resource stays within the budget; one that would push it over is dropped
/// and counted (§4.5). Declared keys that a higher layer overrides cost
/// nothing and are never dropped. The configured layers are the operator's own
/// and were checked against the budget at `Build()`.
///
/// @throws std::bad_alloc if the Resource cannot be built.
[[nodiscard]] ResolvedLeafResource ResolveLeafResource(const LeafResourceLayers& layers);

/// @brief Merge a resolver's Resource answer over a leaf's static configured
///        Resource (§4.3): per key, the answer wins.
///
/// Keys under `microtel.leaf.` and @p fixed's `id_key` are ignored, as a
/// resolver answer cannot be refused at `Build()` the way a configured table
/// is (§4.4). An answer key that would take the fixed layers — the defaults,
/// the configured Resource, the id and the `unknown_service` placeholder —
/// over @p fixed's `budget` is dropped (§4.5).
///
/// @param configured the leaf's static configured Resource; updated in place.
/// @param answer     the resolver's Resource.
/// @param fixed      the defaults, id and budget; its `declared` and
///                   `configured` members are not read.
/// @return how many answer keys were dropped for the budget.
/// @throws std::bad_alloc if @p configured cannot grow.
[[nodiscard]] std::uint64_t MergeResolverResource(std::vector<KeyValue>& configured,
                                                  const std::vector<KeyValue>& answer,
                                                  const LeafResourceLayers& fixed);

}  // namespace microtel::sdk
