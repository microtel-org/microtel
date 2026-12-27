// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/leaf_options.hpp"

#include "microtel/attribute.hpp"
#include "microtel/error.hpp"
#include "microtel/expected.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/resource.hpp"

#include "sdk/leaf_resource.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace microtel::sdk
{
namespace
{

[[nodiscard]] ConfigError Invalid(std::string field, std::string message)
{
    return ConfigError{.kind = ConfigError::Kind::InvalidValue,
                       .field = std::move(field),
                       .message = std::move(message)};
}

[[nodiscard]] std::size_t Bytes(const std::vector<KeyValue>& attributes) noexcept
{
    std::size_t total = 0;
    for (const auto& kv : attributes)
    {
        total += AttributeBytes(kv);
    }
    return total;
}

/// A configured Resource table's keys: none reserved, and not the id key.
[[nodiscard]] std::optional<ConfigError> CheckKeys(const std::vector<KeyValue>& resource,
                                                   const std::string& field,
                                                   std::string_view id_key)
{
    for (const auto& kv : resource)
    {
        if (kv.key.starts_with(kLeafReservedPrefix))
        {
            return Invalid(field,
                           "'" + kv.key +
                               "' is reserved for the leaf wire contract and cannot be configured");
        }
        if (!id_key.empty() && kv.key == id_key)
        {
            return Invalid(field,
                           "'" + kv.key +
                               "' is the leaf_id_attribute; the leaf id always overrides it, so "
                               "configuring it "
                               "could never take effect");
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<ConfigError> CheckLimits(const LeafReceiverOptions& o)
{
    const std::pair<const char*, std::uint32_t> counts[] = {
        {"concentrator.max_payload_bytes", o.max_payload_bytes},
        {"concentrator.max_spans_per_payload", o.max_spans_per_payload},
        {"concentrator.max_metric_points_per_payload", o.max_metric_points_per_payload},
        {"concentrator.max_queued_leaf_metric_points", o.max_queued_leaf_metric_points},
        {"concentrator.max_log_records_per_payload", o.max_log_records_per_payload},
        {"concentrator.max_leaves", o.max_leaves},
    };
    for (const auto& [field, value] : counts)
    {
        if (value == 0)
        {
            return Invalid(field, "must be greater than zero");
        }
    }
    const std::pair<const char*, std::chrono::seconds> durations[] = {
        {"concentrator.leaf_idle_timeout", o.leaf_idle_timeout},
        {"concentrator.max_sync_age", o.max_sync_age},
        {"concentrator.max_clock_skew", o.max_clock_skew},
        {"concentrator.boot_anchor_window", o.boot_anchor_window},
    };
    for (const auto& [field, value] : durations)
    {
        if (value <= std::chrono::seconds::zero())
        {
            return Invalid(field, "must be greater than zero");
        }
    }
    return std::nullopt;
}

/// The Resource budget of an entry whose effective time mode is @p mode, and
/// the setting that sets it (ICP 0036).
struct Budget
{
    std::uint32_t bytes = 0;
    const char* setting = "";
};

[[nodiscard]] Budget BudgetFor(const LeafReceiverOptions& o,
                               std::optional<LeafTimeMode> mode) noexcept
{
    if (mode == LeafTimeMode::Unix)
    {
        return Budget{.bytes = o.max_node_resource_bytes, .setting = "max_node_resource_bytes"};
    }
    return Budget{.bytes = o.max_leaf_resource_bytes, .setting = "max_leaf_resource_bytes"};
}

[[nodiscard]] std::optional<ConfigError> CheckLeaf(const LeafReceiverOptions& o,
                                                   const std::string& id,
                                                   const LeafConfig& leaf)
{
    if (id.empty() || id.size() > kMaxLeafIdBytes)
    {
        return Invalid("concentrator.leaves",
                       "a leaf id must be 1 to " + std::to_string(kMaxLeafIdBytes) + " bytes long");
    }
    const std::string field = "concentrator.leaves." + id + ".resource";
    if (auto err = CheckKeys(leaf.resource, field, o.leaf_id_attribute))
    {
        return err;
    }
    const Resource merged =
        Resource::Merge(Resource{o.leaf_defaults_resource}, Resource{leaf.resource});
    const Budget budget =
        BudgetFor(o, leaf.time_mode.has_value() ? leaf.time_mode : o.default_time_mode);
    if (Bytes(merged.Attributes()) > budget.bytes)
    {
        return Invalid(field,
                       std::string{"the leaf's configured Resource exceeds "} + budget.setting);
    }
    return std::nullopt;
}

}  // namespace

Expected<void, ConfigError> ValidateLeafReceiverOptions(const LeafReceiverOptions& options)
{
    if (!options.enabled)
    {
        return {};
    }
    if (auto err = CheckLimits(options))
    {
        return make_unexpected(std::move(*err));
    }
    const std::string defaults_field = "concentrator.leaf_defaults.resource";
    if (auto err =
            CheckKeys(options.leaf_defaults_resource, defaults_field, options.leaf_id_attribute))
    {
        return make_unexpected(std::move(*err));
    }
    // Checked against the budget of an entry with no mode of its own; a leaf
    // with its own mode is checked, defaults included, by CheckLeaf.
    const Budget budget = BudgetFor(options, options.default_time_mode);
    if (Bytes(options.leaf_defaults_resource) > budget.bytes)
    {
        return make_unexpected(Invalid(
            defaults_field, std::string{"leaf_defaults.resource exceeds "} + budget.setting));
    }
    for (const auto& [id, leaf] : options.leaves)
    {
        if (auto err = CheckLeaf(options, id, leaf))
        {
            return make_unexpected(std::move(*err));
        }
    }
    return {};
}

}  // namespace microtel::sdk
