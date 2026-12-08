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
 * its connect, the first hold while none of its streams lives: every monitor's place, mode,
 * scale and whether it's on are recorded, with a "VR layout in force" flag (desk_ held), and
 * saved before anything changes (a desktop read fine with no real monitor, only virtual outputs,
 * records a desk with none, said so in the store so a restart keeps it as that). A connect that
 * can't do that (the monitors unreadable, the
 * store not taking it, an entry still waiting that can't go back) is refused, with nothing
 * changed; so is any connect while the previous run's layout or the last session's end isn't
 * settled. A monitor with an entry still waiting (one that wasn't there at the end) is never
 * recorded over: a connect puts it back first. The record (and what the plan changed) is the desktop
 * session's whose it is (platform_t::session_owner, the session's UID and role): another session's
 * run keeps it as it is for its owner and never puts it back on its own desktop.
 *
 * The session ends when its last stream does: relaunch_window later when it was ended on purpose
 * (a stream that starts over relaunches in it and carries the session on), a grace later when it
 * was lost (counted from when its client was last heard from, so telling it was lost
 * and the teardown come out of it); a stream back within the grace carries the session on. The end has
 * one owner, put_back(), and every other path only asks it (let_go(), a stream's end). In order:
 *   1. release the Remote Monitors Frametop's clients keep, and have the host dispatch its
 *      display cleanup (host_t::release_virtual_monitors);
 *   2. wait for that cleanup to run (host_t::cleanup_done, that dispatch only);
 *   3. confirm their connectors are retired (host_t::retired);
 *   4. write the recorded layout, never one read back from the desktop, and read it back: each
 *      monitor on or off as recorded, on in its mode, scale and rotation, at its place relative to
 *      the others, in its priority order, the recorded primary the primary (else it's step 4 again later);
 *   5. clear the record and the flag (each entry put back; one whose monitor or mode isn't
 *      there waits for a connect or a restart).
 * A step that doesn't complete keeps the record and the flag and tries again a grace later
 * (ending_ keeps the step it got to).
 *
 * While the VR layout is in force (the flag set, a session live and not ending), Frametop's layout
 * of the monitors (frametop_vr_layout.h, POST /api/frametop/layout) is written as given: the real
 * monitors' places and which are off only when it says real_monitors (Frametop's "Let Frametop
 * control ... displays"), else only its virtual monitors', and the real monitors a VR write moved
 * go back to their desk places. One that comes outside a session waits for the next connect (for
 * pending_ttl at most), written right after the desk layout is recorded; one whose write fails is
 * refused and forgotten. Every write is under the manager's lock and only while the session is
 * live, and put_back() ends the session under that lock before its first step: a VR layout write
 * and the desk layout's restore never interleave.
 *
 * The windows KWin moves off a monitor one of the session's writes turns off are recorded, and go
 * back to it once the desk layout is (frametop_window_return.h); one its user moved meanwhile stays.
 *
 * The operating system's side is an interface (platform_t), so the component tests drive the
 * bookkeeping with a fake one; the store, the grace timer and the removal of the virtual
 * monitors are injected the same way.
 */
#pragma once

#include "frametop_monitors_plan.h"
#include "frametop_vr_layout.h"
#include "frametop_vr_topology.h"
#include "frametop_window_return.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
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
    /// As inventory(), its query giving up at `deadline` where it can be told to (a read-only
    /// query's own deadline: its reply timer can't start late and run past it).
    virtual std::optional<inventory_t> inventory_until(std::chrono::steady_clock::time_point) {
      return inventory();
    }
    /// The desktop's windows (KWin's, where keeps_desk_layout), each on its output
    /// (frametop_window_return.h); nullopt when they can't be read now, or aren't here.
    virtual std::optional<std::vector<window_t>> windows() {
      return std::nullopt;
    }
    /// Moves each window to its `to`, if it's still at its `from` then: what it did with each.
    virtual windows_moved_t move_windows(const std::vector<window_move_t> &) {
      return {{}, {}, "this desktop's windows aren't moved here"};
    }
    /// Whose desktop this is: the session's UID and role, as the private display's snapshot owner
    /// has them ("" where it isn't told). What a run saved to put back on a desktop is that owner's:
    /// another owner's desktop never gets it, and it's kept for its own.
    virtual std::string session_owner() const {
      return {};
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

    /// What step 1 of a session's end did.
    struct release_t {
      bool current = true;  ///< false: a stream came back meanwhile, nothing was done
      bool released = true;  ///< every one of Frametop's Remote Monitors is released
      std::vector<std::string> outputs;  ///< the outputs the released ones had
      std::uint64_t cleanup = 0;  ///< the display cleanup dispatched after them (0: none)
    };

    /// What the host does at a Frametop session's end. Called without any lock of this.
    struct host_t {
      /// Step 1, under the stream lifecycle gate if `still_wanted()` there: releases the Remote
      /// Monitors Frametop's clients keep, then dispatches the host's display cleanup.
      std::function<release_t(const std::function<bool()> &still_wanted)> release_virtual_monitors;
      /// Step 2: waits a while for the cleanup `ticket` to have run (or been dropped); true then.
      std::function<bool(std::uint64_t ticket)> cleanup_done;
      /// The ticket of the display recovery the host queued at its start (0: none), kept as is.
      std::function<std::uint64_t()> recovery_cleanup;
      /// Step 3: whether each of `outputs` is retired (gone, disconnected, off, or another
      /// client's now).
      std::function<bool(const std::vector<std::string> &outputs)> retired;
      /// Step 3, when one isn't: under the stream lifecycle gate, if `still_wanted()` there,
      /// disconnects each of `outputs` by name (they have no owner left to release); true when
      /// all are retired after. With the desk layout written first, a real monitor is there to
      /// take over as the output to capture.
      std::function<bool(const std::function<bool()> &still_wanted, const std::vector<std::string> &outputs)> retire_outputs;
      /// Not a session end's: Frametop's paired clients' Remote Monitors, for its VR layout:
      /// {"scale_percent": the virtual display scale setting, "clients": {NAME: {"uuid", "output":
      /// the connector it keeps or null, "retained_scale": the scale it had last or null}}}. The
      /// service asks it without the manager's lock (it takes the pairing list's).
      std::function<nlohmann::json()> frametop_clients;
      /// The connector a paired client's Remote Monitor keeps now (by its uuid), or none. The manager
      /// asks it under its lock at each VR write (it takes only the display reservations' lock).
      std::function<std::optional<std::string>(const std::string &uuid)> client_output;
      /// The desktop's one write boundary (frametop_write_boundary.h): runs `write` inside it, false
      /// when it was still busy after a while (nothing ran). The writes of the VR layout that don't come
      /// from a launch go through it before the manager's lock is taken (the service's for a VR layout
      /// POST; the manager's own for a plan and its recheck), so none interleaves with a Remote Monitor's
      /// composition. hold()'s write (a connect's waiting layout, the plan applied) doesn't: its boundary
      /// is the stream lifecycle gate, which the launch that takes the hold holds, as does every Remote
      /// Monitor activation and its composition.
      std::function<bool(const std::function<void()> &write)> display_write;
    };

    /// After the last stream ends, the plan holds this long, so a reconnect doesn't flash the
    /// monitors back on. Frametop lets go of the plan itself when its user does (an empty plan),
    /// so this is for a stream that was lost: one that comes back later applies the plan again.
    static constexpr std::chrono::milliseconds default_grace {std::chrono::seconds {15}};
    /// Every query and pause of a VR layout POST's writes and their rollback stays within this (each
    /// readback settle_time at most, a rollback's to the end of it; each kscreen-doctor write has its
    /// own timeout), so the POST releases the manager in time: its lease wait (10 s), this, and a last
    /// write's own timeout come within Frametop's request timeout (ft_pclayout.POST_TIMEOUT_S).
    static constexpr std::chrono::milliseconds vr_write_budget {std::chrono::seconds {16}};
    /// After a stream ends while others go on, the monitors are checked again this long after
    /// (Windows can bring its saved layout back when a virtual display goes).
    static constexpr std::chrono::milliseconds recheck_after {std::chrono::seconds {3}};
    /// A session's end on purpose (Frametop said it's going, or the host ended its last stream) waits
    /// this long for a stream to come back before put_back() commits: a stream started over (a resize, a
    /// reroute) by an ft-stream that says "Disconnect Monitor" on every exit, and one the host ended that
    /// Frametop starts again (2 s, then its launch), carry the session on, their monitors kept.
    static constexpr std::chrono::milliseconds relaunch_window {std::chrono::seconds {5}};

    manager_t(platform_t &platform, store_t &store, schedule_fn schedule, std::chrono::milliseconds grace = default_grace,
              log_fn log = {}, host_t host = {});

    /// Reads the store (once; every entry point does first). True when start() has something
    /// to put back.
    bool load();

    /// Puts back what a previous run left changed (the recorded desk layout where it left the
    /// flag set, after the host's own display recovery). False while that couldn't be done yet
    /// (the caller may try again); until it's done, Frametop's connects are refused.
    bool start();

    /// Why a Frametop launch can't start now ("" if it can): a session's end or the previous
    /// run's recovery isn't settled. Lock-free (a published snapshot): asked under the launch
    /// request lock, so it never waits for a restore. hold() checks again, authoritatively.
    std::string launch_refusal() const;

    /// A Frametop stream (a display, or on KDE a virtual monitor) of paired client `client` ("": not
    /// said): the plan applies while any hold lives, and for the grace after. Called by a launch under
    /// the stream lifecycle gate: that gate is the write boundary of what it writes (host_t::display_write). The first one of a
    /// session is Frametop's connect (see above). It never removes a virtual monitor: one may be the
    /// monitor its launch resumes. nullptr, with *refused, when the connect is refused: nothing
    /// changed; try again later.
    std::shared_ptr<void> hold(std::string *refused = nullptr, const std::string &client = {});

    /// `client`'s "Disconnect Monitor" (its panel let go: a virtual monitor's, or a real monitor's display
    /// panel whose stream Frametop stopped on purpose, which sends it too). True: Frametop is going (no stream of a
    /// client that isn't going itself is left, or no client said), so with no hold left the session ends
    /// relaunch_window from now (a launch before then carries it on), else when its last stream does
    /// (the same window after it), unless that one is lost; its end releases the virtual
    /// monitors (and true too while there's no live session). False: another client's stream goes on,
    /// so only this client goes: the caller releases its monitor as for any client, and the session
    /// carries on. Asks put_back(), never does it.
    bool let_go(const std::string &client = {});

    /// Whether a Frametop session here owns its virtual monitors (live, or ending): then only
    /// put_back() releases them, not the paths that would for another client.
    bool session_owns_virtual_monitors() const;

    /// How a stream ended, told by its teardown just before its hold goes. The last stream's
    /// end decides: one ended on purpose ends the session at once; a lost or unexplained one
    /// (or none told, a launch that never streamed) a grace later.
    enum class end_e {
      clean,  ///< the host ended it ("Disconnect Monitor", the Web UI, a disconnect)
      ambiguous,  ///< its transport went (ENet's own timeout looks the same as a client's goodbye)
      lost,  ///< its transport was lost (no answer to pings)
    };
    /// `last_activity`: when its client was last heard from (on the steady clock). A grace counts
    /// from there, so the time it took to tell the client was gone (a ping timeout) and to tear the
    /// stream down counts toward it; none: from the stream's end.
    /// `hold`: the stream's own hold (its client: the end of one that said it's going is left out, but
    /// for a lost one, so the others' ends decide; its last packet never moves the grace's start).
    /// Never waits for the manager's lock (a teardown calls it, and lets go of its hold, under the stream
    /// lifecycle gate, while a VR layout POST may hold the lock through its readback): both are queued
    /// in order and taken in under the lock now if it's free, else as soon as it is.
    void stream_ends(end_e how, std::optional<std::chrono::steady_clock::time_point> last_activity = std::nullopt,
                     const std::shared_ptr<void> &hold = nullptr);

    /// Whether a hold here records and restores the desk layout (KDE Plasma).
    bool keeps_desk_layout() const;

    /// At a clean shutdown, once the streams are gone: puts every monitor back now, not a
    /// grace later (start() puts back what this couldn't). Called once nothing can take a hold
    /// any more (main.cpp: after the HTTP and RTSP threads end); a hold after it applies again.
    /// A desk layout whose session didn't end keeps its record for the next start().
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
    /// monitor it doesn't name goes off too); it applies now if a stream holds it, inside the
    /// desktop's write boundary (host_t::display_write). "" when taken, else why not (nothing
    /// changed; busy_prefix first when the boundary stayed busy).
    std::string set_plan(const nlohmann::json &body);

    /// How set_plan's answer starts when the desktop's write boundary stayed busy (nothing changed:
    /// ask again), and set_vr_layout's when it should be asked again (see there).
    static constexpr std::string_view busy = "busy: ";

    /// What set_vr_layout did with a layout it took.
    enum class vr_taken_e {
      written,  ///< written now (the VR layout is in force)
      pending,  ///< kept for the next connect (within pending_ttl)
      stale,  ///< older than one taken already (its seq): ignored
    };

    /// A layout waiting for the next connect is dropped once it's this old: Frametop sends one just
    /// before it connects, so an older one is another session's.
    static constexpr std::chrono::milliseconds pending_ttl {std::chrono::minutes {2}};

    /// Frametop's VR layout (POST /api/frametop/layout), each virtual monitor's paired client in
    /// `clients`. Written now while the VR layout is in force, else kept for the next connect. ""
    /// with *taken when taken, else why not: one whose write failed is not kept. One whose places took
    /// but a monitor the plan then turned on isn't placed is kept in force, its seq not taken, and the
    /// answer starts with `busy`, so the same send asked again is written.
    std::string set_vr_layout(vr_layout_t layout, vr_taken_e *taken = nullptr);

    /// The VR layout the Remote Monitor composition takes while it's in force (with_vr_layout), as
    /// it was last taken, in KDE's live coordinates (its frame moved onto its anchor's live place),
    /// and without real_monitors the real monitors where they are now (`current`); nullopt while
    /// it isn't in force (no session, or its end began) or nothing places it.
    std::optional<vr_layout_t> vr_layout_in_force() const;

    /// For the tests: the clock pending_ttl, the grace's start and every readback's deadline are
    /// measured on.
    void set_clock(std::function<std::chrono::steady_clock::time_point()> clock);

    /// How long a write's (or a rollback's) readback waits for KScreen to settle, asking again
    /// every settle_step: turning a monitor off makes its query time out for a few seconds.
    static constexpr std::chrono::milliseconds settle_time {std::chrono::seconds {8}};
    static constexpr std::chrono::milliseconds settle_step {250};

    /// For the tests: how a readback waits between asks (else it sleeps).
    void set_pause(std::function<void(std::chrono::milliseconds)> pause);

    /// The monitors as they are, the plan, whether it applies now, and on KDE the desk layout:
    /// whether a restore of it is pending, at which step and why. While a write holds the manager
    /// (a VR write's readback can take 8 to 16 s), the state last read, if it's under snapshot_ttl
    /// old, comes at once instead, with "snapshot": true; else it waits for the write.
    nlohmann::json state();
    static constexpr std::chrono::milliseconds snapshot_ttl {std::chrono::minutes {1}};

    int holders() const;

  private:
    void log(const std::string &line) const;
    /// A hold let go (its deleter): queued as stream_ends is, never waiting for the lock.
    void release(const std::string &client);
    void release_locked(const std::string &client);
    void stream_ends_locked(end_e how, std::optional<std::chrono::steady_clock::time_point> last_activity, const std::string &client);
    /// A stream's end or a hold let go, waiting for the lock (stream_ends, release).
    struct stream_event_t {
      bool release = false;  ///< a hold let go; else a stream's end
      std::string client;
      end_e how = end_e::ambiguous;
      std::optional<std::chrono::steady_clock::time_point> last_activity;
    };
    /// Queues `event`, then takes the queue in now if the lock is free, else from a scheduled run.
    void post_event(stream_event_t event);
    /// Takes in every queued event, in order. Each entry that reads the holds does this first.
    void drain_locked();
    /// The client a hold of this manager's was taken for ("": not said, or not one of its holds).
    std::string client_of(const std::shared_ptr<void> &hold) const;
    /// Asks put_back() for `generation` after `after`.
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
    /// False when the desktop refused (or the monitors couldn't be read): last_error_ says why.
    bool apply_locked();
    /// One pass of apply_locked; true when a monitor refused a size in it (now in refused_).
    bool apply_once_locked();
    /// Puts back every monitor this changed; false if some couldn't be (kept for later).
    bool restore_all_locked();
    /// Reads the store, once: the plan, what a previous run changed, the desk layout and flag.
    void load_locked();
    /// launch_refusal(), under the lock.
    std::string refusal_locked() const;
    /// Frametop's connect: the desk layout goes back where its entries wait, the rest is
    /// recorded, and both are saved before anything else changes. "" when the session starts,
    /// else why not (nothing changed).
    std::string connect_locked();
    /// The monitors without an entry in desk_, as they are now (one the plan changed as it was
    /// before that): into desk_, which sets the flag. False when they can't be read.
    bool record_desk_locked();
    enum class desk_write_e {
      keep_record,  ///< a connect's put-back, or a shutdown's: the record and flag stay
      end,  ///< step 4 and 5 of a session's end: each entry put back goes, the flag with the last
    };
    /// Writes desk_ to the monitors there now (all its places, modes, scales, on or off); an
    /// entry whose monitor or mode isn't there (or that the desktop kept on) keeps its entry.
    /// False when it wasn't written (everything kept).
    bool write_desk_locked(desk_write_e how);
    /// Applies `targets` (putting `what` back); once done nothing the plan changed is left to
    /// put back. False, with last_error_, when the desktop refused.
    bool put_targets_locked(const std::vector<target_t> &targets, const inventory_t &now, const std::string &what);
    /// The owner of a session's end (see above), if `generation` is still current: runs the
    /// steps from the one ending_ got to; one that doesn't complete asks for another try.
    void put_back(std::uint64_t generation);
    /// A step didn't complete: everything stays, and put_back() runs again a grace later.
    void retry_locked(const std::string &why);
    /// Publishes refusal_locked() for launch_refusal().
    void publish_locked();
    /// The VR layout is in force: the flag set, a session live and not ending.
    bool vr_in_force_locked() const;
    /// Whether a live virtual output keeps the desktop on, every real monitor off (Frametop #23).
    bool virtual_keeps_locked(const inventory_t &now) const;
    /// Writes vr_'s whole topology (vr_topology_locked) while the VR layout is in force, as one
    /// write, checked after against the whole topology; one that doesn't hold puts every output
    /// back as it was before it (restore_locked). False (last_error_) when it didn't take.
    bool write_vr_locked(std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt);
    /// vr_'s whole topology on the desktop as it is (frametop_vr_topology.h), or nullopt with *why.
    std::optional<vr_topology_t> vr_topology_locked(const inventory_t &now, std::string *why = nullptr) const;
    /// Every output back as `before` had it, checked after, every query and pause by `deadline`;
    /// false when it isn't (logged).
    bool restore_locked(const inventory_t &before, std::chrono::steady_clock::time_point deadline);
    /// The monitors once `settled` holds for them, asked again every settle_step until `deadline` on
    /// the clock (each query given that deadline, each pause cut short by it; settle_time / settle_step
    /// asks at most); else the last answer read (none: never read).
    std::optional<inventory_t> read_settled_locked(const std::function<bool(const inventory_t &)> &settled,
                                                   std::chrono::steady_clock::time_point deadline);
    /// Whether the monitors `now` are as desk_ has them (but the entries in `waiting`): on or off, and
    /// each on in its mode, scale and rotation, at its place relative to the others (KWin may move the
    /// whole desktop), its priority in the same order, and the recorded primary (when it's there and
    /// put back on) the desktop's primary. *why names the first that isn't.
    bool desk_holds_locked(const std::vector<std::string> &waiting, const inventory_t &now, std::string *why) const;
    /// Runs `write` inside the desktop's write boundary (host_t::display_write; as is without one).
    /// False: still busy after a while, nothing ran.
    bool in_display_write(const std::function<void()> &write);
    /// The store's state, its recovery fields (what a run left to put back) sorted by their owner:
    /// another owner's go to foreign_, kept for it; this owner's kept for it before come back.
    void sort_owners_locked(nlohmann::json &state);
    /// state()'s "desk_restore": whether a session's end is pending, at which step, and why.
    nlohmann::json desk_restore_state() const;
    /// Before one of the session's writes (while the VR layout is in force): the windows on the
    /// monitors `targets` turn off are recorded where they are, and a recorded one its user moved
    /// since the last write is let go (frametop_window_return.h).
    void windows_before_locked(const std::vector<target_t> &targets, const inventory_t &now);
    /// After that write, settled: where it left the recorded windows.
    void windows_after_locked();
    /// A session's end begins: a recorded window its user moved since the last write is let go.
    /// From here the end's own steps move them (the virtual monitors released, the desk written).
    void windows_check_locked();
    /// The desk layout is back: once KScreen has their monitors on, the windows in `record` go home.
    /// Called without the lock (the record taken out under it): KScreen may not answer for a while,
    /// so the wait has a deadline on the clock that counts each query, then KWin's own check of the
    /// output decides.
    void return_windows(window_return_t record, std::function<std::chrono::steady_clock::time_point()> clock,
                        std::function<void(std::chrono::milliseconds)> pause);

    platform_t &platform_;
    store_t &store_;
    schedule_fn schedule_;
    std::chrono::milliseconds grace_;
    log_fn log_;
    host_t host_;

    // (timed: state() waits for it in steps, and answers from its snapshot while a write holds it)
    mutable std::timed_mutex mutex_;
    // Writes under way that hold mutex_ (a VR or desk write, the plan's, a rollback: each with its
    // readback): state() answers from its snapshot meanwhile. Each one's end moves writes_done_, so
    // a composition that read KScreen without the lock knows a write came between.
    mutable std::atomic<int> writing_ {0};
    mutable std::atomic<std::uint64_t> writes_done_ {0};
    struct writing_t {
      const manager_t &m;
      explicit writing_t(const manager_t &owner): m {owner} {
        m.writing_.fetch_add(1, std::memory_order_acq_rel);
      }
      ~writing_t() {
        m.writes_done_.fetch_add(1, std::memory_order_acq_rel);
        m.writing_.fetch_sub(1, std::memory_order_acq_rel);
      }
      writing_t(const writing_t &) = delete;
      writing_t &operator=(const writing_t &) = delete;
    };
    // The last state() read under the lock, and when (the steady clock's, not clock_).
    mutable std::mutex snapshot_mutex_;
    std::optional<nlohmann::json> snapshot_;
    std::chrono::steady_clock::time_point snapshot_at_ {};
    // The ends and let-gos queued for the lock (post_event); taken only alone, or after mutex_.
    mutable std::mutex events_mutex_;
    std::deque<stream_event_t> events_;
    plan_t plan_;
    bool others_off_ = false;  // monitors the plan doesn't name go off too
    std::vector<monitor_t> before_;  // every monitor as it was when nothing was changed yet, for saved_'s places
    std::vector<monitor_t> saved_;  // before the first change; empty when nothing is changed
    std::map<std::string, wish_t> set_;  // what this made each changed monitor
    std::map<std::string, wish_t> pending_;  // what a change under way is making them (in the store, for a crash)
    refused_t refused_;  // the sizes a monitor didn't go into, this run: not asked of it again
    int holders_ = 0;
    bool loaded_ = false;  // the store read (load_locked())
    bool recovered_ = true;  // nothing a previous run left is waiting for start()
    bool held_ = false;  // a stream came since this started: it owns what's changed
    std::uint64_t generation_ = 0;  // a pending grace or recheck is stale once this moves
    std::string last_error_;
    // The desk layout (KDE): the entries recorded at Frametop's connect and not put back yet.
    // Held, it's the flag that a VR layout is in force; both are in the store for a restart.
    std::optional<std::vector<monitor_t>> desk_;
    // The store couldn't be read (it may have held the flag): the next session records nothing.
    bool desk_unknown_ = false;
    bool live_ = false;  // a Frametop session: its streams, then its grace
    std::optional<end_e> last_end_;  // how the last stream ended (none: not told)
    // When the client was last heard from, of the streams that ended since the last hold (none: not told).
    std::optional<std::chrono::steady_clock::time_point> last_activity_;
    std::string owner_;  // whose desktop this is (platform_t::session_owner)
    // What other owners' runs left to put back ({owner: their recovery fields}), kept for them as it was.
    nlohmann::json foreign_ = nlohmann::json::object();
    bool exit_requested_ = false;  // Frametop said it's going ("Disconnect Monitor") this session
    std::map<std::string, int> held_by_;  // the holds by their client ("": not said)
    std::set<std::string> going_;  // the clients that said they're going this session (let_go)
    // A session's end under way (put_back()): the step it got to, and what step 1 found.
    enum class step_e {
      release,  ///< 1: release the virtual monitors, dispatch the host's cleanup
      cleanup,  ///< 2: wait for that cleanup
      confirm,  ///< 3: their connectors retired
      write,  ///< 4 and 5: the desk layout written, the record and flag cleared
    };
    struct ending_t {
      step_e step = step_e::release;
      bool committed = false;  // step 1 began releasing: a launch is refused, not resumed
      std::vector<std::string> outputs;
      std::uint64_t cleanup = 0;
    };
    std::optional<ending_t> ending_;
    std::string ending_why_;  // why its last try didn't complete
    std::optional<std::uint64_t> recovery_ticket_;  // the host's start-up recovery, read once (start())
    // Frametop's VR layout (set_vr_layout): in force, or waiting for the next connect since
    // vr_received_; whether it's written; the real monitors a VR write moved (back to their desk
    // places when it no longer controls them); the last seq taken.
    std::optional<vr_layout_t> vr_;
    std::chrono::steady_clock::time_point vr_received_ {};
    bool vr_written_ = false;
    std::set<std::string> vr_moved_;
    // The last seq taken, and its sender's boot: counted again at each connect and session end, and
    // from a new boot (frametop_vr_layout.h).
    std::optional<std::uint64_t> vr_seq_;
    std::optional<std::string> vr_boot_;
    bool apply_failed_ = false;  // apply_locked()'s pass met a refusal
    // The windows KWin moved off the monitors a session's writes turned off, and where they go back
    // to; whether a write since windows_before_locked() leaves them to be read again.
    window_return_t windows_;
    bool windows_written_ = false;
    // A session's end took them out to send them home without the lock: connects wait meanwhile.
    bool returning_windows_ = false;
    std::function<std::chrono::steady_clock::time_point()> clock_ = [] {
      return std::chrono::steady_clock::now();
    };
    std::function<void(std::chrono::milliseconds)> pause_ = [](std::chrono::milliseconds wait) {
      std::this_thread::sleep_for(wait);
    };
    // refusal_locked(), for launch_refusal(): 0 none, 1 the previous run, 2 the last end.
    std::atomic<int> admission_ {0};
  };
}  // namespace frametop_monitors
