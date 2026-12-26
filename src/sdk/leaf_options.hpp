// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/error.hpp"
#include "microtel/expected.hpp"
#include "microtel/leaf_receiver.hpp"

namespace microtel::sdk
{

/// @brief Check `LeafReceiverOptions` the way `SdkBuilder::Build()` must
///        before it builds a receiver (`docs/leaf-concentrator-design.md`
///        §4.2–§4.5).
///
/// Refused with `ConfigError::Kind::InvalidValue`, `field` naming the setting
/// by its `[concentrator]` TOML path:
/// - a zero `max_payload_bytes`, `max_spans_per_payload`,
///   `max_metric_points_per_payload`, `max_queued_leaf_metric_points`,
///   `max_log_records_per_payload` or `max_leaves`;
/// - a zero or negative `leaf_idle_timeout`, `max_sync_age`,
///   `max_clock_skew` or `boot_anchor_window`;
/// - a leaf id that is empty or longer than 128 bytes;
/// - a reserved `microtel.leaf.*` key in any configured Resource (§4.2);
/// - the `leaf_id_attribute` key in any configured Resource, which could
///   never take effect (§4.4);
/// - a configured Resource — the defaults, or the defaults merged with one
///   leaf's own — over its entry's budget (§4.5): `max_node_resource_bytes`
///   when the leaf's effective time mode (its own, else `default_time_mode`)
///   is `Unix`, else `max_leaf_resource_bytes` (ICP 0036).
///
/// Options with `enabled = false` are not checked: nothing is built from them.
[[nodiscard]] Expected<void, ConfigError> ValidateLeafReceiverOptions(
    const LeafReceiverOptions& options);

}  // namespace microtel::sdk
