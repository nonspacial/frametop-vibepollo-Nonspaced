/**
 * @file src/frametop_window_return.h
 * @brief Frametop on KDE Plasma: the windows KWin moves off a monitor the VR layout turns off,
 *        put back on it when the desk layout returns.
 *
 * The manager (frametop_monitors.h) asks the desktop for its windows around each of its own writes
 * while a Frametop session is live. Before a write that turns a monitor off, each window on it is
 * recorded where it is (its home). After the write, once it has settled, where KWin left each
 * recorded window is noted (where it was placed). Before the next write, a recorded window that is
 * no longer where it was placed was moved by its user, and is let go: it stays where they put it;
 * unless the output it was placed on has gone and it is now where KWin puts a window it moves off
 * a gone output (evacuated()). The manager reads them again at each step of a session's end, so
 * the output was seen with the window still on it just before.
 * When the desk layout is back, every recorded window still where it was last placed goes home,
 * unless its monitor isn't back; the move is checked against that place, so one its user moves
 * meanwhile (during the end's own steps too) stays.
 *
 * A window's place is its output and its frame geometry from that output's top left, in KDE's
 * logical units: a monitor the VR layout moves takes its windows with it, so only a change of
 * output or of place on it is a move.
 *
 * No state but the record, and no I/O: the platform reads and moves the windows.
 */
#pragma once

#include <algorithm>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace frametop_monitors {
  /// A window as KWin has it: its id (internalId), the output it's on, and its frame geometry
  /// from that output's top left.
  struct window_t {
    std::string id;
    std::string output;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    // Its state, each part apart (any change of one is a move by its user): KWin fits a window in
    // any of them to its output.
    bool full_screen = false;
    int maximize = 0;  ///< KWin's MaximizeMode: 0 none, 1 vertical, 2 horizontal, 3 full
    bool tiled = false;  ///< quick or custom tiled

    bool fitted() const {
      return full_screen || maximize != 0 || tiled;
    }
  };

  /// An output's logical size (0: not known).
  struct area_t {
    int width = 0;
    int height = 0;
  };

  /// The outputs on, by name.
  using outputs_t = std::map<std::string, area_t>;

  /// Whether a window last seen at `placed` is now (`now`) where KWin 6.8 puts a window whose output
  /// went (Window::checkWorkspacePosition): `placed`'s output isn't among `on` any more, and it's on
  /// one that is, the same size at the same place from that output's top left, pulled back in where
  /// that's past its edge (checkOffscreenPosition), and neither read fitted. A fitted window's reads
  /// can't tell KWin fitting it from its user snapping or maximising it, and anything that can't be
  /// told is its user's: it stays where it is.
  inline bool evacuated(const window_t &placed, const window_t &now, const outputs_t &on) {
    const auto there = on.find(now.output);
    if (now.id != placed.id || on.contains(placed.output) || there == on.end()) return false;
    if (placed.fitted() || now.fitted()) return false;
    const auto within_a_pixel = [](int p, int q) {
      return std::abs(p - q) <= 1;
    };
    if (!within_a_pixel(now.width, placed.width) || !within_a_pixel(now.height, placed.height)) return false;
    // Where KWin's offscreen check puts one coordinate (`area` 0: the output's size isn't known).
    const auto kept_in = [](int p, int size, int area) {
      if (area <= 0) return p;
      if (p > area) return area - std::min(size, area / 4);
      if (p + size < 0) return std::min(size, area / 4) - size;
      return p;
    };
    return within_a_pixel(now.x, kept_in(placed.x, placed.width, there->second.width)) &&
           within_a_pixel(now.y, kept_in(placed.y, placed.height, there->second.height));
  }

  /// Whether two places are the same window in the same place: the same output, each part of its
  /// state the same (full-screen, maximise mode, tiled: a change of one with the frame unchanged is
  /// still its user's), and the geometry within a logical pixel each way (KWin's geometry is
  /// fractional at fractional scales).
  inline bool same_place(const window_t &a, const window_t &b) {
    const auto within_a_pixel = [](int p, int q) {
      return std::abs(p - q) <= 1;
    };
    return a.id == b.id && a.output == b.output && a.full_screen == b.full_screen && a.maximize == b.maximize &&
           a.tiled == b.tiled && within_a_pixel(a.x, b.x) && within_a_pixel(a.y, b.y) && within_a_pixel(a.width, b.width) &&
           within_a_pixel(a.height, b.height);
  }

  /// One window back home: moved to `to` only if it's still at `from` when it's moved.
  struct window_move_t {
    window_t from;
    window_t to;
  };

  /// What moving windows did, by id: each moved; each the KWin script left (no longer where it was
  /// read, a part of its state changed, a transient of its own not going back, its output gone);
  /// and, when some couldn't be asked at all, why ("" when every one was).
  struct windows_moved_t {
    std::vector<std::string> moved;
    std::vector<std::string> skipped;
    std::string error;
  };

  /// What the record makes of the windows when the desk layout is back: the moves, and by id each
  /// window already home, let go as its user's, whose monitor isn't back, or closed.
  struct return_plan_t {
    std::vector<window_move_t> moves;
    std::vector<std::string> home;
    std::vector<std::string> by_user;
    std::vector<std::string> not_back;
    std::vector<std::string> closed;
  };

  /// The record of the windows a session's writes moved off their monitors (see above).
  class window_return_t {
  public:
    /// Before one of the manager's writes (or a step of a session's end): `now` the windows as
    /// they are, `going_off` the monitors the write turns off, `outputs_on` the outputs on now
    /// (nullopt: not known). A recorded window gone, or moved since the last write left it, is let
    /// go, unless KWin moved it off the output it was left on as that output went (evacuated());
    /// each window on a monitor going off is recorded, unless it is already (its home is where it
    /// was before the first write that moved it).
    void before_write(const std::vector<window_t> &now, const std::set<std::string> &going_off,
                      const std::optional<outputs_t> &outputs_on = std::nullopt) {
      for (auto it = tracked_.begin(); it != tracked_.end();) {
        const auto *w = find(now, it->first);
        const auto &placed = it->second.placed;
        // Where the last write left it unknown (the windows couldn't be read then): it can't be
        // told, so it's kept.
        const bool moved = w && placed && !same_place(*w, *placed);
        const bool by_kwin = moved && outputs_on && evacuated(*placed, *w, *outputs_on);
        if (!w || (moved && !by_kwin)) {
          (w ? by_user_ : closed_).push_back(it->first);
          it = tracked_.erase(it);
          continue;
        }
        if (by_kwin) it->second.placed = *w;
        ++it;
      }
      for (const auto &w : now) {
        if (!going_off.contains(w.output) || tracked_.contains(w.id)) continue;
        tracked_[w.id] = {w, std::nullopt};
        std::erase(by_user_, w.id);  // recorded again: its fate is the new record's
      }
    }

    /// After that write, settled: where it left each recorded window (nullopt: the windows couldn't
    /// be read). One that's gone is let go.
    void after_write(const std::optional<std::vector<window_t>> &now) {
      for (auto it = tracked_.begin(); it != tracked_.end();) {
        const auto *w = now ? find(*now, it->first) : nullptr;
        if (now && !w) {
          closed_.push_back(it->first);
          it = tracked_.erase(it);
          continue;
        }
        it->second.placed = w ? std::optional<window_t> {*w} : std::nullopt;
        ++it;
      }
    }

    /// The desk layout is back: the moves that take each recorded window home, where its monitor
    /// is one of `on` and it isn't home already. Each is still where it was last placed (the move
    /// is from that place: KWin's script checks it again), or KWin moved it off that output as it
    /// went (evacuated() against `outputs_on`; nullopt: not known, so it can't be told and it
    /// stays). The record is cleared.
    /// The plan says what became of every window the record had, those let go before too.
    return_plan_t returns(const std::vector<window_t> &now, const std::set<std::string> &on,
                          const std::optional<outputs_t> &outputs_on) {
      return_plan_t plan;
      for (const auto &[id, t] : tracked_) {
        const auto *w = find(now, id);
        if (!w) {
          plan.closed.push_back(id);
        } else if (same_place(*w, t.home)) {
          plan.home.push_back(id);
        } else if (!on.contains(t.home.output)) {
          plan.not_back.push_back(id);
        } else if (t.placed && !same_place(*w, *t.placed) && !(outputs_on && evacuated(*t.placed, *w, *outputs_on))) {
          plan.by_user.push_back(id);  // moved since KWin left it: its user's
        } else {
          plan.moves.push_back({t.placed && same_place(*w, *t.placed) ? *t.placed : *w, t.home});
        }
      }
      plan.by_user.insert(plan.by_user.begin(), by_user_.begin(), by_user_.end());
      plan.closed.insert(plan.closed.begin(), closed_.begin(), closed_.end());
      for (auto *ids : {&plan.home, &plan.by_user, &plan.not_back, &plan.closed}) std::sort(ids->begin(), ids->end());
      clear();
      return plan;
    }

    /// The ids recorded now.
    std::vector<std::string> ids() const {
      std::vector<std::string> out;
      for (const auto &[id, t] : tracked_) out.push_back(id);
      return out;
    }

    /// The monitors the recorded windows go back to.
    std::set<std::string> homes() const {
      std::set<std::string> out;
      for (const auto &[id, t] : tracked_) out.insert(t.home.output);
      return out;
    }

    std::size_t size() const {
      return tracked_.size();
    }

    bool empty() const {
      return tracked_.empty();
    }

    void clear() {
      tracked_.clear();
      by_user_.clear();
      closed_.clear();
    }

  private:
    static const window_t *find(const std::vector<window_t> &windows, const std::string &id) {
      for (const auto &w : windows) {
        if (w.id == id) return &w;
      }
      return nullptr;
    }

    struct tracked_t {
      window_t home;  // where it was before the first write that moved it
      std::optional<window_t> placed;  // where the last write left it (none: not known)
    };

    std::map<std::string, tracked_t> tracked_;
    std::vector<std::string> by_user_;  // let go before the return: moved by their user
    std::vector<std::string> closed_;  // let go before the return: closed
  };
}  // namespace frametop_monitors
