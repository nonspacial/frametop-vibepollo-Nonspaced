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
 * unless the output it was placed on has gone, when KWin moved it again.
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
  };

  /// Whether two places are the same window in the same place: the same output, and the geometry
  /// within a logical pixel each way (KWin's geometry is fractional at fractional scales).
  inline bool same_place(const window_t &a, const window_t &b) {
    const auto near = [](int p, int q) {
      return std::abs(p - q) <= 1;
    };
    return a.id == b.id && a.output == b.output && near(a.x, b.x) && near(a.y, b.y) && near(a.width, b.width) &&
           near(a.height, b.height);
  }

  /// One window back home: moved to `to` only if it's still at `from` when it's moved.
  struct window_move_t {
    window_t from;
    window_t to;
  };

  /// The record of the windows a session's writes moved off their monitors (see above).
  class window_return_t {
  public:
    /// Before one of the manager's writes (or a step of a session's end): `now` the windows as
    /// they are, `going_off` the monitors the write turns off, `outputs_on` the outputs on now
    /// (nullopt: not known). A recorded window gone, or moved since the last write left it, is let
    /// go, unless the output it was left on isn't on any more (KWin moved it off that one); each
    /// window on a monitor going off is recorded, unless it is already (its home is where it was
    /// before the first write that moved it).
    void before_write(const std::vector<window_t> &now, const std::set<std::string> &going_off,
                      const std::optional<std::set<std::string>> &outputs_on = std::nullopt) {
      for (auto it = tracked_.begin(); it != tracked_.end();) {
        const auto *w = find(now, it->first);
        const auto &placed = it->second.placed;
        // Where the last write left it unknown (the windows couldn't be read then): it can't be
        // told, so it's kept.
        const bool moved = w && placed && !same_place(*w, *placed);
        const bool by_kwin = moved && outputs_on && !outputs_on->contains(placed->output);
        if (!w || (moved && !by_kwin)) {
          it = tracked_.erase(it);
          continue;
        }
        if (by_kwin) it->second.placed = *w;
        ++it;
      }
      for (const auto &w : now) {
        if (going_off.contains(w.output) && !tracked_.contains(w.id)) tracked_[w.id] = {w, std::nullopt};
      }
    }

    /// After that write, settled: where it left each recorded window (nullopt: the windows couldn't
    /// be read). One that's gone is let go.
    void after_write(const std::optional<std::vector<window_t>> &now) {
      for (auto it = tracked_.begin(); it != tracked_.end();) {
        const auto *w = now ? find(*now, it->first) : nullptr;
        if (now && !w) {
          it = tracked_.erase(it);
          continue;
        }
        it->second.placed = w ? std::optional<window_t> {*w} : std::nullopt;
        ++it;
      }
    }

    /// The desk layout is back: the moves that take each recorded window home, where its monitor
    /// is one of `on` and it isn't home already. Each is still where it was last placed (the move
    /// is from that place: KWin's script checks it again), or KWin moved it since because the
    /// output it was placed on isn't in `outputs_on` any more (nullopt: not known, so it can't be
    /// told and it stays). The record is cleared.
    std::vector<window_move_t> returns(const std::vector<window_t> &now, const std::set<std::string> &on,
                                       const std::optional<std::set<std::string>> &outputs_on) {
      std::vector<window_move_t> moves;
      for (const auto &[id, t] : tracked_) {
        const auto *w = find(now, id);
        if (!w || !on.contains(t.home.output) || same_place(*w, t.home)) continue;
        auto from = *w;
        if (t.placed && !same_place(*w, *t.placed)) {
          const bool by_kwin = outputs_on && !outputs_on->contains(t.placed->output);
          if (!by_kwin) continue;  // its user moved it
        } else if (t.placed) {
          from = *t.placed;
        }
        moves.push_back({from, t.home});
      }
      tracked_.clear();
      return moves;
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
  };
}  // namespace frametop_monitors
