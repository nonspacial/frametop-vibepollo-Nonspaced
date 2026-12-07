/**
 * @file src/frametop_monitors.h
 * @brief Frametop: the host's physical monitors, turned on or off and set to a mode from
 *        Frametop's Remote Displays page, for as long as Frametop streams one of its displays.
 *
 * Frametop keeps a plan here: for each monitor it names, on or off, and the mode it should be
 * in. The plan applies while at least one Frametop display stream runs (each holds a lease), and for a
 * grace period after the last one ends; then every monitor this changed goes back to how it
 * was, unless someone has changed it since. Before the first change, every monitor's state is
 * saved through the store, so a restart after a crash puts them back too (start()).
 *
 * On KDE Plasma it also owns the desk layout (GLOSSARY.md). A Frametop session starts with
 * its connect, the first hold while none of its streams lives and no grace is pending; only then
 * is anything recorded: every monitor's place, mode, scale and whether it's on, in the store
 * with a "VR layout in force" flag (desk_ held), before anything changes. If the monitors can't
 * be read then, nothing is recorded that session. A monitor with an entry still waiting (the
 * flag set) is never recorded over: a connect puts it back first.
 *
 * The session ends when its last stream does: at once when that stream ended cleanly
 * (stream_ends(), or let_go() for "Disconnect Monitor"), a grace later when it was lost. A
 * stream back before then (or while it's being put back) carries the session on. The end
 * removes Frametop's virtual monitors, then writes the recorded layout, never one read back from
 * the desktop. A monitor that isn't there keeps its entry, and the flag stays, until a connect
 * or a restart finds it back; a connect records the monitors without an entry, so one gone for
 * good never stops the rest being recorded.
 *
 * The operating system's side is an interface (platform_t), so the component tests drive the
 * bookkeeping with a fake one; the store, the grace timer and the removal of the virtual
 * monitors are injected the same way.
 */
#pragma once

#include "frametop_monitors_plan.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <utility>

namespace frametop_monitors {
  /// A client Frametop paired, by its name: Frametop names each one "frametop-..." (a display
  /// panel's "frametop-<panel>", an app window's "frametop-<host>-winN"). A known weakness: one
  /// paired under another name (ft-layout's --client) isn't counted, and a stock client named
  /// "frametop-..." would be.
  bool is_frametop_client(std::string_view name);

  /// Whether the paired client `uuid` is Frametop's: `paired` holds each paired client's
  /// (uuid, name).
  bool is_frametop_owner(std::string_view uuid, const std::vector<std::pair<std::string, std::string>> &paired);

  struct platform_t {
    virtual ~platform_t() = default;
    /// "windows", "hyprland", "kscreen".
    virtual std::string backend() const = 0;
    /// Every physical monitor, on or off; nullopt when they can't be read now.
    virtual std::optional<inventory_t> inventory() = 0;
    /// Makes each target so, leaving every other monitor as it is. Monitors come on before any
    /// go off, so the desktop never runs out of outputs. "" when done, else why not.
    virtual std::string apply(const std::vector<target_t> &targets, const inventory_t &now) = 0;
    /// Whether a monitor's `place` is its whole place in the desk layout (position, scale,
    /// rotation, primary), so the manager owns the desk layout here (KDE Plasma).
    virtual bool keeps_desk_layout() const {
      return false;
    }
  };

  /// Where the plan and the saved state are kept between runs.
  struct store_t {
    struct loaded_t {
      std::optional<nlohmann::json> state;  ///< nullopt: nothing saved, or not readable
      bool unreadable = false;  ///< something was there that couldn't be read
    };

    virtual ~store_t() = default;
    virtual loaded_t load() = 0;
    /// False when it isn't on disk (the state in memory still holds for this run).
    virtual bool save(const nlohmann::json &state) = 0;
  };

  class manager_t {
  public:
    using schedule_fn = std::function<void(std::chrono::milliseconds, std::function<void()>)>;
    using log_fn = std::function<void(const std::string &)>;
    /// What the host does at a Frametop session's end. Called without any lock of this.
    struct host_t {
      /// Removes the virtual monitors Frametop's clients keep, under the stream lifecycle gate,
      /// if `still_wanted()` there; true when none is left.
      std::function<bool(const std::function<bool()> &still_wanted)> remove_virtual_monitors;
      /// Waits a while for the display restores the host has queued to run; true once none is.
      std::function<bool()> display_restores_done;
    };

    /// After the last stream ends, the plan holds this long, so a reconnect doesn't flash the
    /// monitors back on. Frametop lets go of the plan itself when its user does (an empty plan),
    /// so this is for a stream that was lost: one that comes back later applies the plan again.
    static constexpr std::chrono::milliseconds default_grace {std::chrono::seconds {15}};
    /// After a stream ends while others go on, the monitors are checked again this long after
    /// (Windows can bring its saved layout back when a virtual display goes).
    static constexpr std::chrono::milliseconds recheck_after {std::chrono::seconds {3}};

    manager_t(platform_t &platform, store_t &store, schedule_fn schedule, std::chrono::milliseconds grace = default_grace,
              log_fn log = {}, host_t host = {});

    /// Puts back what a previous run left changed (the recorded desk layout where it left the
    /// flag set, after the host's own display recovery). False while that couldn't be done yet
    /// (the caller may try again). Every call reads the store first if nothing has yet.
    bool start();

    /// A launch's admission: held while it starts its stream, so a session's end (the virtual
    /// monitors removed, the desk layout written) is one step it waits for, not half sees.
    /// Taken before the stream lifecycle gate.
    std::shared_lock<std::shared_mutex> admit();

    /// A Frametop stream (a display, or on KDE a virtual monitor): the plan applies while any
    /// hold lives, and for the grace after. The first one of a session is Frametop's connect (see
    /// above). It never removes a virtual monitor: one may be the monitor its launch resumes.
    /// nullptr, with *refused, when the connect couldn't make the desk layout safe (put back what
    /// waits, or save the new record): nothing changed, and the launch should try again.
    std::shared_ptr<void> hold(std::string *refused = nullptr);

    /// Frametop said it's going ("Disconnect Monitor"): with no hold left the session ends now,
    /// else when its last stream does, unless that one is lost.
    void let_go();

    /// How a stream ended, told by its teardown just before its hold goes. The last stream's
    /// end decides: one ended on purpose ends the session at once; a lost or unexplained one
    /// (or none told, a launch that never streamed) a grace later.
    enum class end_e {
      clean,  ///< the host ended it ("Disconnect Monitor", the Web UI, a disconnect)
      ambiguous,  ///< its transport went (ENet's own timeout looks the same as a client's goodbye)
      lost,  ///< its transport was lost (no answer to pings)
    };
    void stream_ends(end_e how);

    /// Whether a hold here records and restores the desk layout (KDE Plasma).
    bool keeps_desk_layout() const;

    /// At a clean shutdown, once the streams are gone: puts every monitor back now, not a
    /// grace later (start() puts back what this couldn't). Called once nothing can take a hold
    /// any more (main.cpp: after the HTTP and RTSP threads end); a hold after it applies again.
    void shut_down();

    /// What a stream of the existing display `id` does with the plan.
    enum class display_use_e {
      refuse,  ///< the plan turns it off (and it isn't the one kept on): no stream of it while
               ///< Frametop uses this host
      hold_first,  ///< off now, and the plan turns it on: hold before looking it up
      hold_after,  ///< one of its monitors, or the monitors couldn't be read: hold once it's
                   ///< found, so a display that isn't there (a retrying panel) never applies the plan
      none,  ///< not one of its monitors (a window's output, a virtual display): no hold
    };
    display_use_e display_use(const std::string &id);

    /// Replaces the plan ({"monitors": {...}, "others_off": bool}: with others_off, every
    /// monitor it doesn't name goes off too); it applies now if a stream holds it. "" when
    /// taken, else why not (nothing changed).
    std::string set_plan(const nlohmann::json &body);

    /// The monitors as they are, the plan, and whether it applies now.
    nlohmann::json state();

    int holders() const;

  private:
    void log(const std::string &line) const;
    void release();
    /// After the grace, puts the monitors back unless a stream came (or another call moved
    /// the generation); tries again while that fails.
    void restore_later_locked(std::uint64_t generation, std::chrono::milliseconds after);
    /// False when the store couldn't write it.
    bool save_locked();
    /// What a change cut short by a crash got to: a pending target the monitor is now in, or one
    /// it's partly in (no longer as saved), counts as made, so it goes back; the rest as never made.
    void settle_pending_locked(const inventory_t &now);
    /// The changes that make `now` match `plan` (plan_for), with monitors it no longer names going
    /// back; *kept_on names a monitor that stays on because the desktop needs one.
    std::vector<target_t> targets_locked(const plan_t &plan, const inventory_t &now, std::string *kept_on) const;
    /// The plan for the monitors `now` has: with others_off_, the ones it doesn't name are off,
    /// and a size its monitor refused (refused_) is its own mode. *said names the first of those.
    plan_t plan_for(const inventory_t &now, std::string *said = nullptr) const;
    /// Applies the plan to the monitors as they are now; snapshots them first. A monitor that
    /// didn't go into the size asked is put back as it was, and that size isn't asked of it again.
    void apply_locked();
    /// One pass of apply_locked; true when a monitor refused a size in it (now in refused_).
    bool apply_once_locked();
    /// Puts back every monitor this changed; false if some couldn't be (kept for later).
    bool restore_all_locked();
    /// Reads the store, once: the plan, what a previous run changed, the desk layout and flag.
    void load_locked();
    /// Frametop's connect: the desk layout goes back where its entries wait, the rest is
    /// recorded, and both are saved before anything else changes. "" when the session starts,
    /// else why not (nothing changed).
    std::string connect_locked();
    /// The monitors without an entry in desk_, as they are now (one the plan changed as it was
    /// before that): into desk_, which sets the flag, and to the store. False when they can't be
    /// read.
    bool record_desk_locked();
    enum class desk_write_e {
      keep_record,  ///< a connect's put-back: the session goes on with the flag set
      end,  ///< the session's end: each entry put back goes, and the flag with the last
    };
    /// Writes desk_ to the monitors there now (all its places, modes, scales, on or off); one
    /// that isn't there keeps its entry. False when it wasn't written (everything kept).
    bool write_desk_locked(desk_write_e how);
    /// Applies `targets` (putting `what` back); once done nothing the plan changed is left to
    /// put back. False, with last_error_, when the desktop refused.
    bool put_targets_locked(const std::vector<target_t> &targets, const inventory_t &now, const std::string &what);
    /// The end of a Frametop session, if `generation` is still current (no stream since):
    /// launches wait while the virtual monitors go, the host's display restore runs, and the desk
    /// layout is written (or, without one, what the plan changed). Tried again a grace later
    /// while some of it couldn't be done; the record stays until all of it is.
    void put_back(std::uint64_t generation);

    platform_t &platform_;
    store_t &store_;
    schedule_fn schedule_;
    std::chrono::milliseconds grace_;
    log_fn log_;
    host_t host_;

    mutable std::mutex mutex_;
    plan_t plan_;
    bool others_off_ = false;  // monitors the plan doesn't name go off too
    std::vector<monitor_t> before_;  // every monitor as it was when nothing was changed yet, for saved_'s places
    std::vector<monitor_t> saved_;  // before the first change; empty when nothing is changed
    std::map<std::string, wish_t> set_;  // what this made each changed monitor
    std::map<std::string, wish_t> pending_;  // what a change under way is making them (in the store, for a crash)
    refused_t refused_;  // the sizes a monitor didn't go into, this run: not asked of it again
    int holders_ = 0;
    bool loaded_ = false;  // the store read (start())
    bool held_ = false;  // a stream came since this started: it owns what's changed
    std::uint64_t generation_ = 0;  // a pending grace or recheck is stale once this moves
    std::string last_error_;
    // The desk layout (KDE): the entries recorded at Frametop's connect and not put back yet.
    // Held, it's the flag that a VR layout is in force; both are in the store for a restart.
    std::optional<std::vector<monitor_t>> desk_;
    // The store couldn't be read (it may have held the flag): the next session records nothing.
    bool desk_unknown_ = false;
    enum class session_e {
      none,  ///< no Frametop session: the next hold is a connect
      live,  ///< its streams, then its grace
      putting_back,  ///< its end, removing the virtual monitors: a hold now carries it on
    };
    session_e session_ = session_e::none;
    std::optional<end_e> last_end_;  // how the last stream ended (none: not told)
    bool exit_requested_ = false;  // Frametop said it's going ("Disconnect Monitor") this session
    std::shared_mutex admission_;  // launches share it; a session's end holds it alone
    bool remove_pending_ = false;  // Frametop's virtual monitors may still be there
  };
}  // namespace frametop_monitors
