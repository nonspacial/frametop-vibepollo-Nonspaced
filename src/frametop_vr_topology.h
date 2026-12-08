/**
 * @file src/frametop_vr_topology.h
 * @brief Frametop's VR layout as one whole desktop: the complete topology a write makes (every
 *        active output, real and virtual, on at a place or off), in the layout's frame, from the
 *        desk record, the layout, the live KScreen state and the switch. Pure: the manager
 *        (frametop_monitors.h) writes it, reads it back and rolls it back, and the Remote Monitor
 *        composition takes it (vr_layout_in_force), all from this one function.
 *
 * The frame. A layout's places are in its own frame (frametop_vr_layout.h). It's tied to KDE's live
 * coordinates by one real output, the anchor: the layout's anchor if it's on, else (switch on) a
 * real monitor it places, else (switch off) one of the desk record's, each at its live place less
 * its place in the frame. With none of those on (switch on and only virtual panels: Frametop names
 * no real monitor and sends no anchor), the frame hangs off the primary monitor's live place (else
 * any real one on): the layout's top left at its top right. A desktop with no real monitor at all
 * (only virtual outputs) hangs it off a virtual monitor it places that's on. Live places go into the
 * frame by the same offset, so live and layout places never mix, however KDE moved the whole desktop.
 *
 * The rules.
 * - Switch on: the outputs it names go where it says (real ones it lists in `off` go off); every
 *   other active output, real or virtual, keeps its live place (translated into the frame), never
 *   a baseline cached earlier.
 * - Switch off: real outputs aren't touched, except the ones a VR write moved or turned off
 *   (`vr_moved`, the off-transition), which go back as the desk record has them; a real monitor
 *   moved by hand in KDE since stays where it is. Virtual outputs go where it says (placed against
 *   the desk record by Frametop).
 * - Whatever the switch, a virtual monitor it puts away (`virtual_off`, its panel hidden: #23) is off, so
 *   the monitors placed where it was never land on it; any other virtual output it doesn't name keeps its
 *   live place.
 * - The desktop keeps a real monitor on: if the topology would turn every one off, the primary (else
 *   the first one on) stays on where it is (`kept_on`), unless a virtual output stays on and the real
 *   monitors are off for hidden panels (the switch on, `hidden`: Frametop's #23, every real monitor's
 *   panel hidden while a virtual monitor streams); with no real monitor's panel at all, one stays on.
 *   With every real monitor off and the switch off, the desk record ties it (an anchor at its desk place).
 *   With every real monitor off, a live virtual monitor it places ties the frame while `hidden` names
 *   any, and while it places a real one that's still off (shown again, the plan turning it on).
 *   The desk's primary brought back on that way is made the primary in that write (`primary`).
 * - The primary Frametop names (`primary_named`, with the switch on: a real monitor's id or a virtual
 *   monitor's client) is the topology's `primary`, made KDE's and checked.
 * - Normalised: the frame goes onto the live desktop with the top left of all the outputs on at 0,0
 *   (`offset`), since KWin refuses an enabled output at a negative place and moves the whole
 *   desktop to keep its top left at 0,0. With the switch off the real monitors may be written then,
 *   but only all moved by one shift: none moves beside another.
 */
#pragma once

#include "frametop_monitors_plan.h"
#include "frametop_vr_layout.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

namespace frametop_monitors {
  /// One output in a topology: on at a place in the frame, or off.
  struct vr_output_t {
    bool on = false;
    vr_point_t at;

    bool operator==(const vr_output_t &) const = default;
  };

  struct vr_topology_t {
    /// Every output it says something of, by output id: each active one, and those it turns off.
    std::map<std::string, vr_output_t> outputs;
    /// From the frame to KDE's live coordinates (add it).
    vr_point_t offset;
    /// The output whose live place ties the frame: a real one, or on a desktop with none a virtual one
    /// ("": none on yet).
    std::string anchor;
    /// A virtual output's client name, by output id.
    std::map<std::string, std::string> clients;
    /// A virtual monitor with no output yet, by client name, at its place in the frame: the
    /// composition that makes it places it.
    std::map<std::string, vr_point_t> pending;
    /// The real monitor kept on as the desktop's last, if one was.
    std::string kept_on;
    /// The real outputs this layout moves or turns off as VR has them (switch on).
    std::set<std::string> vr_moved;
    /// The monitor that must be the desktop's primary, when it's checked (a rollback's: the one
    /// before the write); empty: not checked.
    std::string primary;
    /// Outputs checked whole (a rollback's: each as the snapshot before the write had it): mode,
    /// scale, rotation, and the order of their priorities, as well as where and whether on.
    std::map<std::string, monitor_t> exact;
  };

  /// A monitor's place in KDE's live coordinates, if it has one.
  inline std::optional<vr_point_t> live_place(const monitor_t &m) {
    if (!m.place.is_object() || !m.place.contains("x") || !m.place["x"].is_number_integer() || !m.place.contains("y") ||
        !m.place["y"].is_number_integer()) {
      return std::nullopt;
    }
    return vr_point_t {m.place["x"].get<int>(), m.place["y"].get<int>()};
  }

  /// A monitor's logical width on the desktop (its mode over its scale, KWin rounding up).
  inline int logical_width(const monitor_t &m) {
    if (!m.mode) return 0;
    const double w = m.sideways ? m.mode->height : m.mode->width;
    return static_cast<int>(std::ceil(w / (m.scale && *m.scale > 0 ? *m.scale : 1.0) - 1e-6));
  }

  struct vr_topology_in_t {
    const inventory_t &live;
    const std::vector<monitor_t> *desk = nullptr;  ///< the desk record (none: no session)
    const vr_layout_t &layout;
    const std::set<std::string> &vr_moved;  ///< real outputs a VR write moved or turned off
    /// The output a virtual monitor's client has now (by client name), or none yet.
    std::function<std::optional<std::string>(const std::string &client)> output_of;
  };

  namespace vr_topology_detail {
    inline const monitor_t *find_in(const std::vector<monitor_t> &list, const std::string &id) {
      const auto it = std::find_if(list.begin(), list.end(), [&](const monitor_t &m) {
        return m.id == id;
      });
      return it == list.end() ? nullptr : &*it;
    }

    inline std::optional<vr_point_t> on_at(const monitor_t *m) {
      return m && m->on ? live_place(*m) : std::nullopt;
    }
  }  // namespace vr_topology_detail

  /// The frame's tie to the live desktop: (offset, anchor output), or nullopt: no real output on (on a
  /// desktop that has real monitors).
  inline std::optional<std::pair<vr_point_t, std::string>> vr_frame(const vr_topology_in_t &in) {
    using namespace vr_topology_detail;
    std::vector<std::pair<std::string, vr_point_t>> anchors;
    if (in.layout.anchor) anchors.push_back(*in.layout.anchor);
    if (in.layout.real_monitors) {
      for (const auto &[id, p] : in.layout.monitors) anchors.emplace_back(id, p);
    } else if (in.desk) {
      for (const auto &m : *in.desk) {
        if (const auto p = m.on ? live_place(m) : std::nullopt) anchors.emplace_back(m.id, *p);
      }
    }
    for (const auto &[id, p] : anchors) {
      if (const auto live = on_at(find_in(in.live.monitors, id))) return std::pair {vr_point_t {live->x - p.x, live->y - p.y}, id};
    }
    // Every real monitor off (Frametop #23): a virtual monitor it places that's on ties the frame, while
    // their panels are hidden, and on the way back, when the layout places a real monitor that's still
    // off (its panel shown again: the plan turns it on next, and the next write places it by it; one the
    // plan has just turned on with no place yet the same).
    const bool coming_back = std::any_of(in.layout.monitors.begin(), in.layout.monitors.end(), [&](const auto &named) {
      const auto *m = find_in(in.live.monitors, named.first);
      return m && !on_at(m);   // (off, or just turned on with no place yet)
    });
    if (in.layout.real_monitors && (!in.layout.hidden.empty() || coming_back) && in.output_of) {
      for (const auto &[client, p] : in.layout.virtual_monitors) {
        const auto output = in.output_of(client);
        if (const auto live = output ? on_at(find_in(in.live.virtual_outputs, *output)) : std::nullopt) {
          return std::pair {vr_point_t {live->x - p.x, live->y - p.y}, *output};
        }
      }
    }
    // The switch off with every real monitor off (their panels hidden while a virtual one streamed: Frametop
    // #23): the frame is the desk record's, an anchor of it at its desk place, and the write turns
    // the real monitors the VR layout turned off back on there (the off-transition, below).
    if (!in.layout.real_monitors && in.desk) {
      for (const auto &[id, p] : anchors) {
        const auto *was = find_in(*in.desk, id);
        if (const auto desk = was && was->on ? live_place(*was) : std::nullopt) return std::pair {vr_point_t {desk->x - p.x, desk->y - p.y}, id};
      }
    }
    // A desktop with no real monitor at all (only virtual outputs, read fine: a desk recorded with none):
    // a virtual monitor it places that's on ties the frame, else any virtual output on at its live place;
    // none on yet (the first being made), the frame as it is (the composition places it).
    if (in.live.monitors.empty()) {
      if (in.output_of) {
        for (const auto &[client, p] : in.layout.virtual_monitors) {
          const auto output = in.output_of(client);
          if (const auto live = output ? on_at(find_in(in.live.virtual_outputs, *output)) : std::nullopt) {
            return std::pair {vr_point_t {live->x - p.x, live->y - p.y}, *output};
          }
        }
      }
      for (const auto &m : in.live.virtual_outputs) {
        if (on_at(&m)) return std::pair {vr_point_t {}, m.id};
      }
      return std::pair {vr_point_t {}, std::string {}};
    }
    // No real monitor it places is on: the layout's top left at the primary's top right.
    const auto primary = std::find_if(in.live.monitors.begin(), in.live.monitors.end(), [](const monitor_t &m) {
      return m.on && m.primary && live_place(m);
    });
    const auto any = std::find_if(in.live.monitors.begin(), in.live.monitors.end(), [](const monitor_t &m) {
      return m.on && live_place(m);
    });
    const auto host = primary != in.live.monitors.end() ? primary : any;
    if (host == in.live.monitors.end()) return std::nullopt;
    std::optional<vr_point_t> top_left;
    const auto take = [&](const vr_point_t &p) {
      top_left = top_left ? vr_point_t {std::min(top_left->x, p.x), std::min(top_left->y, p.y)} : p;
    };
    if (in.layout.real_monitors) {
      for (const auto &[id, p] : in.layout.monitors) take(p);
    }
    for (const auto &[name, p] : in.layout.virtual_monitors) take(p);
    const auto at = *live_place(*host);
    const vr_point_t corner {at.x + logical_width(*host), at.y};
    const auto tl = top_left.value_or(vr_point_t {0, 0});
    return std::pair {vr_point_t {corner.x - tl.x, corner.y - tl.y}, host->id};
  }

  /// The complete topology a write of `in.layout` makes (see the file's comment), or nullopt with
  /// *why: no real output is on to tie its frame to.
  inline std::optional<vr_topology_t> vr_topology(const vr_topology_in_t &in, std::string *why = nullptr) {
    using namespace vr_topology_detail;
    const auto frame = vr_frame(in);
    if (!frame) {
      if (why) *why = "no real monitor is on to place it by";
      return std::nullopt;
    }
    vr_topology_t out;
    out.offset = frame->first;
    out.anchor = frame->second;
    const auto in_frame = [&](const vr_point_t &live) {
      return vr_point_t {live.x - out.offset.x, live.y - out.offset.y};
    };
    const auto &layout = in.layout;
    for (const auto &m : in.live.monitors) {
      const auto live = on_at(&m);
      const bool off_listed = std::find(layout.off.begin(), layout.off.end(), m.id) != layout.off.end();
      if (layout.real_monitors) {
        if (const auto p = layout.monitors.find(m.id); p != layout.monitors.end() && !off_listed) {
          if (m.on) out.outputs[m.id] = {true, p->second}, out.vr_moved.insert(m.id);
        } else if (off_listed) {
          if (m.on) out.outputs[m.id] = {false, {}};
          out.vr_moved.insert(m.id);
        } else if (live) {
          out.outputs[m.id] = {true, in_frame(*live)};  // unnamed: where it is live
        }
      } else {
        const auto *was = in.desk && in.vr_moved.contains(m.id) ? find_in(*in.desk, m.id) : nullptr;
        if (was) {  // the off-transition: back as the desk record has it
          if (const auto p = was->on ? live_place(*was) : std::nullopt) {
            out.outputs[m.id] = {true, *p};
            // the desk's primary brought back on: the primary again in this write, and checked (KDE handed
            // it on while it was off, to a virtual output: Frametop #23)
            if (was->primary && !m.on) out.primary = m.id;
          } else if (m.on) {
            out.outputs[m.id] = {false, {}};
          }
        } else if (live) {
          out.outputs[m.id] = {true, in_frame(*live)};  // the user's: where it is (moved by hand or not)
        }
      }
    }
    std::set<std::string> named;
    for (const auto &[client, p] : layout.virtual_monitors) {
      const auto output = in.output_of ? in.output_of(client) : std::nullopt;
      const auto *m = output ? find_in(in.live.virtual_outputs, *output) : nullptr;
      if (m && m->on) {
        out.outputs[*output] = {true, p};
        out.clients[*output] = client;
        named.insert(*output);
      } else {
        out.pending[client] = p;
      }
    }
    // Put away (its panel hidden): off, while its client still has an output (one released has none).
    for (const auto &client : layout.virtual_off) {
      const auto output = in.output_of ? in.output_of(client) : std::nullopt;
      const auto *m = output ? find_in(in.live.virtual_outputs, *output) : nullptr;
      if (!m || named.contains(*output)) continue;
      if (m->on) out.outputs[*output] = {false, {}};
      out.clients[*output] = client;
      named.insert(*output);
    }
    for (const auto &m : in.live.virtual_outputs) {
      if (const auto live = named.contains(m.id) ? std::nullopt : on_at(&m)) out.outputs[m.id] = {true, in_frame(*live)};
    }
    // The desktop's last real monitor stays on where it is, unless (the switch on) a virtual output
    // stays on and keeps the desktop on (Frametop #23).
    const auto stays_on = [&](const std::vector<monitor_t> &list) {
      return std::any_of(list.begin(), list.end(), [&](const monitor_t &m) {
        const auto o = out.outputs.find(m.id);
        return o != out.outputs.end() && o->second.on;
      });
    };
    if (!stays_on(in.live.monitors) && !(layout.real_monitors && !layout.hidden.empty() && stays_on(in.live.virtual_outputs))) {
      const auto keep = std::find_if(in.live.monitors.begin(), in.live.monitors.end(), [](const monitor_t &m) {
        return m.on && m.primary && live_place(m);
      });
      const auto any = std::find_if(in.live.monitors.begin(), in.live.monitors.end(), [](const monitor_t &m) {
        return m.on && live_place(m);
      });
      const auto kept = keep != in.live.monitors.end() ? keep : any;
      if (kept != in.live.monitors.end()) {
        out.outputs[kept->id] = {true, in_frame(*live_place(*kept))};
        out.kept_on = kept->id;
      }
    }
    // The primary Frametop names, where it's on in this topology.
    if (layout.real_monitors && layout.primary_named) {
      const auto &name = *layout.primary_named;
      std::string id = name;
      for (const auto &[output, client] : out.clients) {
        if (client == name) id = output;
      }
      if (const auto o = out.outputs.find(id); o != out.outputs.end() && o->second.on) out.primary = id;
    }
    // Normalised: KWin refuses an enabled output at a negative place (kde_output_management_v2's
    // apply: "Position of enabled output ... is negative"), and moves the whole desktop so its top
    // left is at 0,0 (Workspace::updateOutputs). So the frame goes onto the live desktop with the
    // top left of every output on at 0,0: nothing written is negative, KWin has nothing to move, and
    // what's written is what's read back. Outputs keep their places relative to each other.
    std::optional<vr_point_t> top_left;
    for (const auto &[id, o] : out.outputs) {
      if (!o.on) continue;
      const vr_point_t at {o.at.x + out.offset.x, o.at.y + out.offset.y};
      top_left = top_left ? vr_point_t {std::min(top_left->x, at.x), std::min(top_left->y, at.y)} : at;
    }
    if (top_left) out.offset = {out.offset.x - top_left->x, out.offset.y - top_left->y};
    return out;
  }

/// Whether `live` is the topology, up to one move of the whole desktop (KWin keeping its top
  /// left at 0,0): every output it names on at its place (the anchor's shift applied) or off, and
  /// its primary (if it names one) the desktop's primary, and its `exact` outputs whole (mode, scale,
  /// rotation, priority order).
  /// *why names the first that isn't.
  inline bool vr_topology_holds(const vr_topology_t &topology, const inventory_t &live, std::string *why = nullptr) {
    using namespace vr_topology_detail;
    const auto monitor = [&](const std::string &id) {
      const auto *m = find_in(live.monitors, id);
      return m ? m : find_in(live.virtual_outputs, id);
    };
    std::optional<vr_point_t> shift;
    if (const auto a = topology.outputs.find(topology.anchor); a != topology.outputs.end() && a->second.on) {
      if (const auto at = on_at(monitor(topology.anchor))) {
        shift = vr_point_t {at->x - (a->second.at.x + topology.offset.x), at->y - (a->second.at.y + topology.offset.y)};
      }
    }
    for (const auto &[id, o] : topology.outputs) {
      const auto *m = monitor(id);
      bool holds = m ? m->on == o.on : !o.on;  // (one off that's gone since, a virtual one released, is off)
      if (holds && o.on) {
        const auto at = live_place(*m);
        const vr_point_t d = at ? vr_point_t {at->x - (o.at.x + topology.offset.x), at->y - (o.at.y + topology.offset.y)} : vr_point_t {};
        if (!shift && at) shift = d;
        holds = at && *shift == d;
      }
      if (!holds) {
        if (why) *why = id + " isn't as the VR layout has it";
        return false;
      }
    }
    if (!topology.exact.empty()) {
      const auto num = [](const monitor_t &m, const char *key) {
        return m.place.is_object() && m.place.contains(key) && m.place[key].is_number() ? m.place[key].get<double>() : 0.0;
      };
      std::vector<std::pair<double, std::string>> saved, now;
      for (const auto &[id, was] : topology.exact) {
        const auto *m = monitor(id);
        if (!m || !was.on) continue;
        const bool same = m->on && (!was.mode || (m->mode && same_mode(*m->mode, *was.mode))) &&
                          (!was.scale || (m->scale && same_scale(*m->scale, *was.scale))) && num(*m, "rotation") == num(was, "rotation");
        if (!same) {
          if (why) *why = id + "'s mode, scale or rotation isn't as before";
          return false;
        }
        if (num(was, "priority") > 0) {
          saved.emplace_back(num(was, "priority"), id);
          now.emplace_back(num(*m, "priority"), id);
        }
      }
      std::sort(saved.begin(), saved.end());
      std::sort(now.begin(), now.end());
      for (std::size_t i = 0; i < saved.size(); ++i) {
        if (saved[i].second != now[i].second) {
          if (why) *why = "the outputs' priority order isn't as before";
          return false;
        }
      }
    }
    if (!topology.primary.empty()) {
      const auto *m = monitor(topology.primary);
      if (!m || !m->primary) {
        if (why) *why = topology.primary + " isn't the primary monitor";
        return false;
      }
    }
    return true;
  }
}  // namespace frametop_monitors
