/**
 * @file src/platform/linux/private_display_layout_policy.h
 * @brief Desktop-unit layout policy for Linux private displays.
 */
#pragma once

#include "src/remote_display_topology.h"

#include <optional>
#include <string>
#include <vector>

namespace platf::linux_private_display::layout_policy {
  // KWin positions outputs in logical units. A client output composed without
  // its scale was laid out at its pixel size, so whatever scale the writer then
  // applied would leave a gap or overlap beside it. Returns that client's id;
  // the writer refuses the layout and the owner retries.
  [[nodiscard]] inline std::optional<std::string> client_composed_without_scale(
    const std::vector<remote_display_topology::node_t> &nodes
  ) {
    for (const auto &node : nodes) {
      if (!node.physical && !node.preexisting && !node.scale) {
        return node.id;
      }
    }
    return std::nullopt;
  }
}  // namespace platf::linux_private_display::layout_policy
