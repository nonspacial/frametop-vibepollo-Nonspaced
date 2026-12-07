/**
 * @file src/frametop_vr_layout.h
 * @brief Frametop's VR layout on KDE Plasma (GLOSSARY.md: VR layout, desk layout): the KDE layout
 *        Frametop works out from where the panels sit in VR, as data. No state and no I/O: the
 *        manager (frametop_monitors.h) keeps it and writes it, and the Remote Monitor composition
 *        takes its positions (with_vr_layout).
 *
 * Frametop sends it on POST /api/frametop/layout, beside the monitors plan's route, with the same
 * token: a token that may POST the plan may POST the layout (scope_path).
 *   {"monitors": {"HDMI-A-1": {"x": 1920, "y": 1271}, ...},   real monitors, by id (KScreen's output name)
 *    "virtual":  {"frametop-pc-2": {"x": 4992, "y": 1499}, ...},  Frametop's virtual monitors, by client name
 *    "off": ["DP-2", ...]}                                       real monitors off in the VR layout
 * Positions are absolute, in KDE's logical units, written as given. Real monitors (their places and
 * the off list) are taken only while Frametop controls them ("Let Frametop control ... displays":
 * its plan with others_off); otherwise they keep their desk layout places and only the virtual
 * monitors follow.
 */
#pragma once

#include "remote_display_topology.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace frametop_monitors {
  struct vr_point_t {
    int x = 0;
    int y = 0;

    bool operator==(const vr_point_t &) const = default;
  };

  struct vr_layout_t {
    std::map<std::string, vr_point_t> monitors;  ///< real monitors, by id
    std::map<std::string, vr_point_t> virtual_monitors;  ///< Frametop's virtual monitors, by client name
    std::vector<std::string> off;  ///< real monitors off in the VR layout
    /// Taken for real monitors too: Frametop controls them (its plan's others_off when it came).
    bool real_monitors = false;
    /// The client name's output, as the host had them when it came (none yet: the composition
    /// places it when its Remote Monitor starts).
    std::map<std::string, std::string> outputs;
    /// It came during a session (or a connect took it on): that session's end forgets it. One that
    /// came between sessions waits for the next connect.
    bool for_session = false;
  };

  /// The route's path, and the path its token must be scoped for: the monitors plan's. Frametop's
  /// token for a host's displays has that one, so the layout needs no new sign-in.
  inline constexpr std::string_view layout_path = "/api/frametop/layout";
  inline constexpr std::string_view monitors_path = "/api/frametop/monitors";

  inline std::string scope_path(std::string_view path) {
    return std::string {path == layout_path ? monitors_path : path};
  }

  namespace vr_layout_detail {
    // An output or client name as KScreen and the pairing list have them: no spaces or controls.
    inline bool name_ok(const std::string &s) {
      return !s.empty() && s.size() <= 128 && std::all_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u > 0x20 && u != 0x7f;
      });
    }

    // KScreen keeps positions well inside this; a layout of a few 8K monitors fits.
    constexpr int max_coordinate = 65535;

    inline bool points(const nlohmann::json &value, const char *what, std::map<std::string, vr_point_t> &out, std::string *error) {
      if (!value.is_object()) {
        if (error) *error = std::string {what} + " is {NAME: {\"x\", \"y\"}}";
        return false;
      }
      for (const auto &[name, p] : value.items()) {
        if (!name_ok(name) || !p.is_object() || !p.contains("x") || !p.contains("y") || !p["x"].is_number_integer() ||
            !p["y"].is_number_integer()) {
          if (error) *error = std::string {what} + ": " + name + " needs whole x and y";
          return false;
        }
        const auto x = p["x"].get<long long>(), y = p["y"].get<long long>();
        if (x < -max_coordinate || x > max_coordinate || y < -max_coordinate || y > max_coordinate) {
          if (error) *error = std::string {what} + ": " + name + " is out of range";
          return false;
        }
        out[name] = {static_cast<int>(x), static_cast<int>(y)};
      }
      return true;
    }
  }  // namespace vr_layout_detail

  /// The route's body, or nullopt with *error.
  inline std::optional<vr_layout_t> vr_layout_from_json(const nlohmann::json &body, std::string *error) {
    if (!body.is_object() || (!body.contains("monitors") && !body.contains("virtual"))) {
      if (error) *error = "the body is {\"monitors\": {...}, \"virtual\": {...}, \"off\": [...]}";
      return std::nullopt;
    }
    vr_layout_t out;
    if (body.contains("monitors") && !vr_layout_detail::points(body["monitors"], "monitors", out.monitors, error)) return std::nullopt;
    if (body.contains("virtual") && !vr_layout_detail::points(body["virtual"], "virtual", out.virtual_monitors, error)) return std::nullopt;
    if (body.contains("off")) {
      if (!body["off"].is_array()) {
        if (error) *error = "off is a list of monitor ids";
        return std::nullopt;
      }
      for (const auto &id : body["off"]) {
        if (!id.is_string() || !vr_layout_detail::name_ok(id.get<std::string>())) {
          if (error) *error = "off is a list of monitor ids";
          return std::nullopt;
        }
        out.off.push_back(id.get<std::string>());
      }
    }
    for (const auto &id : out.off) {
      if (out.monitors.contains(id)) {
        if (error) *error = id + " is both placed and off";
        return std::nullopt;
      }
    }
    return out;
  }

  /// The Remote Monitor composition with the VR layout in force: each node it places goes where
  /// it says, as given (a real monitor only while Frametop controls them, and one off in it is
  /// left out, so the writer turns it off); a client node by its label, the client's name. The
  /// rest keep their composed places. `layout` nullopt: as composed.
  inline std::vector<remote_display_topology::node_t> with_vr_layout(const std::vector<remote_display_topology::node_t> &nodes,
                                                                     const std::optional<vr_layout_t> &layout) {
    if (!layout) return nodes;
    std::vector<remote_display_topology::node_t> out;
    for (auto node : nodes) {
      if (node.physical) {
        const auto &id = node.device_id.empty() ? node.id : node.device_id;
        if (layout->real_monitors) {
          if (std::find(layout->off.begin(), layout->off.end(), id) != layout->off.end()) continue;
          if (const auto p = layout->monitors.find(id); p != layout->monitors.end()) node.x = p->second.x, node.y = p->second.y;
        }
      } else if (!node.preexisting) {
        if (const auto p = layout->virtual_monitors.find(node.label); p != layout->virtual_monitors.end()) {
          node.x = p->second.x, node.y = p->second.y;
        }
      }
      out.push_back(std::move(node));
    }
    // Never none on: the composition without the real monitors it would turn off.
    if (std::none_of(out.begin(), out.end(), [](const auto &n) {
          return n.active;
        })) {
      return nodes;
    }
    return out;
  }
}  // namespace frametop_monitors
