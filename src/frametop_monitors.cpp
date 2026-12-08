/**
 * @file src/frametop_monitors.cpp
 * @brief Frametop's plan for the host's physical monitors: the manager (see the header).
 */
#include "frametop_monitors.h"

#include <cctype>

#include <algorithm>

namespace frametop_monitors {
  namespace {
    using json = nlohmann::json;

    const monitor_t *find(const std::vector<monitor_t> &monitors, const std::string &id) {
      return find_monitor(monitors, id);
    }

    bool optional_integer(const json &place, const char *key) {
      return !place.contains(key) || place[key].is_number_integer();
    }

    // One monitor of the desk layout in the store, whole: what writing it back needs (on or
    // off, and on: its mode, scale and integer position), or nullopt.
    std::optional<monitor_t> desk_entry_from_json(const json &value) {
      for (const auto *flag : {"primary", "sideways", "any_mode"}) {
        if (value.is_object() && value.contains(flag) && !value[flag].is_boolean()) return std::nullopt;
      }
      if (!value.is_object() || !value.contains("id") || !value["id"].is_string() || !value.contains("on") ||
          !value["on"].is_boolean()) {
        return std::nullopt;
      }
      if (value["on"].get<bool>()) {
        const auto place = value.contains("place") ? value["place"] : json {};
        if (!place.is_object() || !place.contains("x") || !place["x"].is_number_integer() || !place.contains("y") ||
            !place["y"].is_number_integer() || (place.contains("scale") && !place["scale"].is_number()) ||
            !optional_integer(place, "rotation") || !optional_integer(place, "priority") || !value.contains("mode") ||
            !mode_from_json(value["mode"]) || !value.contains("scale") || !value["scale"].is_number()) {
          return std::nullopt;
        }
      }
      try {
        auto m = monitor_from_json(value);  // throws on a field of the wrong type ("primary": "yes")
        if (!m || (m->on && (!m->mode || !m->scale))) return std::nullopt;
        return m;
      } catch (...) {
        return std::nullopt;
      }
    }

    // The desk layout in the store: every entry whole, or nullopt (a record with a hole in it
    // would put back half a desk, or turn off a monitor it doesn't know).
    // `none`: the record says the desk had no real monitor (read fine at its connect: a desktop of
    // virtual outputs only), so [] is that desk; without it, [] is no record.
    std::optional<std::vector<monitor_t>> desk_from_json(const json &value, bool none = false) {
      if (!value.is_array() || (value.empty() && !none)) return std::nullopt;
      std::vector<monitor_t> desk;
      for (const auto &m : value) {
        auto parsed = desk_entry_from_json(m);
        if (!parsed || find_monitor(desk, parsed->id)) return std::nullopt;
        desk.push_back(std::move(*parsed));
      }
      return desk;
    }

    // What a run left to put back on its desktop, in the store: bound to the desktop's owner.
    constexpr const char *owned_keys[] {"saved", "set", "pending", "vr_layout", "desk_layout", "desk_no_real_monitor", "desk_unknown"};

    // Whether `record` (owned_keys' fields) has anything to put back.
    bool worth_keeping(const json &record) {
      const auto has = [&](const char *key) {
        return record.contains(key) && (record[key].is_array() || record[key].is_object()) && !record[key].empty();
      };
      return has("saved") || has("set") || has("pending") || record.value("vr_layout", false) == true ||
             record.value("desk_unknown", false) == true;
    }

    // The outputs on in `now`, the real monitors and the virtual ones, each with its logical size
    // (its mode over its scale, turned with it; 0 where that isn't known).
    outputs_t outputs_on(const inventory_t &now) {
      outputs_t on;
      for (const auto *list : {&now.monitors, &now.virtual_outputs}) {
        for (const auto &m : *list) {
          if (!m.on) continue;
          area_t area;
          if (m.mode && m.scale && *m.scale > 0) {
            area.width = static_cast<int>(m.mode->width / *m.scale + 0.5);
            area.height = static_cast<int>(m.mode->height / *m.scale + 0.5);
            if (m.sideways) std::swap(area.width, area.height);
          }
          on[m.id] = area;
        }
      }
      return on;
    }
  }  // namespace

  bool is_frametop_owner(std::string_view uuid, const std::vector<std::pair<std::string, std::string>> &paired) {
    return std::any_of(paired.begin(), paired.end(), [&](const auto &client) {
      return client.first == uuid && is_frametop_client(client.second);
    });
  }

  bool is_frametop_client(std::string_view name) {
    constexpr std::string_view prefix = "frametop-";
    return name.size() > prefix.size() && std::equal(prefix.begin(), prefix.end(), name.begin(), [](char a, char b) {
             return a == std::tolower(static_cast<unsigned char>(b));
           });
  }

  manager_t::manager_t(platform_t &platform, store_t &store, schedule_fn schedule, std::chrono::milliseconds grace,
                       log_fn log, host_t host):
      platform_ {platform},
      store_ {store},
      schedule_ {std::move(schedule)},
      grace_ {grace},
      log_ {std::move(log)},
      host_ {std::move(host)},
      admission_ {platform.keeps_desk_layout() ? 1 : 0} {}

  void manager_t::log(const std::string &line) const {
    if (log_) log_(line);
  }

  int manager_t::holders() const {
    std::lock_guard lock {mutex_};
    std::lock_guard events {events_mutex_};
    // (a let-go still queued for the lock counts as gone)
    return holders_ - static_cast<int>(std::count_if(events_.begin(), events_.end(), [](const stream_event_t &e) {
             return e.release;
           }));
  }

  bool manager_t::keeps_desk_layout() const {
    return platform_.keeps_desk_layout();
  }

  bool manager_t::save_locked() {
    json saved = json::array();
    for (const auto &m : saved_) saved.push_back(to_json(m));
    json desk = nullptr;
    if (desk_) {
      desk = json::array();
      for (const auto &m : *desk_) desk.push_back(to_json(m));
    }
    // One file, written whole (write_json_atomic): the flag is never on disk without its record. What
    // it puts back is this desktop owner's; other owners' records ride along as they were.
    json state {{"version", 1}, {"owner", owner_}, {"plan", to_json(plan_)}, {"others_off", others_off_}, {"saved", std::move(saved)}, {"set", to_json(set_)}, {"pending", to_json(pending_)}, {"vr_layout", desk_.has_value()}, {"desk_layout", std::move(desk)}, {"desk_no_real_monitor", desk_ && desk_->empty()}, {"desk_unknown", desk_unknown_}};
    if (!foreign_.empty()) state["others"] = foreign_;
    return store_.save(state);
  }

  void manager_t::settle_pending_locked(const inventory_t &now) {
    for (const auto &[id, wish] : pending_) {
      const auto *m = find(now.monitors, id);
      const auto *was = find(saved_, id);
      if (!m) continue;
      if (still_as_set(*m, wish)) {
        set_[id] = wish;
      } else if (was && !set_.contains(id) && !still_as_set(*m, as_it_is(*was))) {
        set_[id] = as_it_is(*m);  // part of it took (on, not yet in its mode)
      }
    }
    pending_.clear();
  }

  void manager_t::sort_owners_locked(json &state) {
    json others = state.contains("others") && state["others"].is_object() ? state["others"] : json::object();
    state.erase("others");
    // A record without an owner is from a build before records had one (one desktop session per
    // host then): the first session to load it takes it as its own, and it's saved with its owner.
    const bool legacy = !state.contains("owner");
    if (legacy && worth_keeping(state)) log("a record from before desktop owners were recorded is taken as this desktop's (" + owner_ + ")");
    const std::string owner = legacy ? owner_ : state["owner"].is_string() ? state["owner"].get<std::string>() : std::string {"?"};
    if (owner != owner_) {
      json theirs = json::object();
      for (const auto *key : owned_keys) {
        if (state.contains(key)) theirs[key] = state[key];
        state.erase(key);
      }
      if (worth_keeping(theirs) && !others.contains(owner)) {
        log("what another desktop's session (" + owner + ") left to put back is kept for it, not put back on this one (" + owner_ + ")");
        others[owner] = std::move(theirs);
      }
    }
    if (others.contains(owner_)) {
      // This owner's, kept while another's desktop was here: it's put back now (start()).
      log("putting back what this desktop's last session (" + owner_ + ") left, kept while another's ran");
      for (const auto &[key, value] : others[owner_].items()) state[key] = value;
      others.erase(owner_);
    }
    foreign_ = std::move(others);
  }

  void manager_t::load_locked() {
    if (loaded_) return;
    loaded_ = true;
    owner_ = platform_.session_owner();
    auto loaded = store_.load();
    if (loaded.state && loaded.state->is_object() && platform_.keeps_desk_layout()) sort_owners_locked(*loaded.state);
    if (loaded.unreadable && platform_.keeps_desk_layout()) {
      // It may have held the flag: the monitors may be in a VR layout now.
      log("the saved state couldn't be read: the next connect records no desk layout");
      desk_unknown_ = true;
    }
    if (const auto &state = loaded.state; state && state->is_object()) {
      try {
        desk_unknown_ = desk_unknown_ || (state->value("desk_unknown", false) == true && platform_.keeps_desk_layout());
        if (state->contains("plan")) {
          if (auto plan = plan_from_json((*state)["plan"], nullptr)) plan_ = std::move(*plan);
        }
        others_off_ = state->value("others_off", false) == true;
        if (state->contains("saved") && (*state)["saved"].is_array()) {
          for (const auto &m : (*state)["saved"]) {
            if (auto parsed = monitor_from_json(m)) saved_.push_back(std::move(*parsed));
          }
        }
        if (state->contains("set") && (*state)["set"].is_object()) {
          if (auto set = plan_from_json((*state)["set"], nullptr)) set_ = std::move(*set);
        }
        if (state->contains("pending") && (*state)["pending"].is_object()) {
          if (auto pending = plan_from_json((*state)["pending"], nullptr)) pending_ = std::move(*pending);
        }
      } catch (const std::exception &e) {
        log(std::string {"part of the saved state isn't readable: "} + e.what());
      }
      if (state->contains("vr_layout") && (*state)["vr_layout"] == true) {
        desk_ = desk_from_json(state->contains("desk_layout") ? (*state)["desk_layout"] : json {},
                               state->value("desk_no_real_monitor", false) == true);
        if (!desk_) {
          // As an unreadable store: the monitors may be in the VR layout, so the next session
          // records nothing; only what the plan changed goes back.
          log("the VR layout was in force but its desk layout isn't readable: the next connect records no desk layout");
          desk_unknown_ = platform_.keeps_desk_layout();
        } else if (!platform_.keeps_desk_layout()) {
          log("a desk layout recorded on another desktop isn't put back here");
          desk_.reset();
        }
      }
    }
    // Frametop's connects wait for start() while a previous run left something to put back.
    recovered_ = !desk_ && set_.empty() && pending_.empty();
    // On disk too: a restart before the next session still records nothing, and the flag
    // without its record is gone.
    if (desk_unknown_) save_locked();
    publish_locked();
  }

  bool manager_t::load() {
    std::lock_guard lock {mutex_};
    load_locked();
    return !recovered_;
  }

  bool manager_t::start() {
    // The host's own recovery after a restart (the display cleanup it queued at its start)
    // runs first: the desk layout is written on top of it. Its ticket is read once, and every
    // try waits for that one.
    std::uint64_t ticket = 0;
    {
      std::lock_guard lock {mutex_};
      if (!recovery_ticket_) recovery_ticket_ = host_.recovery_cleanup ? host_.recovery_cleanup() : 0;
      ticket = *recovery_ticket_;
    }
    const bool settled = !platform_.keeps_desk_layout() || !ticket || !host_.cleanup_done || host_.cleanup_done(ticket);
    std::lock_guard lock {mutex_};
    load_locked();
    if (recovered_) return true;
    // A stream that came since owns what is changed now: its release (and grace) puts it back.
    if (held_) {
      recovered_ = true;
    } else if (desk_) {
      if (!settled) {
        log("the host's display recovery hasn't finished: the desk layout goes back later");
        return false;
      }
      log("putting back the desk layout a previous run recorded");
      recovered_ = write_desk_locked(desk_write_e::end);
    } else {
      log("putting back the monitors a previous run changed");
      recovered_ = restore_all_locked();
    }
    publish_locked();
    return recovered_;
  }

  std::string manager_t::refusal_locked() const {
    if (!platform_.keeps_desk_layout()) return {};
    if (!recovered_) return "the desk layout a previous run left isn't back yet";
    if (returning_windows_) return "Frametop's last session's windows are still going back to their monitors";
    // Once its first step began releasing (see hold()).
    if (ending_ && ending_->committed) {
      return "Frametop's last session is still being put back";
    }
    return {};
  }

  std::string manager_t::launch_refusal() const {
    switch (admission_.load(std::memory_order_acquire)) {
      case 1:
        return "the desk layout a previous run left isn't back yet";
      case 2:
        return "Frametop's last session is still being put back";
      default:
        return {};
    }
  }

  void manager_t::publish_locked() {
    const auto why = refusal_locked();
    admission_.store(why.empty() ? 0 : recovered_ ? 2 : 1, std::memory_order_release);
  }

  bool manager_t::session_owns_virtual_monitors() const {
    std::lock_guard lock {mutex_};
    return platform_.keeps_desk_layout() && (live_ || ending_);
  }

  namespace {
    // A hold, by the client whose stream took it ("": not said).
    struct hold_t {
      manager_t *owner;
      std::string client;
    };
  }  // namespace

  std::string manager_t::client_of(const std::shared_ptr<void> &hold) const {
    const auto *h = static_cast<const hold_t *>(hold.get());
    return h && h->owner == this ? h->client : std::string {};
  }

  std::shared_ptr<void> manager_t::hold(std::string *refused, const std::string &client) {
    {
      std::lock_guard lock {mutex_};
      drain_locked();  // (an end and a let-go before this one first)
      load_locked();
      if (platform_.keeps_desk_layout()) {
        auto why = refusal_locked();
        if (why.empty() && ending_ && !ending_->committed) {
          // The end hadn't released anything yet (its step 1 checks the generation under the
          // lifecycle gate this launch holds): a resume. The session carries on, as it is.
          log("a Frametop stream came back before its session's end released anything: the session carries on");
          ending_.reset();
          live_ = true;
          publish_locked();
        }
        if (why.empty() && !live_) why = connect_locked();
        if (!why.empty()) {
          // Nothing changed: no plan, no stream, until the desk layout is safe.
          log("a Frametop stream is refused for now: " + why);
          if (refused) *refused = std::move(why);
          return nullptr;
        }
      }
      ++holders_;
      ++held_by_[client];
      going_.erase(client);  // (its stream back: it isn't going)
      held_ = true;
      ++generation_;  // a pending grace (or an end not begun) no longer ends it
      last_end_.reset();
      last_activity_.reset();
      exit_requested_ = false;
      if (vr_ && !vr_->for_session && clock_() - vr_received_ > pending_ttl) {
        log("a VR layout that waited too long for a connect is dropped: another session's");
        vr_.reset();
      }
      if (!plan_.empty() || others_off_ || !set_.empty()) apply_locked();
      if (vr_ && vr_in_force_locked()) {
        // A layout that waited for this connect is this session's now, written once the desk
        // layout is recorded (connect_locked, above).
        const bool waited = !vr_->for_session;
        vr_->for_session = true;
        if (!write_vr_locked() && waited) {
          // Refused and forgotten, as a POST's is: no composition writes it later, and its seq isn't
          // taken, so Frametop's next send is written fresh.
          log("the VR layout that waited for this connect couldn't be written: " + last_error_ + "; it's forgotten");
          vr_.reset();
          vr_seq_.reset();
          vr_boot_.reset();
        }
      }
    }
    return std::shared_ptr<void>(new hold_t {this, client}, [](hold_t *h) {
      h->owner->release(h->client);
      delete h;
    });
  }

  std::string manager_t::connect_locked() {
    if (desk_unknown_) {
      log("Frametop connected after its saved state couldn't be read: the monitors may be in a VR layout, so the "
          "desk layout isn't recorded this session");
      live_ = true;
      vr_seq_ = vr_ ? vr_->seq : std::nullopt;  // (a new session counts its layouts again, as below)
      vr_boot_ = vr_ ? vr_->boot : std::nullopt;
      return {};
    }
    const auto before = desk_;
    if (desk_) {
      // Entries a session's end couldn't put back (their monitor or mode wasn't there): never
      // recorded over, they go back first. No virtual monitor goes here: one may be the monitor
      // this launch resumes.
      log("Frametop connected with desk layout entries still waiting: they go back first");
      if (!write_desk_locked(desk_write_e::keep_record)) return "the desk layout from before couldn't be put back yet";
    }
    // The rest are the desk layout now. Only now: a stream later in the session would find
    // the VR layout. Without them there's no recovery record: no session.
    if (!record_desk_locked()) return "the monitors couldn't be read to record the desk layout";
    if (!save_locked()) {
      desk_ = before;  // what's on disk, if anything
      return "the desk layout couldn't be saved";
    }
    live_ = true;
    going_.clear();
    // A new session counts its layouts again: the one that waited for this connect, else none (a seq
    // from an older session, or a sender whose clock stepped back, never makes this one's stale).
    vr_seq_ = vr_ ? vr_->seq : std::nullopt;
    vr_boot_ = vr_ ? vr_->boot : std::nullopt;
    return {};
  }

  void manager_t::shut_down() {
    window_return_t windows;
    decltype(clock_) clock;
    decltype(pause_) pause;
    {
      std::lock_guard lock {mutex_};
      drain_locked();
      load_locked();
      ++generation_;  // no grace, recheck or end after this
      // The desk layout goes back; its record stays for the next start() unless no session
      // left a virtual monitor behind (its end hadn't confirmed them gone).
      const bool ended = !live_ && !ending_;
      live_ = false;
      if (desk_) {
        windows_check_locked();
        if (write_desk_locked(ended ? desk_write_e::end : desk_write_e::keep_record)) windows = std::exchange(windows_, {});
      } else {
        restore_all_locked();
      }
      clock = clock_, pause = pause_;
    }
    return_windows(std::move(windows), clock, pause);
  }

  void manager_t::stream_ends(end_e how, std::optional<std::chrono::steady_clock::time_point> last_activity,
                              const std::shared_ptr<void> &hold) {
    post_event({.release = false, .client = client_of(hold), .how = how, .last_activity = last_activity});
  }

  void manager_t::stream_ends_locked(end_e how, std::optional<std::chrono::steady_clock::time_point> last_activity,
                                     const std::string &client) {
    // Not one whose client said it's going (its panel's "Disconnect Monitor"): it ended on purpose, so its
    // clean or unexplained end doesn't decide for the others (a launch of another client's that never
    // streamed still waits the grace), and another stream's grace counts from that stream's own last
    // packet. A lost one still waits the grace, as any lost end does.
    if (!client.empty() && going_.contains(client)) {
      if (how == end_e::lost) last_end_ = how;
      return;
    }
    last_end_ = how;
    // The latest of the ended streams' clients: the session was alive until then.
    if (last_activity) last_activity_ = last_activity_ ? std::max(*last_activity_, *last_activity) : *last_activity;
  }

  void manager_t::post_event(stream_event_t event) {
    {
      std::lock_guard events {events_mutex_};
      events_.push_back(std::move(event));
    }
    std::unique_lock lock {mutex_, std::try_to_lock};
    if (!lock) {
      if (schedule_) {
        // (busy: a VR write's readback, say) taken in once it's free, never on the caller's thread
        schedule_(std::chrono::milliseconds {0}, [this] {
          std::lock_guard later {mutex_};
          drain_locked();
        });
        return;
      }
      lock.lock();
    }
    drain_locked();
  }

  void manager_t::drain_locked() {
    for (;;) {
      stream_event_t event;
      {
        std::lock_guard events {events_mutex_};
        if (events_.empty()) return;
        event = std::move(events_.front());
        events_.pop_front();
      }
      if (event.release) release_locked(event.client);
      else stream_ends_locked(event.how, event.last_activity, event.client);
    }
  }

  bool manager_t::let_go(const std::string &client) {
    std::lock_guard lock {mutex_};
    drain_locked();
    if (!live_) return true;  // (the session's end under way, or none: it isn't this one's to release)
    // One panel going while another client's stream goes on (one not going itself): only that client
    // goes. Its monitor is released as any client's is, and the session, its desk record and its other
    // streams carry on; a later end of theirs is judged on its own.
    if (!client.empty()) {
      going_.insert(client);
      const bool others = std::any_of(held_by_.begin(), held_by_.end(), [&](const auto &held) {
        return held.second > 0 && !going_.contains(held.first);
      });
      if (others) {
        log(client + " disconnected while another of Frametop's streams goes on: its monitor is released, the session carries on");
        return false;
      }
    }
    exit_requested_ = true;  // Frametop said it's going: its last stream's end needs no grace
    if (holders_ > 0 || !schedule_) return true;
    // Not at once: an ft-stream that says this on every exit, a restart's too, relaunches within a few
    // seconds, and hold() then carries the session on (its generation), its monitor kept.
    log("Frametop disconnected: the desk layout comes back in " +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(relaunch_window).count()) +
        " ms unless a stream comes back first");
    restore_later_locked(++generation_, std::min(grace_, relaunch_window));
    return true;
  }

  manager_t::display_use_e manager_t::display_use(const std::string &id) {
    const auto same = [&](const std::string &other) {
      return id.size() == other.size() && std::equal(id.begin(), id.end(), other.begin(), [](unsigned char a, unsigned char b) {
               return std::tolower(a) == std::tolower(b);
             });
    };
    std::lock_guard lock {mutex_};
    load_locked();
    const auto now = platform_.inventory();
    if (!now) return display_use_e::hold_after;
    const auto m = std::find_if(now->monitors.begin(), now->monitors.end(), [&](const monitor_t &x) {
      return same(x.id);
    });
    if (m == now->monitors.end()) return display_use_e::none;
    const auto plan = plan_for(*now);
    const auto wish = plan.find(m->id);
    if (wish == plan.end()) return display_use_e::hold_after;
    if (wish->second.on) return m->on ? display_use_e::hold_after : display_use_e::hold_first;
    // Off in the plan: refused unless it stays on, as the one the desktop needs.
    if (!m->on) return display_use_e::refuse;
    const auto targets = targets_locked(plan, *now, nullptr);
    return std::any_of(targets.begin(), targets.end(), [&](const target_t &t) {
             return t.id == m->id && !t.on;
           }) ?
             display_use_e::refuse :
             display_use_e::hold_after;
  }

  void manager_t::release(const std::string &client) {
    post_event({.release = true, .client = client});
  }

  void manager_t::release_locked(const std::string &client) {
    holders_ = std::max(0, holders_ - 1);
    if (const auto it = held_by_.find(client); it != held_by_.end() && --it->second <= 0) held_by_.erase(it);
    const auto generation = ++generation_;
    if (!schedule_) return;
    if (holders_ == 0) {
      if (set_.empty() && !live_) return;
      // A Frametop session ends at once when its last stream was ended on purpose (by the host,
      // or after Frametop said it's going), once relaunch_window has passed with no stream back (a
      // restart's relaunch); a lost or unexplained end (or a launch that never streamed) waits the
      // grace for a resume.
      const bool at_once = live_ && (last_end_ == end_e::clean || (exit_requested_ && last_end_ != end_e::lost));
      // The grace counts from when its client was last heard from (spec story 21: the desk layout back
      // within it of the Frame vanishing): telling it was gone and the teardown come out of it.
      auto wait = grace_;
      if (last_activity_) {
        const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(clock_() - *last_activity_);
        wait = std::clamp(grace_ - since, std::chrono::milliseconds {0}, grace_);
      }
      const auto heard_ago = last_activity_ ? " (its client last heard " +
                                                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(clock_() - *last_activity_).count()) +
                                                " ms ago)" :
                                              std::string {};
      if (at_once) wait = std::min(grace_, relaunch_window);  // (its client's last packet aside: it went on purpose)
      log(std::string {"the last Frametop stream ended"} + heard_ago + ": " + (desk_ ? "the desk layout comes" : "the monitors go") + " back " +
          (at_once ? "in " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(wait).count()) + " ms unless a stream comes back first" :
                     "in " + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(wait).count()) + " ms" +
                                               (last_activity_ ? " (" + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(grace_).count()) +
                                                                   " s from its client's last word)" :
                                                                 std::string {})));
      restore_later_locked(generation, wait);
    } else if (!set_.empty()) {
      schedule_(recheck_after, [this, generation] {
        // Inside the desktop's write boundary, before the lock: never in the middle of a composition.
        const bool ran = in_display_write([this, generation] {
          std::lock_guard lock {mutex_};
          drain_locked();
          if (generation == generation_ && holders_ > 0) {
            apply_locked();
            write_vr_locked();
          }
        });
        if (!ran) log("the monitors weren't checked again: the desktop's layout was being changed");
      });
    }
  }

  bool manager_t::in_display_write(const std::function<void()> &write) {
    if (!host_.display_write) {
      write();
      return true;
    }
    return host_.display_write(write);
  }

  void manager_t::restore_later_locked(std::uint64_t generation, std::chrono::milliseconds after) {
    // Never on the caller's thread: a stream's teardown holds the stream lifecycle gate.
    schedule_(after, [this, generation] {
      put_back(generation);
    });
  }

  void manager_t::retry_locked(const std::string &why) {
    // No cap: a desk layout half put back is worse than a wait. It shows in state().
    ending_why_ = why;
    log(why + ": the desk layout stays recorded, Frametop's connects wait, and this is tried again in " +
        std::to_string(std::chrono::duration_cast<std::chrono::seconds>(grace_).count()) + " s");
    if (schedule_) restore_later_locked(++generation_, grace_);
  }

  void manager_t::put_back(std::uint64_t generation) {
    const auto current = [this, generation] {
      return generation == generation_ && holders_ == 0;
    };
    ending_t ending;
    {
      std::lock_guard lock {mutex_};
      drain_locked();
      if (!current()) return;  // a stream came since, or another end took over
      if (!platform_.keeps_desk_layout()) {
        // No desk layout here (Hyprland, Windows): what the plan changed goes back, and that's all.
        if (!restore_all_locked() && schedule_) restore_later_locked(++generation_, grace_);
        return;
      }
      live_ = false;
      going_.clear();
      if (!ending_) ending_.emplace();
      // Each try's own steps move the windows; a move by hand before it (or between tries) doesn't
      // go back.
      windows_check_locked();
      ending = *ending_;
    }
    // Each host step runs without this lock (a stream's teardown takes it while it holds the
    // stream lifecycle gate); after each, nothing goes on unless this end is still current.
    if (ending.step == step_e::release) {
      // 1. Under the lifecycle gate, if no stream came: from here a launch is refused, not resumed.
      const auto released = host_.release_virtual_monitors ? host_.release_virtual_monitors([this, &current] {
        std::lock_guard lock {mutex_};
        if (!current() || !ending_) return false;
        ending_->committed = true;  // hold() refuses from now on, until the end is done
        publish_locked();
        return true;
      }) :
                                                             release_t {};
      std::lock_guard lock {mutex_};
      if (!current() || !ending_) return;
      if (!released.current) return;  // a stream came back first: hold() carried the session on
      ending_->outputs.insert(ending_->outputs.end(), released.outputs.begin(), released.outputs.end());
      ending_->cleanup = released.cleanup;
      if (!released.released) return retry_locked("a virtual monitor of Frametop's couldn't be released yet");
      windows_check_locked();  // the release may have taken an output away
      ending_->step = step_e::cleanup;
      ending = *ending_;
    }
    if (ending.step == step_e::cleanup) {
      // 2. That dispatch's restore applies its own saved topology: it runs before the desk write.
      const bool done = !ending.cleanup || !host_.cleanup_done || host_.cleanup_done(ending.cleanup);
      std::lock_guard lock {mutex_};
      if (!current() || !ending_) return;
      if (!done) return retry_locked("the host's display cleanup hasn't finished");
      windows_check_locked();  // the cleanup takes the virtual monitors' outputs away
      ending_->step = step_e::confirm;
      ending = *ending_;
    }
    if (ending.step == step_e::confirm) {
      // 3. A release can succeed with the connector still there: KDE keeps it as the last
      // output to capture while no real monitor is on (the VR layout). Its owner is gone, so it
      // goes by its name from step 1, once the desk layout's real monitors are back to take
      // over. Every retry starts here.
      bool retired = ending.outputs.empty() || !host_.retired || host_.retired(ending.outputs);
      if (!retired) {
        {
          std::lock_guard lock {mutex_};
          if (!current() || !ending_) return;
          if (desk_ && !write_desk_locked(desk_write_e::keep_record)) {
            return retry_locked("the desk layout couldn't be written: " + last_error_);
          }
        }
        retired = host_.retire_outputs && host_.retire_outputs([this, &current] {
          std::lock_guard lock {mutex_};
          return current();
        }, ending.outputs);
      }
      std::lock_guard lock {mutex_};
      if (!current() || !ending_) return;
      if (!retired) {
        std::string names;
        for (const auto &o : ending.outputs) names += (names.empty() ? "" : ", ") + o;
        return retry_locked("a virtual monitor of Frametop's is still connected (" + names + ")");
      }
      ending_->step = step_e::write;
    }
    window_return_t windows;
    decltype(clock_) clock;
    decltype(pause_) pause;
    {
      std::lock_guard lock {mutex_};
      if (!current() || !ending_) return;
      windows_check_locked();
      // 4 and 5: the recorded layout, never one read back; each entry put back goes, and the
      // flag with the last. Without a record (the store unreadable): what the plan changed.
      if (desk_ ? !write_desk_locked(desk_write_e::end) : !restore_all_locked()) {
        return retry_locked("the desk layout couldn't be written: " + last_error_);
      }
      ending_.reset();
      ending_why_.clear();
      vr_written_ = false;
      vr_moved_.clear();  // the desk layout is back: nothing a VR write moved is left
      if (vr_ && vr_->for_session) vr_.reset();  // one that came since waits for the next connect (pending_ttl)
      vr_seq_ = vr_ ? vr_->seq : std::nullopt;  // the session's count ends with it
      vr_boot_ = vr_ ? vr_->boot : std::nullopt;
      publish_locked();
      if (desk_unknown_) {
        desk_unknown_ = false;  // the session it kept from recording is over
        save_locked();
      }
      windows = std::exchange(windows_, {});
      clock = clock_, pause = pause_;
      returning_windows_ = !windows.empty();  // Frametop's next connect waits for them
      publish_locked();
    }
    // The end is done; the windows go home without the lock, so a wait on KScreen holds up neither
    // the state nor the plan. A connect meanwhile is refused (refusal_locked): one that turned
    // their monitor off again before they're back would find nothing to record for them.
    return_windows(std::move(windows), clock, pause);
    std::lock_guard lock {mutex_};
    returning_windows_ = false;
    publish_locked();
  }

  bool manager_t::record_desk_locked() {
    const auto now = platform_.inventory();
    if (!now) {
      log("couldn't read the monitors at Frametop's connect");
      return false;
    }
    if (now->monitors.empty() && !desk_) {
      // Read fine, with no real monitor (only virtual outputs): a desk with none, recorded as that
      // (the flag set, nothing to put back), so the session goes on and a virtual output anchors the
      // VR layout (frametop_vr_topology.h). Only an unreadable desktop waits for a retry.
      desk_.emplace();
      log("recorded the desk layout (no real monitor: only virtual outputs)");
      return true;
    }
    std::vector<monitor_t> recorded;
    for (const auto &m : now->monitors) {
      if (desk_ && find(*desk_, m.id)) continue;  // its entry waits to go back: kept as it is
      // A monitor the plan changed (and nobody since) is in the desk layout as it was before.
      const auto *was = find(saved_, m.id);
      const auto made = set_.find(m.id);
      recorded.push_back(was && made != set_.end() && still_as_set(m, made->second) ? *was : m);
    }
    if (recorded.empty()) return true;
    if (!desk_) desk_.emplace();
    desk_->insert(desk_->end(), recorded.begin(), recorded.end());
    log("recorded the desk layout (" + std::to_string(recorded.size()) + " monitors)");
    return true;
  }

  bool manager_t::write_desk_locked(desk_write_e how) {
    const writing_t writing {*this};
    const auto deadline = clock_() + settle_time;
    const auto now = platform_.inventory_until(deadline);
    if (!now) {
      log("couldn't read the monitors to put the desk layout back");
      return false;
    }
    std::vector<target_t> targets;
    std::vector<std::string> waiting;  // entries not as recorded once this is done
    for (const auto &was : *desk_) {
      const auto *m = find(now->monitors, was.id);
      if (!m) {
        log(was.id + " isn't there now: its desk place waits for it, and the rest goes back");
        waiting.push_back(was.id);
        continue;
      }
      if (!was.on) {
        if (m->on) targets.push_back({was.id, false, std::nullopt, json::object()});
        continue;
      }
      // Its whole place, as recorded: position, scale, rotation, primary.
      target_t t {was.id, true, was.mode, was.place, was.scale};
      if (t.mode && !m->modes.empty() && std::none_of(m->modes.begin(), m->modes.end(), [&](const video_mode_t &x) {
            return same_mode(x, *t.mode);
          })) {
        log(was.id + " doesn't have its desk mode now: the rest of its place goes back, and the mode waits");
        t.mode.reset();
        waiting.push_back(was.id);
      }
      targets.push_back(std::move(t));
    }
    std::string kept;
    keep_one_on(targets, *now, &kept);
    if (!kept.empty()) {
      // One kept on keeps its entry: it goes off when a monitor recorded on is back.
      log(kept + " stays on: the desktop needs one display; it goes off when its desk allows");
      for (const auto &was : *desk_) {
        if (!was.on && std::none_of(targets.begin(), targets.end(), [&](const target_t &t) {
              return t.id == was.id;
            })) {
          if (const auto *m = find(now->monitors, was.id); m && m->on) waiting.push_back(was.id);
        }
      }
    }
    if (!targets.empty()) {
      if (const auto error = platform_.apply(targets, *now); !error.empty()) {
        last_error_ = error;
        log("couldn't put the desk layout back: " + error);
        return false;
      }
    }
    // Read back before anything is let go: a write the desktop took and didn't apply (KWin refusing a
    // place silently), or a desktop that can't be read now, keeps the record and the flag for a retry.
    std::string why;
    const auto after = read_settled_locked([&](const inventory_t &inv) {
      return desk_holds_locked(waiting, inv, nullptr);
    }, deadline);
    if (!after || !desk_holds_locked(waiting, *after, &why)) {
      last_error_ = after ? why : "couldn't read the monitors after writing the desk layout";
      log("the desk layout isn't back (" + last_error_ + "): it stays recorded");
      return false;
    }
    // Every monitor there is as it was in the desk layout: nothing the plan changed is left.
    put_targets_locked({}, *now, "the desk layout");
    if (how == desk_write_e::end) {
      std::erase_if(*desk_, [&](const monitor_t &m) {
        return std::find(waiting.begin(), waiting.end(), m.id) == waiting.end();
      });
      if (desk_->empty()) desk_.reset();  // and with it the flag
    }
    if (!save_locked() && how == desk_write_e::end) log("couldn't save that the desk layout is back: a restart puts it back again");
    log(how == desk_write_e::keep_record ? "the desk layout is back, and stays recorded" :
        desk_ ? "the desk layout is back, but for what isn't there to take it" : "the desk layout is back");
    return true;
  }

  bool manager_t::desk_holds_locked(const std::vector<std::string> &waiting, const inventory_t &now, std::string *why) const {
    // The desk record as a whole topology (frametop_vr_topology.h), each entry checked whole: its place
    // relative to the first one on, its mode, scale, rotation and priority order as recorded, and the
    // recorded primary the primary.
    vr_topology_t desk;
    for (const auto &was : *desk_) {
      if (std::find(waiting.begin(), waiting.end(), was.id) != waiting.end()) continue;
      const auto at = was.on ? live_place(was) : std::nullopt;
      desk.outputs[was.id] = {was.on, at.value_or(vr_point_t {})};
      if (!was.on) continue;
      desk.exact[was.id] = was;
      if (desk.anchor.empty() && at) desk.anchor = was.id;
      // The recorded primary, there and put back on: the desktop's primary again (priority 1), not only
      // first of the recorded ones (an output the record doesn't have can hold priority 1 ahead of it).
      if (was.primary && find(now.monitors, was.id)) desk.primary = was.id;
    }
    std::string failed;
    if (vr_topology_holds(desk, now, &failed)) return true;
    if (why) *why = failed.find(" isn't as the VR layout has it") != std::string::npos ?
                      failed.substr(0, failed.find(' ')) + " isn't on, off or placed as the desk layout has it" :
                      failed;
    return false;
  }

  bool manager_t::put_targets_locked(const std::vector<target_t> &targets, const inventory_t &now, const std::string &what) {
    if (!targets.empty()) {
      if (const auto error = platform_.apply(targets, now); !error.empty()) {
        last_error_ = error;
        log("couldn't put " + what + " back: " + error);
        return false;
      }
    }
    saved_.clear();
    set_.clear();
    pending_.clear();
    last_error_.clear();
    return true;
  }

  bool manager_t::apply_locked() {
    const writing_t writing {*this};
    // A size refused: once more, without it, which puts that monitor back from wherever the
    // desktop left it (Hyprland falls back to another of its modes).
    apply_failed_ = false;
    if (apply_once_locked()) apply_once_locked();
    return !apply_failed_;
  }

  bool manager_t::apply_once_locked() {
    const auto now = platform_.inventory();
    if (!now) {
      last_error_ = "couldn't read the monitors";
      log(last_error_);
      apply_failed_ = true;
      return false;
    }
    settle_pending_locked(*now);
    if (set_.empty()) {
      saved_.clear();
      before_ = now->monitors;
    }
    std::string kept_on, refused;
    const auto plan = plan_for(*now, &refused);
    const auto targets = targets_locked(plan, *now, &kept_on);
    last_error_ = kept_on.empty() ? refused : kept_on + " stays on: the desktop needs one display";
    if (!kept_on.empty()) log(last_error_);
    // Each monitor is saved as it is just before this first changes it, and what it's being
    // made is in the store (pending) before the change, for a crash.
    for (const auto &t : targets) {
      if (!plan.contains(t.id)) continue;  // going back: set_ has it already
      if (!set_.contains(t.id)) {
        const auto *m = find(now->monitors, t.id);
        std::erase_if(saved_, [&](const monitor_t &x) {
          return x.id == t.id;
        });
        // One a VR write moved or turned off (its panel hidden): as the desk record has it, the user's,
        // not as the VR layout left it, so letting the plan go never puts it back off (Frametop #23: the
        // switch-off write brought DP-2 back, and the plan's going-back turned it off again).
        const auto *desk = desk_ && vr_moved_.contains(t.id) ? find(*desk_, t.id) : nullptr;
        saved_.push_back(desk ? *desk : *m);
        // Where it was before any change: turning another monitor off may have moved it since
        // (Hyprland's auto places), and back there it would overlap that one.
        if (const auto *was = find(before_, t.id);
            !desk && was && was->on && was->sideways == m->sideways && still_as_set(*m, as_it_is(*was))) {
          saved_.back().place = was->place;
        }
      }
      pending_[t.id] = {t.on, t.mode, t.scale};
    }
    if (targets.empty()) {
      if (set_.empty()) saved_.clear();
      save_locked();
      return false;
    }
    save_locked();
    windows_before_locked(targets, *now);
    if (const auto error = platform_.apply(targets, *now); !error.empty()) {
      last_error_ = error;
      apply_failed_ = true;
      log("couldn't change the monitors: " + error);
    }
    for (const auto &[id, wish] : pending_) set_[id] = wish;
    pending_.clear();
    // What each one is now, for the check that it's still as this left it. One that is as it
    // was saved (the change didn't take, or it went back) has nothing left to put back.
    bool refused_one = false;
    if (const auto after = platform_.inventory()) {
      // A mode the desktop took and the monitor didn't: that size isn't asked of it again.
      for (const auto &t : not_taken(targets, *after)) {
        refused_[t.id].push_back({t.mode->width, t.mode->height, 0});
        refused_one = true;
        log(t.id + " didn't go into " + std::to_string(t.mode->width) + "x" + std::to_string(t.mode->height) +
            ": it's put back as it was");
      }
      for (const auto &t : targets) {
        const auto *m = find(after->monitors, t.id);
        const auto *was = find(saved_, t.id);
        if (!m || !set_.contains(t.id)) continue;
        if (was && still_as_set(*m, as_it_is(*was))) {
          set_.erase(t.id);
        } else {
          set_[t.id] = as_it_is(*m);
        }
      }
    }
    std::erase_if(saved_, [&](const monitor_t &x) {
      return !set_.contains(x.id);
    });
    save_locked();
    windows_after_locked();
    return refused_one;
  }

  plan_t manager_t::plan_for(const inventory_t &now, std::string *said) const {
    auto plan = others_off_ ? with_others_off(plan_, now) : plan_;
    if (vr_ && vr_->real_monitors && vr_in_force_locked()) {
      // A monitor whose panel is hidden (or that has none) is off in the VR layout: the plan
      // agrees, so the two never turn it on and off in turn.
      for (const auto &id : vr_->off) {
        if (find(now.monitors, id)) plan[id] = wish_t {false, std::nullopt, std::nullopt};
      }
    }
    return without_refused(resolve_sizes(std::move(plan), now, saved_), now, refused_, said);
  }

  std::vector<target_t> manager_t::targets_locked(const plan_t &plan, const inventory_t &now, std::string *kept_on) const {
    // Monitors this changed that the plan no longer names go back as they were, and so do the
    // mode and scale of one it keeps on in its own ("Its own mode" picked after another). One
    // that keeps a picked mode but goes back to its own scale (or the other way) goes back with
    // the picked one in place.
    std::vector<std::string> back;
    for (const auto &[id, made] : set_) {
      const auto wish = plan.find(id);
      const auto *was = find(saved_, id);
      if (wish == plan.end() ||
          (wish->second.on && (!wish->second.mode || !wish->second.scale) && made.on && was && was->on)) {
        back.push_back(id);
      }
    }
    auto targets = restore_targets(back, saved_, set_, now);
    for (auto &t : targets) {
      const auto wish = plan.find(t.id);
      if (wish == plan.end()) continue;
      if (wish->second.mode) t.mode = wish->second.mode;
      if (wish->second.scale) t.scale = wish->second.scale;
    }
    std::erase_if(targets, [&](const target_t &t) {
      const auto *m = find(now.monitors, t.id);
      return m && plan.contains(t.id) && still_as_set(*m, {t.on, t.mode, t.scale});  // nothing left to change
    });
    std::string kept;
    const bool keeps = virtual_keeps_locked(now);
    for (const auto &t : plan_targets(plan, now, saved_, &kept, keeps)) {
      if (std::none_of(targets.begin(), targets.end(), [&](const target_t &x) {
            return x.id == t.id;
          })) {
        targets.push_back(t);
      }
    }
    if (kept.empty()) keep_one_on(targets, now, &kept, keeps);  // with the ones going back too
    if (kept_on) *kept_on = kept;
    return targets;
  }

  bool manager_t::restore_all_locked() {
    const writing_t writing {*this};
    if (set_.empty() && pending_.empty()) {
      saved_.clear();
      save_locked();
      return true;
    }
    const auto now = platform_.inventory();
    if (!now) {
      log("couldn't read the monitors to put them back");
      return false;
    }
    settle_pending_locked(*now);
    std::vector<std::string> ids;
    for (const auto &[id, wish] : set_) ids.push_back(id);
    if (!put_targets_locked(restore_targets(ids, saved_, set_, *now), *now, "the monitors")) return false;
    save_locked();
    return true;
  }

  std::string manager_t::set_plan(const json &body) {
    if (!body.is_object() || !body.contains("monitors")) return "the body is {\"monitors\": {...}}";
    if (body.contains("others_off") && !body["others_off"].is_boolean()) return "others_off is true or false";
    const bool others_off = body.value("others_off", false);
    std::string error;
    auto plan = plan_from_json(body["monitors"], &error);
    if (!plan) return error;
    // Inside the desktop's write boundary, as a VR layout's write is: the plan's changes and the VR
    // write after them never interleave with a Remote Monitor's composition.
    const bool ran = in_display_write([&] {
      std::lock_guard lock {mutex_};
      drain_locked();
      load_locked();
      const auto now = platform_.inventory();
      if (!now) {
        error = "couldn't read the monitors";
        return;
      }
      const auto whole = resolve_sizes(others_off ? with_others_off(*plan, *now) : *plan, *now, saved_);
      std::vector<monitor_t> going_back;
      for (const auto &[id, wish] : set_) {
        const auto *was = find(saved_, id);
        if (!whole.contains(id) && was) going_back.push_back(*was);
      }
      if (error = validate(whole, *now, going_back, virtual_keeps_locked(*now)); !error.empty()) return;
      plan_ = std::move(*plan);
      others_off_ = others_off;
      save_locked();
      if (holders_ > 0 || !set_.empty()) apply_locked();
      write_vr_locked();  // a monitor the plan turned on goes where the VR layout has it
    });
    if (!ran) return std::string {busy} + "the desktop's layout is being changed; try again";
    return error;
  }

  bool manager_t::vr_in_force_locked() const {
    return platform_.keeps_desk_layout() && desk_.has_value() && live_ && !ending_;
  }

  bool manager_t::virtual_keeps_locked(const inventory_t &now) const {
    // Frametop #23: with its VR layout in force over the real monitors, a live virtual output keeps
    // the desktop on, so every real one can be off while all their panels are hidden.
    return vr_ && vr_->real_monitors && !vr_->hidden.empty() && vr_in_force_locked() && virtual_on(now);
  }

  std::optional<vr_topology_t> manager_t::vr_topology_locked(const inventory_t &now, std::string *why) const {
    // The clients' outputs as they are now (a reused connector name is another client's then).
    return vr_topology({now, desk_ ? &*desk_ : nullptr, *vr_, vr_moved_, [this](const std::string &client) -> std::optional<std::string> {
                          const auto it = vr_->clients.find(client);
                          return it != vr_->clients.end() && host_.client_output ? host_.client_output(it->second) : std::nullopt;
                        }},
                       why);
  }

  bool manager_t::restore_locked(const inventory_t &before, std::chrono::steady_clock::time_point deadline) {
    const writing_t writing {*this};
    // Every output back as it was before the write: the whole topology, not only what it sent, with
    // each one's whole place (scale, rotation, priority: which one is primary), not only where.
    const auto now = platform_.inventory_until(deadline);
    if (!now) {
      log("couldn't read the monitors to put them back as they were before the VR layout");
      return false;
    }
    vr_topology_t was;
    for (const auto *list : {&before.monitors, &before.virtual_outputs}) {
      for (const auto &m : *list) {
        const auto p = m.on ? live_place(m) : std::nullopt;
        if (m.on && !p) continue;
        was.outputs[m.id] = {m.on, p.value_or(vr_point_t {})};
        if (m.on && was.anchor.empty() && find(before.monitors, m.id)) was.anchor = m.id;
        if (m.on && m.primary) was.primary = m.id;
      }
    }
    // Each output's whole place as the snapshot had it; and the priority order as one batch: KDE
    // renumbers priorities when outputs go off or on, so if any output's isn't as before, every
    // output on goes back with its own (one left out could be ranked ahead of another).
    const auto priority = [](const monitor_t &m) {
      return m.place.is_object() && m.place.contains("priority") && m.place["priority"].is_number() ? m.place["priority"].get<int>() : 0;
    };
    const auto rotation = [](const monitor_t &m) {
      return m.place.is_object() && m.place.contains("rotation") && m.place["rotation"].is_number() ? m.place["rotation"].get<int>() : 0;
    };
    bool order_lost = false;
    for (const auto *list : {&before.monitors, &before.virtual_outputs}) {
      for (const auto &b : *list) {
        const auto *m = find(now->monitors, b.id);
        if (!m) m = find(now->virtual_outputs, b.id);
        if (b.on && m && priority(b) != priority(*m)) order_lost = true;
      }
    }
    // And the places as one batch too: if any output isn't where it was (KWin may have moved the
    // whole desktop), every one goes back to its own, so none lands on another's or at a negative.
    for (const auto &[id, o] : was.outputs) {
      const auto *m = find(now->monitors, id);
      if (!m) m = find(now->virtual_outputs, id);
      if (m && o.on && (!m->on || live_place(*m) != o.at)) order_lost = true;
    }
    std::vector<target_t> back;
    for (const auto &[id, o] : was.outputs) {
      const auto *m = find(now->monitors, id);
      if (!m) m = find(now->virtual_outputs, id);
      if (!m) continue;
      if (!o.on) {
        if (m->on) back.push_back({id, false, std::nullopt, json::object()});
        continue;
      }
      const auto *b = find(before.monitors, id);
      if (!b) b = find(before.virtual_outputs, id);
      was.exact[id] = *b;
      const bool same = m->on && live_place(*m) == o.at && b->primary == m->primary && rotation(*b) == rotation(*m) &&
                        (!b->mode || (m->mode && same_mode(*m->mode, *b->mode))) && (!b->scale || (m->scale && same_scale(*m->scale, *b->scale)));
      if (same && !order_lost) continue;
      back.push_back({id, true, b->mode, b->place, b->scale});
    }
    if (!back.empty()) {
      if (const auto error = platform_.apply(back, *now); !error.empty()) {
        log("couldn't put the monitors back as they were before the VR layout: " + error);
        return false;
      }
    }
    std::string why;
    const auto after = read_settled_locked([&](const inventory_t &inv) {
      return vr_topology_holds(was, inv, &why);
    }, deadline);
    if (!after || !vr_topology_holds(was, *after, &why)) {
      log("the monitors aren't back as they were before the VR layout: " + (after ? why : std::string {"couldn't read them"}));
      return false;
    }
    log("the monitors are back as they were before the VR layout");
    return true;
  }

  std::optional<inventory_t> manager_t::read_settled_locked(const std::function<bool(const inventory_t &)> &settled,
                                                             std::chrono::steady_clock::time_point deadline) {
    // KScreen can take a while after a write, a monitor turned off above all (its query times out
    // while KWin turns the output off): asked again, a while apart, until the desktop is as wanted
    // or the deadline has passed on the clock, every query and pause counted (a query that times out
    // takes seconds), so the manager's lock goes in time. The last answer read (none: never read).
    std::optional<inventory_t> last;
    const auto tries = std::max<std::int64_t>(1, settle_time / settle_step);
    for (std::int64_t i = 0; i < tries; ++i) {
      if (i) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock_());
        if (left <= std::chrono::milliseconds {0}) break;
        pause_(std::min(settle_step, left));
        if (clock_() >= deadline) break;
      }
      if (auto now = platform_.inventory_until(deadline)) {  // the query stops at the deadline too
        if (settled(*now)) return now;
        last = std::move(now);
      }
    }
    return last;
  }

  bool manager_t::write_vr_locked(std::optional<std::chrono::steady_clock::time_point> deadline) {
    if (!vr_ || !vr_in_force_locked()) return true;
    const writing_t writing {*this};
    // One budget for the write, its check and its rollback (vr_write_budget, or the caller's for all its
    // writes): the check gets settle_time of it at most, the rollback the rest.
    const auto started = clock_();
    const auto budget = deadline.value_or(started + vr_write_budget);
    const auto check_until = std::min(started + settle_time, budget);
    const auto now = platform_.inventory_until(check_until);
    if (!now) {
      last_error_ = "couldn't read the monitors to write the VR layout";
      log(last_error_);
      return false;
    }
    std::string why;
    const auto topology = vr_topology_locked(*now, &why);
    if (!topology) {
      last_error_ = why;
      log("couldn't write the VR layout: " + why);
      return false;
    }
    if (!topology->kept_on.empty()) log(topology->kept_on + " stays on in the VR layout: the desktop needs one display");
    // The whole topology as one write: every output that isn't as it says.
    std::vector<target_t> targets;
    for (const auto &[id, o] : topology->outputs) {
      const auto *m = find(now->monitors, id);
      if (!m) m = find(now->virtual_outputs, id);
      if (!o.on) {
        if (m->on) targets.push_back({id, false, std::nullopt, json::object()});
        continue;
      }
      const vr_point_t at {o.at.x + topology->offset.x, o.at.y + topology->offset.y};
      // the primary Frametop names (#23): KDE's priority 1, if it isn't the primary already
      const bool make_primary = id == topology->primary && !(m->on && m->primary);
      if (m->on && live_place(*m) == at && !make_primary) continue;
      target_t t {id, true, std::nullopt, json {{"x", at.x}, {"y", at.y}}};
      if (make_primary) t.place["priority"] = 1;
      if (!m->on && desk_) {  // (back on, as the desk record has it)
        if (const auto *was = find(*desk_, id)) t.mode = was->mode, t.scale = was->scale;
      }
      targets.push_back(std::move(t));
    }
    if (!targets.empty()) {
      windows_before_locked(targets, *now);
      const auto error = platform_.apply(targets, *now);
      std::string failed = error;
      if (error.empty()) {
        const auto after = read_settled_locked([&](const inventory_t &inv) {
          return vr_topology_holds(*topology, inv);
        }, check_until);
        if (!after) {
          failed = "couldn't read the monitors after the write";
        } else {
          vr_topology_holds(*topology, *after, &failed);
        }
      }
      if (!failed.empty()) {
        last_error_ = failed;
        log("the VR layout didn't take (" + failed + "): the monitors go back as they were before it");
        restore_locked(*now, budget);
        windows_after_locked();
        return false;
      }
      windows_after_locked();
      log("wrote the VR layout (" + std::to_string(targets.size()) + " outputs changed" +
          (vr_->real_monitors ? "" : "; the real monitors keep their places") + ")");
    }
    if (vr_->real_monitors) {
      vr_moved_.insert(topology->vr_moved.begin(), topology->vr_moved.end());
    } else {
      vr_moved_.clear();
    }
    vr_written_ = true;
    return true;
  }

  void manager_t::set_pause(std::function<void(std::chrono::milliseconds)> pause) {
    std::lock_guard lock {mutex_};
    pause_ = std::move(pause);
  }

  void manager_t::set_clock(std::function<std::chrono::steady_clock::time_point()> clock) {
    std::lock_guard lock {mutex_};
    clock_ = std::move(clock);
  }

  std::string manager_t::set_vr_layout(vr_layout_t layout, vr_taken_e *taken) {
    if (!platform_.keeps_desk_layout()) return "Frametop's VR layout is for KDE Plasma (this host keeps no desk layout)";
    std::lock_guard lock {mutex_};
    drain_locked();
    load_locked();
    // The seq counts within one boot of its sender: one from another boot (a reboot, its clock started
    // again) is never stale against this one's.
    if (layout.seq && vr_seq_ && layout.boot == vr_boot_ && *layout.seq <= *vr_seq_) {
      // An older send that landed after a newer one: the newer one stands.
      if (taken) *taken = vr_taken_e::stale;
      return {};
    }
    if (!vr_in_force_locked()) {
      // No session, or its end under way: for the next connect, which records the desk first.
      layout.for_session = false;
      vr_ = std::move(layout);
      vr_received_ = clock_();
      vr_written_ = false;
      if (vr_->seq) vr_seq_ = vr_->seq, vr_boot_ = vr_->boot;
      log("Frametop's VR layout is kept: it's written at the next connect, once the desk layout is recorded");
      if (taken) *taken = vr_taken_e::pending;
      return {};
    }
    layout.for_session = true;
    // Every write this takes, and its rollback, within one budget: the POST's answer gets back in time.
    const auto deadline = clock_() + vr_write_budget;
    auto previous = std::exchange(vr_, std::move(layout));
    // Its places and off list as one checked write (undone if it doesn't take); only then the
    // plan, which agrees with the off list, turns on what it now wants on, and those are placed.
    if (!write_vr_locked(deadline)) {
      const auto why = "the VR layout couldn't be written: " + last_error_;
      // Refused, so it never happens later (a connect, the composition): the one before stands.
      vr_ = std::move(previous);
      vr_written_ = false;
      return why;
    }
    if (holders_ > 0) {
      if (!apply_locked()) log("the plan didn't take after the VR layout: " + last_error_);
      if (!write_vr_locked(deadline)) {
        // A monitor the plan turned on (shown again) isn't where the layout has it: not written, and its
        // seq not taken, so the same send asked again (Frametop's answer to busy) is taken then.
        const auto why = "a monitor the plan turned on isn't placed yet: " + last_error_;
        log(why);
        return std::string {busy} + why;
      }
    }
    if (vr_->seq) vr_seq_ = vr_->seq, vr_boot_ = vr_->boot;
    if (taken) *taken = vr_taken_e::written;
    return {};
  }

  std::optional<vr_layout_t> manager_t::vr_layout_in_force() const {
    // KScreen's query (seconds when it's slow) goes without the manager's lock, so a stream's hold or
    // end, or the state, never waits on a composition's read. A write that ends between the read and
    // the lock makes it read again (twice at most, then under the lock as it is).
    std::optional<inventory_t> now;
    std::unique_lock lock {mutex_};
    for (int tries = 0;; ++tries) {
      if (!vr_ || !vr_in_force_locked()) return std::nullopt;
      if (tries == 2) {
        now = platform_.inventory();
        break;
      }
      const auto writes = writes_done_.load(std::memory_order_acquire);
      lock.unlock();
      now = platform_.inventory();
      lock.lock();
      if (writes == writes_done_.load(std::memory_order_acquire) && writing_.load(std::memory_order_acquire) == 0) break;
    }
    // The same whole topology a write makes, from the desktop as it is now, in KDE's live
    // coordinates: every active real output placed (the layout's, or where it is), the ones off
    // left out, the virtual monitors at theirs (one being made, by its client's name).
    const auto topology = now ? vr_topology_locked(*now) : std::nullopt;
    if (!topology) return std::nullopt;  // nothing to place it by: as composed
    vr_layout_t out;
    out.real_monitors = true;
    out.complete = true;
    out.virtual_off = vr_->virtual_off;  // (put away: left out, never turned on by a composition)
    const auto live = [&](const vr_point_t &p) {
      return vr_point_t {p.x + topology->offset.x, p.y + topology->offset.y};
    };
    for (const auto &[id, o] : topology->outputs) {
      if (find(now->monitors, id)) {
        if (o.on) {
          out.monitors[id] = live(o.at);
        } else {
          out.off.push_back(id);
        }
      } else if (o.on) {
        // Every active virtual output by its connector, named by the layout or not (one whose panel
        // isn't placed keeps its live place), and by its client's name where the layout names it.
        out.virtual_outputs[id] = live(o.at);
        if (const auto client = topology->clients.find(id); client != topology->clients.end()) out.virtual_monitors[client->second] = live(o.at);
      }
    }
    for (const auto &[client, p] : topology->pending) out.virtual_monitors[client] = live(p);
    // The primary Frametop names (#23), else as it is now, unless the topology turns it off (KDE gives it
    // to another then).
    for (const auto &m : now->monitors) {
      if (m.primary && out.monitors.contains(m.id)) out.primary = m.id;
    }
    if (!topology->primary.empty()) out.primary = topology->primary;
    return out;
  }

  void manager_t::windows_before_locked(const std::vector<target_t> &targets, const inventory_t &now) {
    if (!vr_in_force_locked()) return;
    std::set<std::string> going_off;
    for (const auto &t : targets) {
      if (const auto *m = find(now.monitors, t.id); !t.on && m && m->on) going_off.insert(t.id);
    }
    if (going_off.empty() && windows_.empty()) return;
    windows_written_ = true;
    const auto windows = platform_.windows();
    if (!windows) {
      // The ones recorded keep where the last write left them (a move since can't be told); the
      // ones on a monitor going off now aren't recorded, and stay where KWin puts them.
      log("couldn't read the windows before a write" +
          std::string {going_off.empty() ? "" : ": the ones on the monitors it turns off won't come back to them"});
      return;
    }
    const auto before = windows_.size();
    windows_.before_write(*windows, going_off, outputs_on(now));
    if (windows_.size() != before) log(std::to_string(windows_.size()) + " windows to put back on their monitors with the desk layout");
  }

  void manager_t::windows_after_locked() {
    if (!std::exchange(windows_written_, false) || windows_.empty()) return;
    windows_.after_write(platform_.windows());
  }

  void manager_t::windows_check_locked() {
    if (windows_.empty()) return;
    if (const auto windows = platform_.windows()) {
      const auto now = platform_.inventory();
      windows_.before_write(*windows, {}, now ? std::optional {outputs_on(*now)} : std::nullopt);
      windows_.after_write(windows);  // where the next check (a retry) compares from
    } else {
      log("couldn't read the windows as Frametop's session ends: a move by hand since the last write can't be told");
    }
  }

  void manager_t::return_windows(window_return_t record, std::function<std::chrono::steady_clock::time_point()> clock,
                                 std::function<void(std::chrono::milliseconds)> pause) {
    // One line says what became of every window, whatever it was (nothing included).
    const auto said = [this](const std::string &what) {
      log("windows back with the desk layout: " + what);
    };
    const auto listed = [](const std::vector<std::string> &ids) {
      std::string out = std::to_string(ids.size());
      for (std::size_t i = 0; i < ids.size(); ++i) out += (i ? ", " : " (") + ids[i] + (i + 1 == ids.size() ? ")" : "");
      return out;
    };
    if (record.empty()) {
      const auto plan = record.returns({}, {}, std::nullopt);
      if (plan.by_user.empty() && plan.closed.empty()) return said("none were moved off their monitors");
      return said("put back 0; already home 0; left, moved by their user " + listed(plan.by_user) + "; left by KWin's check 0; "
                  "left, their monitor isn't back 0; closed " + listed(plan.closed));
    }
    // KScreen may not answer for a while after the write: the windows go once it has their
    // monitors on (one that isn't there keeps its windows where they are), or once settle_time
    // has passed on the clock, each query counted (one can take the broker's 5 s).
    const auto homes = record.homes();
    const auto settled = [&](const inventory_t &inv) {
      return std::all_of(homes.begin(), homes.end(), [&](const std::string &id) {
        const auto *m = find(inv.monitors, id);
        return !m || m->on;
      });
    };
    const auto deadline = clock() + settle_time;
    std::optional<inventory_t> now;
    for (std::int64_t i = 0; i < settle_time / settle_step && clock() < deadline; ++i) {
      // (the pause never past the deadline either)
      if (i) pause(std::min(settle_step, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock())));
      if (clock() >= deadline) break;
      if (auto read = platform_.inventory_until(deadline)) {  // the query stops at the deadline too
        now = std::move(read);
        if (settled(*now)) break;
      }
    }
    // KScreen not answering all that while: every home is tried, and KWin's script skips a window
    // whose output isn't there.
    std::set<std::string> on = homes;
    if (now) {
      on.clear();
      for (const auto &[id, area] : outputs_on(*now)) on.insert(id);
    }
    if (!now) {
      log("KScreen didn't answer after the desk layout was written: the windows go back all the same");
    }
    const auto windows = platform_.windows();
    if (!windows) {
      const auto ids = record.ids();
      const auto plan = record.returns({}, {}, std::nullopt);
      return said("the windows couldn't be read: left where they are " + listed(ids) + "; left, moved by their user " +
                  listed(plan.by_user) + "; closed " + listed(plan.closed));
    }
    const auto plan = record.returns(*windows, on, now ? std::optional {outputs_on(*now)} : std::nullopt);
    windows_moved_t done;
    if (!plan.moves.empty()) done = platform_.move_windows(plan.moves);
    // A move neither moved nor left by the script wasn't asked (no answer).
    std::vector<std::string> unasked;
    for (const auto &m : plan.moves) {
      const auto &id = m.from.id;
      if (std::find(done.moved.begin(), done.moved.end(), id) == done.moved.end() &&
          std::find(done.skipped.begin(), done.skipped.end(), id) == done.skipped.end()) {
        unasked.push_back(id);
      }
    }
    for (auto *ids : {&done.moved, &done.skipped}) std::sort(ids->begin(), ids->end());
    said("put back " + listed(done.moved) + "; already home " + listed(plan.home) + "; left, moved by their user " + listed(plan.by_user) +
         "; left by KWin's check " + listed(done.skipped) + "; left, their monitor isn't back " + listed(plan.not_back) + "; closed " +
         listed(plan.closed) + (unasked.empty() ? std::string {} : "; not asked " + listed(unasked) + ": " + done.error));
  }

  json manager_t::desk_restore_state() const {
    static constexpr const char *steps[] {"release the virtual monitors", "wait for the host's display cleanup",
                                          "retire their connectors", "write the desk layout"};
    if (!ending_) return {{"pending", false}};
    return {{"pending", true}, {"step", steps[static_cast<int>(ending_->step)]}, {"why", ending_why_},
            {"outputs", ending_->outputs}};
  }

  json manager_t::state() {
    // A write under way holds the lock through its readback (8 s, a POST's writes 16 s): the state last
    // read comes at once then, said to be that, so Frametop's GET (the sizes, a glow, the headset back
    // on) and the worker it runs on don't wait the write out. Too old a one, or none: it waits.
    std::unique_lock lock {mutex_, std::defer_lock};
    while (!lock.try_lock_for(std::chrono::milliseconds {20})) {
      if (writing_.load(std::memory_order_acquire) == 0) continue;
      std::lock_guard kept {snapshot_mutex_};
      const auto age = std::chrono::steady_clock::now() - snapshot_at_;
      if (!snapshot_ || age > snapshot_ttl) continue;
      auto out = *snapshot_;
      out["snapshot"] = true;
      out["snapshot_age_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(age).count();
      return out;
    }
    drain_locked();
    load_locked();
    const auto now = platform_.inventory();
    json monitors = json::array();
    if (now) {
      const auto plan = plan_for(*now);
      for (const auto &m : now->monitors) {
        auto entry = to_json(m);
        // Where it is (KDE's logical units), for Frametop's VR layout without the switch: its
        // virtual monitors keep their place from the primary monitor's.
        if (m.on && m.place.contains("x") && m.place["x"].is_number_integer() && m.place.contains("y") && m.place["y"].is_number_integer()) {
          entry["position"] = {{"x", m.place["x"]}, {"y", m.place["y"]}};
        }
        entry.erase("place");
        const auto wish = plan.find(m.id);
        entry["wish"] = wish == plan.end() ? json(nullptr) : to_json(plan_t {{m.id, wish->second}})[m.id];
        entry["changed"] = set_.contains(m.id);
        // The sizes it didn't go into when asked (this run): a panel of one crops or fits it.
        entry["refused"] = json::array();
        if (const auto sizes = refused_.find(m.id); sizes != refused_.end()) {
          for (const auto &size : sizes->second) entry["refused"].push_back({{"width", size.width}, {"height", size.height}});
        }
        if (const auto *was = find(saved_, m.id)) {
          // Off, its rotation isn't listed: it comes back on as it was saved.
          if (!m.on) entry["sideways"] = was->sideways;
          // Its own scale, to go back to, while it has one Frametop picked.
          if (set_.contains(m.id) && was->scale) entry["own_scale"] = *was->scale;
        }
        monitors.push_back(std::move(entry));
      }
    }
    json virtual_outputs = json::array();
    if (now && platform_.keeps_desk_layout()) {
      for (const auto &m : now->virtual_outputs) {
        auto entry = to_json(m);
        entry.erase("place");
        entry.erase("modes");
        virtual_outputs.push_back(std::move(entry));
      }
    }
    // The desk layout as recorded (KDE, while one is): Frametop places its virtual monitors against
    // it with the switch off, not against where a VR layout left the real monitors.
    json desk = nullptr;
    if (desk_) {
      desk = json::array();
      for (const auto &m : *desk_) {
        json entry {{"id", m.id}, {"on", m.on}, {"primary", m.primary}, {"sideways", m.sideways}};
        if (m.on) {
          entry["position"] = {{"x", m.place.value("x", 0)}, {"y", m.place.value("y", 0)}};
          if (m.mode) entry["mode"] = to_json(*m.mode);
          if (m.scale) entry["scale"] = *m.scale;
        }
        desk.push_back(std::move(entry));
      }
    }
    json out {{"backend", platform_.backend()},
            {"monitors", std::move(monitors)},
            {"desk", std::move(desk)},
            {"virtual_outputs", std::move(virtual_outputs)},
            {"other_outputs", now ? now->other_outputs : 0},
            {"others_off", others_off_},
            {"streams", holders_},
            {"vr_layout", desk_.has_value()},
            {"vr_layout_written", vr_written_ && vr_in_force_locked()},
            {"vr_layout_waiting", vr_.has_value() && !vr_in_force_locked()},
            {"desk_restore", desk_restore_state()},
            {"windows_to_return", windows_.size()},
            {"applies", holders_ > 0 || !set_.empty()},
            {"grace_seconds", std::chrono::duration_cast<std::chrono::seconds>(grace_).count()},
            {"error", now ? last_error_ : std::string {"couldn't read the monitors"}}};
    std::lock_guard kept {snapshot_mutex_};
    snapshot_ = out;
    snapshot_at_ = std::chrono::steady_clock::now();
    return out;
  }
}  // namespace frametop_monitors
