/**
 * @file src/frametop_vr_layout.h
 * @brief Frametop's VR layout on KDE Plasma (GLOSSARY.md: VR layout, desk layout): the KDE layout
 *        Frametop works out from where the panels sit in VR, as data. No state and no I/O: the
 *        manager (frametop_monitors.h) keeps it and writes it, and the Remote Monitor composition
 *        takes its positions (with_vr_layout).
 *
 * Frametop sends it on POST /api/frametop/layout, beside the monitors plan's route, with the same
 * token: a token that may POST the plan may POST the layout (scope_path).
 *   {"real_monitors": true,                                     Frametop controls them ("Let Frametop control ... displays")
 *    "monitors": {"HDMI-A-1": {"x": 1920, "y": 1271}, ...},     real monitors, by id (KScreen's output name)
 *    "virtual":  {"frametop-pc-2": {"x": 4992, "y": 1499}, ...},  Frametop's virtual monitors, by client name
 *    "off": ["DP-2", ...],                                       real monitors off in the VR layout
 *    "seq": 1765...,                                             optional: an older one than the last is ignored
 *    "boot": "6c1f...",                                           optional: the sender's boot; seq counts within one
 *    "anchor": {"id": "HDMI-A-1", "x": 1920, "y": 1271},          the real monitor its frame is anchored on
 *    "primary": "HDMI-A-1",                                       optional: the primary (an id, or a virtual monitor's client)
 *    "hidden": ["DP-2"],                                          optional: those of `off` whose panels are hidden
 *    "virtual_off": ["frametop-pc-3"]}                            optional: virtual monitors put away (panel hidden), by client
 * Places are final, in KDE's logical units, in one frame: the anchor's place in it says where the
 * anchor is, and every place is written at the anchor's live place plus its difference from it,
 * so KDE moving the whole desktop to keep 0,0 never mixes frames. Without an anchor (or with it
 * off), another real monitor of the frame's anchors it: one of `monitors` (real_monitors), or of
 * the recorded desk layout (else: Frametop placed the virtual monitors against it). `monitors` and
 * `off` are taken only with real_monitors true (absent: false).
 */
#pragma once

#include "remote_display_topology.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <functional>
#include <optional>
#include <set>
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
    /// Frametop controls the real monitors: `monitors` and `off` are taken (else ignored).
    bool real_monitors = false;
    /// Its sender's sequence number (none: not numbered); one older than the last taken is stale.
    std::optional<std::uint64_t> seq;
    /// The sender's boot (Frametop's: the Frame's boot id): its seq counts up within one boot, so a seq
    /// from another boot is never stale against this one's (none: not said).
    std::optional<std::string> boot;
    /// Each virtual monitor's paired client, by client name (its uuid; looked up as it comes, the
    /// output it has is looked up at each write).
    std::map<std::string, std::string> clients;
    /// Without real_monitors, the real monitors on now and where (the manager's, for the
    /// composition): it composes them there, not where its cached baseline has them.
    std::optional<std::map<std::string, vr_point_t>> current;
    /// The real monitor its frame is anchored on, and its place in the frame. Every place in it is
    /// in that frame: written at the anchor's live place plus the difference (KDE may move the
    /// whole desktop to keep its top left at 0,0, which moves the anchor too).
    std::optional<std::pair<std::string, vr_point_t>> anchor;
    /// The whole desktop (the manager's, for the composition): a real output it doesn't place is
    /// off now, so the composition leaves it out rather than turn it on.
    bool complete = false;
    /// With `complete`: every active virtual output's place by its connector (live), and the
    /// desktop's primary monitor now, which the composition keeps.
    std::map<std::string, vr_point_t> virtual_outputs;
    std::string primary;
    /// It came during a session (or a connect took it on): that session's end forgets it. One that
    /// came between sessions waits for the next connect.
    bool for_session = false;
    /// The output Frametop names as the primary (#23: its centre panel's monitor, or while that's hidden
    /// the one standing in for it), a real monitor's id or a virtual monitor's client name: made KDE's
    /// primary and checked, with real_monitors. None: the primary stays as it is.
    std::optional<std::string> primary_named;
    /// Real monitors of `off` that are off because their panels are hidden (Frametop #23), not because
    /// they have none: while one is, a live virtual output keeps the desktop on, and every real
    /// monitor may be off.
    std::vector<std::string> hidden;
    /// Frametop's virtual monitors put away while their panels are hidden (#23), by client name: an output
    /// one still has is off in the topology and left out of a composition, whatever the switch, so the
    /// monitors placed where it was never land on it. Shown again, it's in `virtual_monitors` again.
    std::vector<std::string> virtual_off;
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

    // A whole x or y within max_coordinate, or nullopt.
    inline std::optional<int> coordinate(const nlohmann::json &value) {
      if (!value.is_number_integer()) return std::nullopt;
      const auto v = value.get<long long>();
      if (v < -max_coordinate || v > max_coordinate) return std::nullopt;
      return static_cast<int>(v);
    }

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
    if (body.contains("real_monitors")) {
      if (!body["real_monitors"].is_boolean()) {
        if (error) *error = "real_monitors is true or false";
        return std::nullopt;
      }
      out.real_monitors = body["real_monitors"].get<bool>();
    }
    if (body.contains("seq")) {
      if (!body["seq"].is_number_unsigned()) {
        if (error) *error = "seq is a whole number";
        return std::nullopt;
      }
      out.seq = body["seq"].get<std::uint64_t>();
    }
    if (body.contains("anchor")) {
      const auto &a = body["anchor"];
      if (!a.is_object() || !a.contains("id") || !a["id"].is_string() || !vr_layout_detail::name_ok(a["id"].get<std::string>()) ||
          !a.contains("x") || !a["x"].is_number_integer() || !a.contains("y") || !a["y"].is_number_integer()) {
        if (error) *error = "anchor is {\"id\", \"x\", \"y\"}";
        return std::nullopt;
      }
      const auto x = vr_layout_detail::coordinate(a["x"]), y = vr_layout_detail::coordinate(a["y"]);
      if (!x || !y) {
        if (error) *error = "anchor is out of range";
        return std::nullopt;
      }
      out.anchor.emplace(a["id"].get<std::string>(), vr_point_t {*x, *y});
    }
    if (body.contains("boot")) {
      if (!body["boot"].is_string() || !vr_layout_detail::name_ok(body["boot"].get<std::string>())) {
        if (error) *error = "boot is the sender's boot id";
        return std::nullopt;
      }
      out.boot = body["boot"].get<std::string>();
    }
    if (body.contains("primary")) {
      if (!body["primary"].is_string() || !vr_layout_detail::name_ok(body["primary"].get<std::string>())) {
        if (error) *error = "primary is a monitor's id or a client's name";
        return std::nullopt;
      }
      out.primary_named = body["primary"].get<std::string>();
    }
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
    if (body.contains("hidden")) {
      if (!body["hidden"].is_array()) {
        if (error) *error = "hidden is a list of monitor ids";
        return std::nullopt;
      }
      for (const auto &id : body["hidden"]) {
        if (!id.is_string() || std::find(out.off.begin(), out.off.end(), id.get<std::string>()) == out.off.end()) {
          if (error) *error = "hidden lists monitors it turns off";
          return std::nullopt;
        }
        out.hidden.push_back(id.get<std::string>());
      }
    }
    if (body.contains("virtual_off")) {
      if (!body["virtual_off"].is_array()) {
        if (error) *error = "virtual_off is a list of client names";
        return std::nullopt;
      }
      for (const auto &name : body["virtual_off"]) {
        if (!name.is_string() || !vr_layout_detail::name_ok(name.get<std::string>())) {
          if (error) *error = "virtual_off is a list of client names";
          return std::nullopt;
        }
        if (out.virtual_monitors.contains(name.get<std::string>())) {
          if (error) *error = name.get<std::string>() + " is both placed and put away";
          return std::nullopt;
        }
        out.virtual_off.push_back(name.get<std::string>());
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
  /// it says, as given (a real monitor only with real_monitors, and one off in it is left out, so
  /// the writer turns it off); a client node by its label, the client's name, at composing time.
  /// The rest keep their composed places. `layout` nullopt: as composed.
  /// The connector a composition node is on now (a client's by its uuid, a stream's own by its
  /// device id), or none: with_vr_layout's lookup for virtual nodes.
  using node_output_fn = std::function<std::optional<std::string>(const remote_display_topology::node_t &)>;

  inline std::vector<remote_display_topology::node_t> with_vr_layout(const std::vector<remote_display_topology::node_t> &nodes,
                                                                     const std::optional<vr_layout_t> &layout,
                                                                     const node_output_fn &output_of = {}) {
    if (!layout) return nodes;
    std::vector<remote_display_topology::node_t> out;
    std::set<std::string> physical;
    for (auto node : nodes) {
      if (node.physical) {
        const auto &id = node.device_id.empty() ? node.id : node.device_id;
        if (layout->real_monitors) {
          if (std::find(layout->off.begin(), layout->off.end(), id) != layout->off.end()) continue;
          if (const auto p = layout->monitors.find(id); p != layout->monitors.end()) {
            node.x = p->second.x, node.y = p->second.y;
          } else if (layout->complete) {
            continue;  // off now: not turned on by a composition
          }
        } else if (layout->current) {
          // Where it is now (a switch-off put it back on its desk place), and only if it's on.
          const auto p = layout->current->find(id);
          if (p == layout->current->end()) continue;
          node.x = p->second.x, node.y = p->second.y;
        }
        physical.insert(id);
        if (layout->complete) node.primary = id == layout->primary;
      } else {
        // A virtual monitor put away (its panel hidden): left out, so the writer doesn't turn it on.
        if (!node.preexisting && std::find(layout->virtual_off.begin(), layout->virtual_off.end(), node.label) != layout->virtual_off.end()) {
          continue;
        }
        // A virtual node: at its connector's live place (one the layout doesn't name keeps where it
        // is), else by its client's name (one being made).
        const auto output = output_of ? output_of(node) : std::nullopt;
        if (const auto p = output ? layout->virtual_outputs.find(*output) : layout->virtual_outputs.end();
            p != layout->virtual_outputs.end()) {
          node.x = p->second.x, node.y = p->second.y;
        } else if (const auto q = node.preexisting ? layout->virtual_monitors.end() : layout->virtual_monitors.find(node.label);
                   q != layout->virtual_monitors.end()) {
          node.x = q->second.x, node.y = q->second.y;
        }
        // The whole desktop has one primary, the live one: a virtual node's stale flag never wins
        // (the writer takes the first node flagged primary).
        if (layout->complete) node.primary = output && *output == layout->primary;
      }
      out.push_back(std::move(node));
    }
    if (layout->complete) {
      // The whole desktop: an active real output a cached baseline doesn't have (one that was off
      // when it was taken) is in the composition too, where it is, so it isn't turned off.
      for (const auto &[id, p] : layout->monitors) {
        if (physical.contains(id)) continue;
        remote_display_topology::node_t node;
        node.id = node.device_id = node.label = id;
        node.physical = node.preexisting = node.active = true;
        node.primary = id == layout->primary;
        node.x = p.x, node.y = p.y;
        out.push_back(std::move(node));
      }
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
