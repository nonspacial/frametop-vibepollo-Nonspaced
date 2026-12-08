#include "../tests_common.h"

#include "src/frametop_client_heard.h"
#include "src/frametop_monitors.h"
#include "src/frametop_monitors_layout.h"
#include "src/frametop_write_boundary.h"
#include "src/display_target_lease.h"

#include <algorithm>
#include <functional>
#include <climits>
#include <tuple>
#include <atomic>
#include <future>
#include <set>
#include <thread>
#include <string>
#include <utility>
#include <vector>

namespace {
  using namespace frametop_monitors;
  using json = nlohmann::json;

  const video_mode_t hi {2560, 1600, 240000};
  const video_mode_t lo {2560, 1600, 60000};

  monitor_t monitor(const std::string &id, bool on, bool primary = false) {
    monitor_t m;
    m.id = id;
    m.name = id + " name";
    m.on = on;
    m.primary = primary;
    m.modes = {hi, lo};
    if (on) m.mode = hi, m.scale = 1.0, m.scales = {1.0, 1.25, 2.0};
    m.place = {{"x", primary ? 0 : 2560}, {"y", 0}};
    return m;
  }

  // A desktop that does what it's told, and can be told no.
  struct fake_platform_t: platform_t {
    inventory_t now;
    bool readable = true;
    std::string refuse;
    unsigned tallest = 0;  // a mode taller than this (0: none is) is taken and not made
    std::string follows;  // moves to x 0 while another monitor is off (an auto place)
    std::optional<video_mode_t> fallback;  // what a monitor goes into instead (none: it stays as it is)
    std::vector<std::vector<target_t>> applied;
    bool desk = false;  // owns the desk layout (as KScreen)

    std::string backend() const override {
      return "fake";
    }

    bool keeps_desk_layout() const override {
      return desk;
    }

    std::string owner;  // whose desktop session this is (the session's UID and role)

    std::string session_owner() const override {
      return owner;
    }

    std::function<void()> while_reading;  // runs inside the next read (the manager's lock held)

    std::function<void()> each_read;  // runs inside every read (KScreen's query taking its time)
    // The read's own deadline, on the manager's clock (none: it has none); and every one asked.
    std::optional<std::chrono::steady_clock::time_point> until;
    std::vector<std::chrono::steady_clock::time_point> untils;

    std::optional<inventory_t> inventory_until(std::chrono::steady_clock::time_point deadline) override {
      until = deadline;
      untils.push_back(deadline);
      auto read = inventory();
      until.reset();
      return read;
    }

    std::optional<inventory_t> inventory() override {
      if (each_read) each_read();
      if (auto run = std::exchange(while_reading, nullptr)) run();
      if (!readable) return std::nullopt;
      if (slow_reads > 0) {  // (KScreen's query timing out while KWin turns an output off)
        --slow_reads;
        return std::nullopt;
      }
      return now;
    }

    monitor_t &get(const std::string &id) {
      const auto named = [&](const monitor_t &m) {
        return m.id == id;
      };
      const auto m = std::find_if(now.monitors.begin(), now.monitors.end(), named);
      return m != now.monitors.end() ? *m : *std::find_if(now.virtual_outputs.begin(), now.virtual_outputs.end(), named);
    }

    std::function<std::string(const std::vector<target_t> &)> refuse_when;  // refuses these ("" takes them)
    bool deaf = false;  // says it took them and changes nothing (a desktop that ignores a write)
    std::set<std::string> ignored;  // says it took these and leaves them as they are
    std::function<void()> side_effect;  // runs as a write applies (the desktop moving something else too)
    bool normalise = false;  // moves the whole desktop to keep its top left at 0,0 (KWin)
    bool kde_primary = false;  // keeps the primary as KScreen does (priority 1; an off primary hands it on)
    bool kde_priorities = false;  // renumbers priorities as libkscreen does (see apply)
    bool kwin = false;  // KWin 6.8 as the PC test met it: refuses negatives silently, renormalises (see apply)
    int slow_reads_after_off = 3;  // with kwin: the reads that time out after an output is turned off
    int slow_reads = 0;

    // KWin's windows, a fake window source: an output turned off moves its windows onto
    // `evacuate_to` (else the first output on), at the same place on it.
    std::vector<window_t> wins;
    bool windows_readable = true;
    std::string evacuate_to;
    std::vector<std::vector<window_move_t>> moved;  // each move_windows call
    std::set<std::string> script_skips;  // the script leaves these (their transients, say)

    std::optional<std::vector<window_t>> windows() override {
      if (!windows_readable) return std::nullopt;
      return wins;
    }

    windows_moved_t move_windows(const std::vector<window_move_t> &moves) override {
      moved.push_back(moves);
      windows_moved_t answer;
      for (const auto &m : moves) {
        bool done = false;
        for (auto &w : wins) {
          // (as the script: only one still where it was read, and not one it leaves)
          if (!script_skips.contains(w.id) && same_place(w, m.from)) w = m.to, done = true;
        }
        (done ? answer.moved : answer.skipped).push_back(m.from.id);
      }
      return answer;
    }

    window_t &window(const std::string &id) {
      return *std::find_if(wins.begin(), wins.end(), [&](const window_t &w) {
        return w.id == id;
      });
    }

    // KWin moving the windows of every output that went off since `before`.
    void evacuate(const inventory_t &before) {
      const auto on_now = [&](const std::string &id) {
        for (const auto *list : {&now.monitors, &now.virtual_outputs}) {
          for (const auto &m : *list) {
            if (m.id == id) return m.on;
          }
        }
        return false;
      };
      std::string to = !evacuate_to.empty() && on_now(evacuate_to) ? evacuate_to : "";
      for (const auto *list : {&now.monitors, &now.virtual_outputs}) {
        for (const auto &m : *list) {
          if (to.empty() && m.on) to = m.id;
        }
      }
      for (const auto *list : {&before.monitors, &before.virtual_outputs}) {
        for (const auto &m : *list) {
          if (!m.on || on_now(m.id)) continue;
          for (auto &w : wins) {
            if (w.output == m.id) w.output = to;
          }
        }
      }
    }

    // Something other than the manager turning an output off (the host's cleanup of a virtual one).
    void turn_off(const std::string &id) {
      const auto before = now;
      get(id).on = false;
      get(id).place = json::object();
      evacuate(before);
    }

    std::string apply(const std::vector<target_t> &targets, const inventory_t &) override {
      const auto before_windows = now;
      struct evacuation_t {
        fake_platform_t &self;
        const inventory_t &before;
        ~evacuation_t() {
          self.evacuate(before);
        }
      } evacuation {*this, before_windows};
      applied.push_back(targets);
      if (!refuse.empty()) return refuse;
      if (refuse_when) {
        if (auto why = refuse_when(targets); !why.empty()) return why;
      }
      if (deaf) return {};
      const auto before_apply = now;
      if (side_effect) std::exchange(side_effect, nullptr)();
      for (const auto &t : targets) {
        if (ignored.contains(t.id)) continue;
        auto &m = get(t.id);
        m.on = t.on;
        const bool made = !t.mode || !tallest || t.mode->height <= tallest;
        m.mode = t.on ? (t.mode && made ? t.mode : !made && fallback ? fallback : m.mode ? m.mode : std::optional<video_mode_t> {hi}) : std::nullopt;
        m.scale = t.on ? (t.scale ? t.scale : m.scale ? m.scale : std::optional<double> {1.0}) : std::nullopt;
        if (t.on && !t.place.empty()) m.place = t.place;
        if (!t.on) m.place = json::object();
        if (!t.on && !follows.empty() && follows != t.id) get(follows).place = {{"x", 0}, {"y", 0}};
        if (kde_primary) {
          // As KScreen: priority 1 makes it the primary; the primary turned off hands it on.
          const bool made = t.on && t.place.contains("priority") && t.place["priority"] == 1;
          const bool lost = !t.on && m.primary;
          if (made) {
            for (auto &o : now.monitors) o.primary = o.id == t.id;
          }
          m.primary = made || (m.primary && t.on);
          if (lost) {
            for (auto &o : now.monitors) {
              if (o.on && o.id != t.id) {
                o.primary = true;
                break;
              }
            }
          }
        }
      }
      if (kde_priorities) {
        // As libkscreen (config.cpp's priority handling): the outputs on are ranked 1..n with no
        // gaps, in the order of their priorities, one this write sets taking its place ahead of
        // one that had that number; outputs off have none; priority 1 is the primary.
        std::vector<std::tuple<int, int, std::string, monitor_t *>> ranked;
        for (auto *list : {&now.monitors, &now.virtual_outputs}) {
          for (auto &m : *list) {
            if (!m.on) {
              if (m.place.is_object()) m.place.erase("priority");
              continue;
            }
            const auto t = std::find_if(targets.begin(), targets.end(), [&](const target_t &x) {
              return x.id == m.id && x.on && x.place.contains("priority");
            });
            const int set = t != targets.end() ? t->place["priority"].get<int>() : 0;
            const int had = m.place.is_object() && m.place.contains("priority") ? m.place["priority"].get<int>() : INT_MAX;
            ranked.emplace_back(set ? set : had, set ? 0 : 1, m.id, &m);
          }
        }
        std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
          return std::tie(std::get<0>(a), std::get<1>(a), std::get<2>(a)) < std::tie(std::get<0>(b), std::get<1>(b), std::get<2>(b));
        });
        int rank = 0;
        for (auto &[key, explicit_, id, m] : ranked) {
          m->place["priority"] = ++rank;
          m->primary = rank == 1;
        }
      }
      if (kwin) {
        // As KWin 6.8 (outputmanagement_v2.cpp's apply): an enabled output at a negative place and
        // the whole configuration is refused, which kscreen-doctor's caller doesn't hear (the PC
        // test: "isn't as the VR layout has it" after an answer of success).
        for (const auto *list : {&now.monitors, &now.virtual_outputs}) {
          for (const auto &m : *list) {
            if (m.on && m.place.contains("x") && (m.place["x"].get<int>() < 0 || m.place["y"].get<int>() < 0)) {
              now = before_apply;
              return {};
            }
          }
        }
        // KScreen's query times out for a while once an output is turned off (the PC test, B).
        if (std::any_of(targets.begin(), targets.end(), [](const target_t &t) {
              return !t.on;
            })) {
          slow_reads = slow_reads_after_off;
        }
      }
      if (normalise || kwin) {
        // As KWin: the whole desktop moved so its top left is at 0,0.
        int x0 = INT_MAX, y0 = INT_MAX;
        for (auto *list : {&now.monitors, &now.virtual_outputs}) {
          for (const auto &m : *list) {
            if (m.on && m.place.contains("x")) x0 = std::min(x0, m.place["x"].get<int>()), y0 = std::min(y0, m.place["y"].get<int>());
          }
        }
        for (auto *list : {&now.monitors, &now.virtual_outputs}) {
          for (auto &m : *list) {
            if (m.on && m.place.contains("x")) m.place["x"] = m.place["x"].get<int>() - x0, m.place["y"] = m.place["y"].get<int>() - y0;
          }
        }
      }
      return {};
    }
  };

  struct fake_store_t: store_t {
    std::optional<json> state;
    bool full = false;  // the disk takes nothing
    bool unreadable = false;  // the file was there and couldn't be read

    loaded_t load() override {
      return {state, unreadable};
    }

    bool save(const json &value) override {
      if (full) return false;
      state = value;
      return true;
    }
  };

  struct timers_t {
    std::vector<std::pair<std::chrono::milliseconds, std::function<void()>>> pending;

    manager_t::schedule_fn fn() {
      return [this](std::chrono::milliseconds after, std::function<void()> run) {
        pending.emplace_back(after, std::move(run));
      };
    }

    void run_all() {
      auto now = std::move(pending);
      pending.clear();
      for (auto &[after, run] : now) run();
    }

    // Those due within `within` from now, as the clock would run them; the rest keep waiting.
    void run_within(std::chrono::milliseconds within) {
      auto now = std::move(pending);
      pending.clear();
      for (auto &[after, run] : now) {
        if (after <= within) {
          run();
        } else {
          pending.emplace_back(after, std::move(run));
        }
      }
    }
  };

  json off(const std::string &id) {
    return {{"monitors", {{id, {{"on", false}}}}}};
  }

  struct FrametopMonitors: ::testing::Test {
    fake_platform_t platform;
    fake_store_t store;
    timers_t timers;

    void SetUp() override {
      platform.now.monitors = {monitor("A", true, true), monitor("B", true)};
    }

    manager_t make() {
      return manager_t(platform, store, timers.fn());
    }
  };
}  // namespace

TEST(FrametopMonitorsModes, SameModeWithinTenMillihertz) {
  EXPECT_TRUE(same_mode({2560, 1600, 239761}, {2560, 1600, 239760})) << "Hyprland's 239.761 listed as 239.76";
  EXPECT_FALSE(same_mode({1920, 1080, 59940}, {1920, 1080, 60000})) << "59.94 and 60 Hz are two modes";
  EXPECT_FALSE(same_mode({1920, 1200, 60000}, {1920, 1080, 60000}));
}

TEST(FrametopMonitorsPlan, ParsesAndRejects) {
  std::string error;
  auto plan = plan_from_json(json::parse(R"({"A":{"on":true,"mode":{"width":2560,"height":1600,"refresh_mhz":60000}},"B":{"on":false,"mode":{"width":1,"height":1,"refresh_mhz":1}}})"), &error);
  ASSERT_TRUE(plan);
  EXPECT_TRUE(plan->at("A").mode);
  EXPECT_FALSE(plan->at("B").mode) << "an off monitor has no mode";
  EXPECT_FALSE(plan_from_json(json::parse(R"({"A":{"on":"yes"}})"), &error));
  EXPECT_FALSE(plan_from_json(json::parse(R"({"A":{"on":true,"mode":{"width":-1,"height":2,"refresh_mhz":3}}})"), &error));
  EXPECT_FALSE(plan_from_json(json::array(), &error));
  EXPECT_EQ(to_json(*plan_from_json(to_json(*plan), &error)), to_json(*plan));
}

TEST(FrametopMonitorsPlan, ValidateNeedsKnownMonitorsModesAndOneOn) {
  inventory_t now {{monitor("A", true, true), monitor("B", true)}, 0};
  EXPECT_EQ(validate({{"A", {false, {}}}}, now), "");
  EXPECT_NE(validate({{"C", {false, {}}}}, now), "");
  EXPECT_NE(validate({{"A", {true, video_mode_t {1920, 1080, 60000}}}}, now), "");
  EXPECT_EQ(validate({{"A", {true, video_mode_t {2560, 1600, 60005}}}}, now), "");
  EXPECT_NE(validate({{"A", {true, video_mode_t {2560, 1600, 59940}}}}, now), "");
  now.monitors[1].modes.clear();  // Windows lists no modes for a monitor while it's off
  EXPECT_EQ(validate({{"B", {true, video_mode_t {3840, 2160, 60000}}}}, now), "");
  EXPECT_NE(validate({{"A", {false, {}}}, {"B", {false, {}}}}, now), "");
  now.other_outputs = 1;  // a virtual display goes with its stream: it doesn't count
  EXPECT_NE(validate({{"A", {false, {}}}, {"B", {false, {}}}}, now), "");
  // B goes back off as it was saved, so A off would leave none.
  EXPECT_NE(validate({{"A", {false, {}}}}, now, {monitor("B", false)}), "");
  EXPECT_EQ(validate({{"A", {false, {}}}}, now, {monitor("B", true)}), "");
}

TEST(FrametopMonitorsPlan, ALiveVirtualOutputKeepsTheDesktopOnlyWhereAllowed) {
  // Frametop #23: every real monitor's panel hidden while a virtual monitor streams. With the
  // VR layout in force (allowed), its live virtual output keeps the desktop on; else it doesn't count.
  inventory_t now {{monitor("A", true, true), monitor("B", true)}, 1};
  now.virtual_outputs = {monitor("Virtual-1", true)};
  const plan_t all_off {{"A", {false, {}}}, {"B", {false, {}}}};
  EXPECT_NE(validate(all_off, now), "");
  EXPECT_EQ(validate(all_off, now, {}, true), "");
  std::string kept;
  EXPECT_EQ(plan_targets(all_off, now, {}, &kept, true).size(), 2u);
  EXPECT_EQ(kept, "") << "nothing kept on";
  now.virtual_outputs[0].on = false;
  EXPECT_NE(validate(all_off, now, {}, true), "") << "none on: one real stays";
  EXPECT_EQ(plan_targets(all_off, now, {}, &kept, true).size(), 1u);
}

TEST(FrametopMonitorsPlan, ParsesAScale) {
  std::string error;
  const auto plan = plan_from_json(json::parse(R"({"A":{"on":true,"scale":1.25},"B":{"on":false,"scale":2}})"), &error);
  ASSERT_TRUE(plan);
  ASSERT_TRUE(plan->at("A").scale);
  EXPECT_DOUBLE_EQ(*plan->at("A").scale, 1.25);
  EXPECT_FALSE(plan->at("B").scale) << "an off monitor has no scale";
  EXPECT_TRUE(plan_from_json(json::parse(R"({"A":{"on":true,"scale":null}})"), &error)) << "null: its own";
  EXPECT_FALSE(plan_from_json(json::parse(R"({"A":{"on":true,"scale":5}})"), &error));
  EXPECT_FALSE(plan_from_json(json::parse(R"({"A":{"on":true,"scale":0}})"), &error));
  EXPECT_FALSE(plan_from_json(json::parse(R"({"A":{"on":true,"scale":"1.25"}})"), &error));
  EXPECT_EQ(to_json(*plan_from_json(to_json(*plan), &error)), to_json(*plan));
}

TEST(FrametopMonitorsPlan, AScaleOnlyWhereItCanBeSet) {
  inventory_t now {{monitor("A", true, true), monitor("B", true)}, 0};
  EXPECT_EQ(validate({{"A", {true, std::nullopt, 1.25}}}, now), "");
  now.monitors[0].scales.clear();  // Windows: no scale to set
  EXPECT_NE(validate({{"A", {true, std::nullopt, 1.25}}}, now), "");
  EXPECT_EQ(validate({{"A", {true, std::nullopt, std::nullopt}}}, now), "");
}

TEST(FrametopMonitorsPlan, KeepsThePrimaryOnWhenEverythingWouldGo) {
  inventory_t now {{monitor("A", true, true), monitor("B", true)}, 0};
  std::string kept;
  const auto targets = plan_targets({{"A", {false, {}}}, {"B", {false, {}}}}, now, {}, &kept);
  ASSERT_EQ(targets.size(), 1u);
  EXPECT_EQ(targets[0].id, "B");
  EXPECT_EQ(kept, "A name");
}

TEST_F(FrametopMonitors, NothingChangesWithoutAStream) {
  auto manager = make();
  EXPECT_EQ(manager.set_plan(off("B")), "");
  EXPECT_TRUE(platform.applied.empty());
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_FALSE(manager.state()["applies"].get<bool>());
}

TEST_F(FrametopMonitors, AppliesWhileHeldAndPutsBackAfterTheGrace) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}}}, {"B", {{"on", false}}}}}}), "");
  auto lease = manager.hold();
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_TRUE(same_mode(*platform.get("A").mode, lo));
  ASSERT_TRUE(store.state);
  EXPECT_EQ((*store.state)["saved"].size(), 2u);

  lease.reset();
  EXPECT_FALSE(platform.get("B").on) << "nothing goes back before the grace";
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, manager_t::default_grace);
  timers.run_all();
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_EQ(platform.get("B").place, (json {{"x", 2560}, {"y", 0}}));
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi));
  EXPECT_TRUE((*store.state)["set"].empty());
}

TEST_F(FrametopMonitors, AMonitorMovedByAnotherGoingOffGoesBackWhereItWas) {
  platform.follows = "B";
  auto manager = make();
  manager.set_plan(off("A"));
  auto lease = manager.hold();
  ASSERT_EQ(platform.get("B").place, (json {{"x", 0}, {"y", 0}})) << "the desktop moved it, not the plan";
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", false}}}, {"B", {{"on", true}, {"scale", 2}}}}}}), "");
  ASSERT_DOUBLE_EQ(*platform.get("B").scale, 2.0);
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");
  EXPECT_EQ(platform.get("A").place, (json {{"x", 0}, {"y", 0}}));
  EXPECT_EQ(platform.get("B").place, (json {{"x", 2560}, {"y", 0}})) << "not over A";
  EXPECT_DOUBLE_EQ(*platform.get("B").scale, 1.0);
}

TEST_F(FrametopMonitors, AStreamBackAfterTheGraceAppliesThePlanAgain) {
  auto manager = make();
  manager.set_plan(off("B"));
  auto lease = manager.hold();
  lease.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, std::chrono::seconds {15});
  timers.run_all();
  ASSERT_TRUE(platform.get("B").on);
  auto again = manager.hold();
  EXPECT_FALSE(platform.get("B").on) << "the plan outlives the grace";
}

TEST_F(FrametopMonitors, AnEmptyPlanDuringTheGracePutsThemBackNow) {
  auto manager = make();
  manager.set_plan(off("B"));
  auto lease = manager.hold();
  lease.reset();
  ASSERT_FALSE(platform.get("B").on);
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");
  EXPECT_TRUE(platform.get("B").on);
  auto again = manager.hold();
  EXPECT_TRUE(platform.get("B").on) << "no plan is left to apply";
}

TEST_F(FrametopMonitors, AStreamWithinTheGraceKeepsThePlan) {
  auto manager = make();
  manager.set_plan(off("B"));
  auto lease = manager.hold();
  lease.reset();
  auto again = manager.hold();
  timers.run_all();  // the first grace, now stale
  EXPECT_FALSE(platform.get("B").on);
  again.reset();
  timers.run_all();
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopMonitors, APlanChangeWhileHeldAppliesAndUndoesDroppedMonitors) {
  auto manager = make();
  manager.set_plan(off("B"));
  auto lease = manager.hold();
  EXPECT_FALSE(platform.get("B").on);
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");
  EXPECT_TRUE(platform.get("B").on) << "a monitor the plan no longer names goes back";
  EXPECT_TRUE((*store.state)["set"].empty());
}

TEST_F(FrametopMonitors, SomeoneElsesChangeIsLeftAlone) {
  auto manager = make();
  manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}}});
  auto lease = manager.hold();
  platform.get("A").mode = video_mode_t {2560, 1600, 120000};  // changed by hand since
  lease.reset();
  timers.run_all();
  EXPECT_EQ(platform.get("A").mode->refresh_mhz, 120000u);
}

TEST_F(FrametopMonitors, ARestartPutsBackWhatACrashLeft) {
  {
    auto manager = make();
    manager.set_plan(off("B"));
    auto lease = manager.hold();
    EXPECT_FALSE(platform.get("B").on);
    // the process dies here: the lease is never released
    new std::shared_ptr<void>(lease);
  }
  auto manager = make();
  EXPECT_TRUE(manager.start());
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_TRUE((*store.state)["set"].empty());
  EXPECT_EQ((*store.state)["plan"].size(), 1u) << "the plan itself stays for the next stream";
}

TEST_F(FrametopMonitors, ARefusedRestoreIsTriedAgain) {
  auto manager = make();
  manager.set_plan(off("B"));
  auto lease = manager.hold();
  lease.reset();
  platform.refuse = "busy";
  timers.run_all();
  EXPECT_FALSE(platform.get("B").on);
  ASSERT_EQ(timers.pending.size(), 1u);
  platform.refuse.clear();
  timers.run_all();
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopMonitors, AFailedChangeLeavesNothingToPutBack) {
  auto manager = make();
  manager.set_plan(off("B"));
  platform.refuse = "no";
  auto lease = manager.hold();
  EXPECT_TRUE((*store.state)["set"].empty());
  EXPECT_EQ(manager.state()["error"], "no");
}

TEST_F(FrametopMonitors, StartWhenItCantReadTriesAgainLater) {
  {
    auto manager = make();
    manager.set_plan(off("B"));
    new std::shared_ptr<void>(manager.hold());
  }
  platform.readable = false;
  auto manager = make();
  EXPECT_FALSE(manager.start());
  platform.readable = true;
  EXPECT_TRUE(manager.start());
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopMonitors, AStreamDuringStartRetriesKeepsThePlan) {
  {
    auto manager = make();
    manager.set_plan(off("B"));
    new std::shared_ptr<void>(manager.hold());
  }
  platform.readable = false;
  auto manager = make();
  EXPECT_FALSE(manager.start());
  platform.readable = true;
  auto lease = manager.hold();  // a stream came before the retry
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_TRUE(manager.start()) << "the retry is done: the stream owns the change now";
  EXPECT_FALSE(platform.get("B").on);
}

TEST_F(FrametopMonitors, StateShowsTheWish) {
  auto manager = make();
  manager.set_plan(off("B"));
  const auto state = manager.state();
  EXPECT_EQ(state["backend"], "fake");
  ASSERT_EQ(state["monitors"].size(), 2u);
  EXPECT_TRUE(state["monitors"][0]["wish"].is_null());
  EXPECT_FALSE(state["monitors"][1]["wish"]["on"].get<bool>());
  EXPECT_FALSE(state["monitors"][1].contains("place"));
}

TEST_F(FrametopMonitors, AMonitorGoingBackOffCountsAgainstTheLastOneOn) {
  platform.now.monitors = {monitor("A", true, true), monitor("B", false)};
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"B", {{"on", true}}}}}}), "");
  auto lease = manager.hold();
  ASSERT_TRUE(platform.get("B").on);
  EXPECT_NE(manager.set_plan(off("A")), "") << "B would go back off with A off";
  EXPECT_TRUE(platform.get("A").on);
}

TEST_F(FrametopMonitors, AStreamBetweenStartRetriesStillGetsItsGrace) {
  {
    auto manager = make();
    manager.set_plan(off("B"));
    new std::shared_ptr<void>(manager.hold());
  }
  platform.readable = false;
  auto manager = make();
  EXPECT_FALSE(manager.start());
  platform.readable = true;
  manager.hold().reset();  // a stream came and went before the retry
  EXPECT_TRUE(manager.start());
  EXPECT_FALSE(platform.get("B").on) << "the retry doesn't cut the grace short";
  timers.run_all();
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopMonitors, ADisplayStreamHoldsOnlyForAMonitorItCanHave) {
  platform.now.monitors = {monitor("A", true, true), monitor("B", true), monitor("C", false)};
  auto manager = make();
  using use = manager_t::display_use_e;
  EXPECT_EQ(manager.display_use("B"), use::hold_after) << "no plan for it";
  ASSERT_EQ(manager.set_plan({{"monitors", {{"B", {{"on", false}}}, {"C", {{"on", true}}}}}}), "");
  EXPECT_EQ(manager.display_use("b"), use::refuse) << "the plan turns it off (ids match in any case)";
  EXPECT_EQ(manager.display_use("C"), use::hold_first) << "the plan turns it on: hold before the lookup";
  EXPECT_EQ(manager.display_use("A"), use::hold_after);
  EXPECT_EQ(manager.display_use("HDMI-9"), use::none) << "not one of its monitors (a window's output): no hold";
  platform.readable = false;
  EXPECT_EQ(manager.display_use("B"), use::hold_after);
}

TEST_F(FrametopMonitors, ADisplayStreamOfTheMonitorKeptOnIsTaken) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(off("B")), "");
  platform.now.monitors.erase(platform.now.monitors.begin());  // A unplugged: B is the last one
  using use = manager_t::display_use_e;
  EXPECT_EQ(manager.display_use("B"), use::hold_after) << "the desktop needs it, so it stays on";
  auto lease = manager.hold();
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopMonitors, ACrashDuringAChangePutsBackWhatItGotTo) {
  const auto journal = [&](const json &pending) {
    store.state = json {{"version", 1}, {"plan", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}},
                        {"saved", {to_json(monitor("A", true, true)), to_json(monitor("B", true))}},
                        {"set", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}}, {"pending", pending}};
  };
  const video_mode_t mid {2560, 1600, 120000};
  // A was at 60 Hz and the change to 120 never happened: A still goes back.
  journal({{"A", {{"on", true}, {"mode", to_json(mid)}}}});
  platform.get("A").mode = lo;
  EXPECT_TRUE(make().start());
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi));
  // The change did happen: A goes back from 120 Hz too.
  journal({{"A", {{"on", true}, {"mode", to_json(mid)}}}});
  platform.get("A").mode = mid;
  EXPECT_TRUE(make().start());
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi));
  // B's first change got made before the crash: it comes back on.
  journal({{"B", {{"on", false}, {"mode", nullptr}}}});
  (*store.state)["set"] = json::object();
  platform.get("B").on = false;
  EXPECT_TRUE(make().start());
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_TRUE((*store.state)["pending"].empty());
  // B (off) was coming on at 60 Hz: it came on, but the crash came before its mode.
  journal({{"B", {{"on", true}, {"mode", to_json(lo)}}}});
  (*store.state)["set"] = json::object();
  (*store.state)["saved"] = json::array({to_json(monitor("B", false))});
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_TRUE(make().start());
  EXPECT_FALSE(platform.get("B").on) << "partly made still goes back";
}

TEST_F(FrametopMonitors, MonitorsGoingBackAndThePlanStillLeaveOneOn) {
  // A run before turned B on (it was off), then the plan became "A off" with C on; C is gone now.
  auto b_off = monitor("B", false);
  store.state = json {{"version", 1}, {"plan", {{"A", {{"on", false}, {"mode", nullptr}}}}},
                      {"saved", {to_json(b_off)}}, {"set", {{"B", {{"on", true}, {"mode", nullptr}}}}}};
  platform.readable = false;
  auto manager = make();
  EXPECT_FALSE(manager.start());
  platform.readable = true;
  auto lease = manager.hold();
  EXPECT_TRUE(platform.get("A").on) << "B goes back off, so A stays on";
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_EQ(manager.state()["error"], "A name stays on: the desktop needs one display");
}

TEST_F(FrametopMonitors, StateSaysWhichMonitorIsSideways) {
  platform.get("B").sideways = true;
  auto manager = make();
  const auto state = manager.state();
  EXPECT_FALSE(state["monitors"][0]["sideways"].get<bool>());
  EXPECT_TRUE(state["monitors"][1]["sideways"].get<bool>());
  ASSERT_EQ(manager.set_plan(off("B")), "");
  auto lease = manager.hold();
  platform.get("B").sideways = false;  // off, its rotation isn't listed
  EXPECT_TRUE(manager.state()["monitors"][1]["sideways"].get<bool>()) << "as it was saved";
}

TEST(FrametopMonitorsLayout, AMonitorBackOnGoesWhereItWas) {
  const layout_t before {{{"A", {0, 0}}, {"C", {-1920, 0}}}, "A"};
  const auto wanted = layout_to_put_back(before, {{"B", true, std::nullopt, {{"x", 2560}, {"y", 0}, {"primary", false}}},
                                                  {"C", false, std::nullopt, json::object()}});
  EXPECT_EQ(wanted.primary, "A");
  ASSERT_EQ(wanted.places.size(), 3u);
  EXPECT_EQ(wanted.places.at("B").x, 2560);
  EXPECT_EQ(wanted.places.at("C").x, -1920) << "an off target's place is left for Windows to drop";
}

TEST(FrametopMonitorsLayout, TheMainDisplayBackOnPutsNoPlacesBack) {
  // A was the main display; with it off, Windows made B the main one at 0,0.
  const layout_t before {{{"B", {0, 0}}}, "B"};
  const auto wanted = layout_to_put_back(before, {{"A", true, std::nullopt, {{"x", 0}, {"y", 0}, {"primary", true}}}});
  EXPECT_EQ(wanted.primary, "A");
  EXPECT_TRUE(wanted.places.empty()) << "B's 0,0 was noted around B: putting it back would cover A";
}

TEST(FrametopMonitorsPlan, OthersOffTurnsOffWhatThePlanDoesntName) {
  inventory_t now;
  now.monitors = {monitor("A", true, true), monitor("B", true), monitor("C", false)};
  const auto plan = with_others_off({{"A", {true, lo}}}, now);
  ASSERT_EQ(plan.size(), 3u);
  EXPECT_TRUE(plan.at("A").on);
  EXPECT_TRUE(same_mode(*plan.at("A").mode, lo));
  EXPECT_FALSE(plan.at("B").on);
  EXPECT_FALSE(plan.at("C").on);
  EXPECT_FALSE(plan.at("B").mode);
}

TEST_F(FrametopMonitors, OthersOffAppliesToEveryMonitorItDoesntName) {
  platform.now.monitors = {monitor("A", true, true), monitor("B", true), monitor("C", true)};
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}}, {"others_off", true}}), "");
  const auto state = manager.state();
  EXPECT_TRUE(state["others_off"].get<bool>());
  EXPECT_FALSE(state["monitors"][2]["wish"]["on"].get<bool>()) << "the wish shows the others going off";
  EXPECT_EQ(manager.display_use("B"), manager_t::display_use_e::refuse) << "its monitor goes off";
  auto lease = manager.hold();
  EXPECT_TRUE(same_mode(*platform.get("A").mode, lo));
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_FALSE(platform.get("C").on);
  lease.reset();
  timers.run_all();
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_TRUE(platform.get("C").on);
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi));
}

TEST_F(FrametopMonitors, OthersOffKeepsOneOnAndOnlyTakesBooleans) {
  auto manager = make();
  EXPECT_NE(manager.set_plan({{"monitors", json::object()}, {"others_off", 1}}), "");
  EXPECT_NE(manager.set_plan({{"monitors", {{"A", {{"on", false}}}}}, {"others_off", true}}), "")
    << "every monitor would go off";
  ASSERT_EQ(manager.set_plan({{"monitors", {{"B", {{"on", true}}}}}, {"others_off", true}}), "");
  auto lease = manager.hold();
  EXPECT_FALSE(platform.get("A").on) << "the main monitor goes off too when another stays on";
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopMonitors, OthersOffSurvivesARestart) {
  {
    auto manager = make();
    ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}}}}}, {"others_off", true}}), "");
  }
  auto manager = make();
  EXPECT_TRUE(manager.start());
  auto lease = manager.hold();
  EXPECT_FALSE(platform.get("B").on);
}

TEST_F(FrametopMonitors, DroppingOthersOffPutsThemBack) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}}}}}, {"others_off", true}}), "");
  auto lease = manager.hold();
  ASSERT_FALSE(platform.get("B").on);
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopMonitors, ItsOwnModeAfterAnotherPutsItsModeBack) {
  auto manager = make();
  const json picked {{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}}, {"others_off", true}};
  ASSERT_EQ(manager.set_plan(picked), "");
  auto lease = manager.hold();
  ASSERT_TRUE(same_mode(*platform.get("A").mode, lo));
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}}}}}, {"others_off", true}}), "");
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi)) << "its own mode: the one it had before";
  EXPECT_FALSE(platform.get("B").on) << "the rest of the plan stays";
  EXPECT_FALSE(manager.state()["monitors"][0]["changed"].get<bool>()) << "nothing of A's left to put back";
}

TEST_F(FrametopMonitors, ItsOwnModeKeepsTheModeOfOneThatWasOff) {
  platform.now.monitors = {monitor("A", true, true), monitor("C", false)};
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"C", {{"on", true}, {"mode", to_json(lo)}}}}}}), "");
  auto lease = manager.hold();
  ASSERT_TRUE(platform.get("C").on);
  ASSERT_EQ(manager.set_plan({{"monitors", {{"C", {{"on", true}}}}}}), "");
  EXPECT_TRUE(platform.get("C").on) << "it stays on: the plan wants it";
  EXPECT_TRUE(same_mode(*platform.get("C").mode, lo)) << "it had no mode before this, so it keeps the one it has";
}

TEST_F(FrametopMonitors, ItsOwnModeLeavesAModeSomeoneElseSet) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}}}), "");
  auto lease = manager.hold();
  platform.get("A").mode = video_mode_t {1920, 1080, 60000};  // the user's own change since
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}}}}}}), "");
  EXPECT_EQ(platform.get("A").mode->width, 1920u);
}

TEST_F(FrametopMonitors, APickedScaleAppliesAndGoesBack) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"scale", 2}}}}}}), "");
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 1.0) << "nothing without a stream";
  auto lease = manager.hold();
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 2.0);
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi)) << "its mode stays";
  EXPECT_EQ(manager.state()["monitors"][0]["wish"]["scale"], 2.0);
  EXPECT_EQ(manager.state()["monitors"][0]["own_scale"], 1.0) << "the one it goes back to";
  lease.reset();
  timers.run_all();
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 1.0) << "back after the grace";
  EXPECT_FALSE(manager.state()["monitors"][0].contains("own_scale")) << "its scale is its own again";
  EXPECT_TRUE((*store.state)["set"].empty());
}

TEST_F(FrametopMonitors, ItsOwnScaleAfterAnotherKeepsThePickedMode) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}, {"scale", 2}}}}}}), "");
  auto lease = manager.hold();
  ASSERT_DOUBLE_EQ(*platform.get("A").scale, 2.0);
  platform.applied.clear();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}}}), "");
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 1.0) << "its own scale: the one it had before";
  EXPECT_TRUE(same_mode(*platform.get("A").mode, lo)) << "the picked mode stays";
  ASSERT_EQ(platform.applied.size(), 1u);
  EXPECT_EQ(platform.applied[0].size(), 1u) << "one change for A, not one back and one planned";
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(lo)}}}}}}), "");
  EXPECT_EQ(platform.applied.size(), 1u) << "the same plan again changes nothing";
}

TEST_F(FrametopMonitors, AScaleSomeoneElseSetIsLeftAlone) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"scale", 2}}}}}}), "");
  auto lease = manager.hold();
  platform.get("A").scale = 1.25;  // the user's own change since
  lease.reset();
  timers.run_all();
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 1.25);
}

TEST(FrametopMonitorsPlan, ASizeIsItsOwnModeAListedOneOrACustomOne) {
  inventory_t now {{monitor("A", true, true)}};
  now.monitors[0].modes = {hi, lo, {1920, 1200, 60000}, {1920, 1200, 120000}};
  const auto size = [](unsigned w, unsigned h) {
    return plan_t {{"A", {true, video_mode_t {w, h, 0}}}};
  };
  EXPECT_FALSE(resolve_sizes(size(2560, 1600), now, {})["A"].mode) << "its own size: its own mode";
  auto was = monitor("A", true, true);
  was.mode = lo;
  EXPECT_FALSE(resolve_sizes(size(2560, 1600), now, {was})["A"].mode) << "its own as saved, though changed since";
  const auto listed = resolve_sizes(size(1920, 1200), now, {was})["A"].mode;
  ASSERT_TRUE(listed);
  EXPECT_EQ(listed->refresh_mhz, 60000u) << "its own refresh, where that size has it";
  EXPECT_EQ(resolve_sizes(size(1920, 1200), now, {})["A"].mode->refresh_mhz, 120000u) << "else the fastest";
  EXPECT_EQ(resolve_sizes(size(2560, 1200), now, {})["A"].mode->refresh_mhz, 0u) << "a size it can't take stays asked";
  EXPECT_NE(validate(resolve_sizes(size(2560, 1200), now, {}), now), "");
  now.monitors[0].any_mode = true;
  const auto custom = resolve_sizes(size(2560, 1200), now, {})["A"].mode;
  ASSERT_TRUE(custom);
  EXPECT_TRUE(same_mode(*custom, {2560, 1200, 60000})) << "one that takes any mode: that size at 60 Hz";
  EXPECT_EQ(validate(resolve_sizes(size(2560, 1200), now, {}), now), "");
}

TEST_F(FrametopMonitors, AStreamSizeSetsTheMonitorAndGoesBack) {
  platform.get("A").any_mode = true;
  auto manager = make();
  const json sized {{"monitors", {{"A", {{"on", true}, {"mode", to_json(video_mode_t {2560, 1200, 0})}, {"scale", 1.25}}}}}};
  ASSERT_EQ(manager.set_plan(sized), "");
  auto lease = manager.hold();
  EXPECT_TRUE(same_mode(*platform.get("A").mode, {2560, 1200, 60000}));
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 1.25);
  EXPECT_EQ(manager.state()["monitors"][0]["wish"]["mode"]["height"], 1200) << "the wish as it was resolved";
  const auto applied = platform.applied.size();
  ASSERT_EQ(manager.set_plan(sized), "");
  EXPECT_EQ(platform.applied.size(), applied) << "the same size again changes nothing";
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(video_mode_t {2560, 1600, 0})}}}}}}), "");
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi)) << "its own size: back to its own mode";
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 1.0);
  EXPECT_FALSE(manager.state()["monitors"][0]["changed"].get<bool>());
}

TEST(FrametopMonitorsPlan, AModeTheMonitorDidntGoIntoIsNotTaken) {
  inventory_t after {{monitor("A", true, true), monitor("B", false)}};
  EXPECT_TRUE(not_taken({{"A", true, video_mode_t {2560, 1600, 59951}}}, after).empty()) << "its size, at the desktop's rate";
  EXPECT_TRUE(not_taken({{"A", true, std::nullopt}, {"B", false, std::nullopt}, {"C", true, lo}}, after).empty());
  const auto missed = not_taken({{"B", true, lo}, {"A", true, video_mode_t {2560, 1800, 60000}}}, after);
  ASSERT_EQ(missed.size(), 1u);
  EXPECT_EQ(missed[0].id, "A");
}

TEST(FrametopMonitorsPlan, ARefusedSizeIsTakenOutOfThePlan) {
  inventory_t now {{monitor("A", true, true), monitor("B", true)}};
  const plan_t plan {{"A", {true, video_mode_t {2560, 1800, 60000}, 1.25}}, {"B", {true, video_mode_t {2560, 1800, 60000}}}};
  std::string said = "before";
  const auto left = without_refused(plan, now, {{"A", {{2560, 1800, 0}, {1920, 1200, 0}}}}, &said);
  EXPECT_FALSE(left.at("A").mode) << "its own mode";
  EXPECT_DOUBLE_EQ(*left.at("A").scale, 1.25) << "the scale stays";
  EXPECT_TRUE(left.at("B").mode) << "another monitor may take that size";
  EXPECT_EQ(said, "A name can't be 2560x1800");
  without_refused(plan, now, {}, &said);
  EXPECT_EQ(said, "");
}

TEST_F(FrametopMonitors, ASizeTheMonitorRefusesIsSaidAndNotAskedAgain) {
  platform.get("A").any_mode = true;
  platform.tallest = 1600;  // Hyprland takes the custom mode, the panel doesn't
  platform.fallback = lo;  // and Hyprland then puts it in another of its modes
  auto manager = make();
  auto lease = manager.hold();
  const json tall {{"monitors", {{"A", {{"on", true}, {"mode", to_json(video_mode_t {2560, 1800, 0})}}}}}};
  ASSERT_EQ(manager.set_plan(tall), "");
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi)) << "put back from the mode it fell back to";
  EXPECT_EQ(manager.state()["error"], "A name can't be 2560x1800");
  EXPECT_EQ(manager.state()["monitors"][0]["refused"], json::array({{{"width", 2560}, {"height", 1800}}}));
  EXPECT_TRUE(manager.state()["monitors"][0]["wish"]["mode"].is_null()) << "its own mode";
  EXPECT_FALSE(manager.state()["monitors"][0]["changed"].get<bool>()) << "as it was: nothing to put back";
  const auto applied = platform.applied.size();
  ASSERT_EQ(manager.set_plan(tall), "");
  auto second = manager.hold();
  EXPECT_EQ(platform.applied.size(), applied) << "the refused size isn't tried again";
  EXPECT_EQ(manager.state()["error"], "A name can't be 2560x1800") << "said while the plan asks for it";
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(video_mode_t {2560, 1200, 0})}}}}}}), "");
  EXPECT_TRUE(same_mode(*platform.get("A").mode, {2560, 1200, 60000}));
  EXPECT_EQ(manager.state()["error"], "") << "a size it takes clears it";
}

TEST_F(FrametopMonitors, ARefusedSizeKeepsThePickedScale) {
  platform.get("A").any_mode = true;
  platform.tallest = 1600;
  platform.fallback = lo;
  auto manager = make();
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}, {"mode", to_json(video_mode_t {2560, 1800, 0})}, {"scale", 2.0}}}}}}), "");
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi));
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 2.0);
  lease.reset();
  timers.run_all();
  EXPECT_DOUBLE_EQ(*platform.get("A").scale, 1.0) << "the grace puts its scale back";
}

TEST_F(FrametopMonitors, AShutdownPutsThemBackNow) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(off("B")), "");
  auto lease = manager.hold();
  ASSERT_FALSE(platform.get("B").on);
  lease.reset();
  manager.shut_down();
  EXPECT_TRUE(platform.get("B").on) << "no grace at shutdown";
  timers.run_all();  // the grace, now stale
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_TRUE((*store.state)["set"].empty());
}

namespace {
  // On KDE Plasma: the desk layout's owner, with the host's side of a session's end faked.
  struct FrametopDeskLayout: FrametopMonitors {
    // Frametop's Remote Monitors the coordinator keeps, by output, and their connectors.
    std::vector<std::string> virtual_monitors;
    std::vector<std::string> connected;
    int releases = 0;  // step 1 calls
    bool release_ok = true;
    std::function<void()> while_releasing;  // runs inside step 1, before the lifecycle gate check
    // The host's display cleanups: each ticket dispatched and not run yet.
    std::uint64_t dispatched = 0;
    std::vector<std::uint64_t> queued;
    std::vector<std::uint64_t> waited;  // the tickets step 2 waited for
    bool cleanups_finish = true;  // whether a wait ends before it gives up
    std::function<void()> host_restore;  // what a cleanup does to the monitors when it runs
    bool keeps_connector = false;  // a cleanup leaves the connectors connected (Linux's last output)
    std::function<void()> while_waiting;  // runs inside step 2
    std::uint64_t recovery = 0;  // the host's start-up recovery ticket
    int retires = 0;  // step 3's by-name retires
    bool retire_ok = true;
    std::map<std::string, std::string> client_outputs;  // a paired client's uuid -> the connector it keeps now
    std::vector<std::string> logs;  // the manager's log lines
    // The desktop's write boundary (host_t::display_write): none, the manager's writes run as they are.
    std::function<bool(const std::function<void()> &)> display_write;

    // The lines that say how a session's windows went back (one per return).
    std::vector<std::string> returns_logged() const {
      std::vector<std::string> out;
      for (const auto &l : logs) {
        if (l.starts_with("windows back with the desk layout:")) out.push_back(l);
      }
      return out;
    }

    void SetUp() override {
      FrametopMonitors::SetUp();
      platform.desk = true;
    }

    manager_t make() {
      manager_t::host_t host;
      host.release_virtual_monitors = [this](const std::function<bool()> &still_wanted) {
        ++releases;
        if (auto run = std::exchange(while_releasing, nullptr)) run();
        manager_t::release_t r;
        if (!still_wanted()) {  // as nvhttp, under the lifecycle gate
          r.current = false;
          return r;
        }
        if (!release_ok) {
          r.released = false;
          return r;
        }
        if (virtual_monitors.empty()) return r;  // as nvhttp: no owners, nothing released or dispatched
        r.outputs = std::exchange(virtual_monitors, {});
        r.cleanup = ++dispatched;
        queued.push_back(r.cleanup);
        return r;
      };
      host.cleanup_done = [this](std::uint64_t ticket) {
        waited.push_back(ticket);
        if (auto run = std::exchange(while_waiting, nullptr)) run();
        if (!cleanups_finish) return false;
        run_cleanup(ticket);
        return true;
      };
      host.recovery_cleanup = [this] {
        return recovery;
      };
      host.retire_outputs = [this](const std::function<bool()> &still_wanted, const std::vector<std::string> &outputs) {
        ++retires;
        if (!still_wanted() || !retire_ok) return false;
        // As Linux: a released connector goes only once another output can be captured, which
        // the desk layout's real monitors are.
        if (!desk_is_back()) return false;
        std::erase_if(connected, [&](const std::string &c) {
          return std::find(outputs.begin(), outputs.end(), c) != outputs.end();
        });
        return true;
      };
      host.client_output = [this](const std::string &uuid) -> std::optional<std::string> {
        const auto it = client_outputs.find(uuid);
        return it == client_outputs.end() ? std::nullopt : std::optional<std::string> {it->second};
      };
      if (display_write) {
        host.display_write = [this](const std::function<void()> &write) {
          return display_write(write);
        };
      }
      host.retired = [this](const std::vector<std::string> &outputs) {
        return std::none_of(outputs.begin(), outputs.end(), [&](const std::string &o) {
          return std::find(connected.begin(), connected.end(), o) != connected.end();
        });
      };
      return manager_t(platform, store, timers.fn(), manager_t::default_grace, [this](const std::string &line) {
        logs.push_back(line);
      }, host);
    }

    // The host's cleanup worker running ticket `t` (and any older one): its restore, then the
    // connectors go (unless Linux keeps one).
    void run_cleanup(std::uint64_t t) {
      const bool any = std::erase_if(queued, [&](std::uint64_t q) {
        return q <= t;
      }) > 0;
      if (!any) return;
      if (host_restore) host_restore();
      if (!keeps_connector) connected.clear();
    }

    void run_all_cleanups() {
      if (!queued.empty()) run_cleanup(queued.back());
    }

    // A virtual monitor Frametop's client keeps.
    void virtual_monitor(const std::string &output) {
      virtual_monitors.push_back(output);
      connected.push_back(output);
    }

    // Where VR put the monitors: the layout a restore must never read back.
    void vr_layout() {
      platform.get("A").place = {{"x", 1200}, {"y", 900}};
      platform.get("B").place = {{"x", -2560}, {"y", 0}};
      platform.get("B").scale = 2.0;
    }

    bool desk_is_back() {
      return platform.get("A").place == json {{"x", 0}, {"y", 0}} && platform.get("B").place == json {{"x", 2560}, {"y", 0}} &&
             *platform.get("B").scale == 1.0;
    }

    bool flag_on_disk() {
      return store.state && (*store.state)["vr_layout"] == true;
    }

    // A previous run that died with the VR layout in force.
    void crashed_in_vr() {
      {
        auto manager = make();
        new std::shared_ptr<void>(manager.hold());
      }
      vr_layout();
    }
  };
}  // namespace

TEST(FrametopDeskLayoutClients, OnlyFrametopsClientsByTheirPairedName) {
  EXPECT_TRUE(is_frametop_client("frametop-pc-screen-1"));
  EXPECT_TRUE(is_frametop_client("frametop-pc-win2"));
  EXPECT_TRUE(is_frametop_client("Frametop-1"));
  EXPECT_FALSE(is_frametop_client("frametop-"));
  EXPECT_FALSE(is_frametop_client("Moonlight on Deck"));
  EXPECT_FALSE(is_frametop_client("my-frametop-1"));
  EXPECT_FALSE(is_frametop_client(""));
}

TEST(FrametopDeskLayoutClients, OnlyThePairedFrametopClientsOwnersAreReleased) {
  const std::vector<std::pair<std::string, std::string>> paired {
    {"u1", "frametop-pc-screen-1"},
    {"u2", "Moonlight on Deck"},
    {"u3", "frametop-pc-win1"},
  };
  EXPECT_TRUE(is_frametop_owner("u1", paired));
  EXPECT_TRUE(is_frametop_owner("u3", paired));
  EXPECT_FALSE(is_frametop_owner("u2", paired)) << "a stock client keeps its monitor for Resume";
  EXPECT_FALSE(is_frametop_owner("u9", paired)) << "unpaired since";
}

// --- The connect: record and flag, or refused with nothing changed ---

TEST_F(FrametopDeskLayout, ConnectRecordsTheDeskLayoutAndSetsTheFlag) {
  auto manager = make();
  auto lease = manager.hold();
  ASSERT_TRUE(lease);
  ASSERT_TRUE(flag_on_disk());
  const auto &desk = (*store.state)["desk_layout"];
  ASSERT_EQ(desk.size(), 2u);
  EXPECT_EQ(desk[1]["id"], "B");
  EXPECT_EQ(desk[1]["place"], (json {{"x", 2560}, {"y", 0}}));
  EXPECT_TRUE(manager.state()["vr_layout"].get<bool>());
  EXPECT_TRUE(platform.applied.empty()) << "recording changes nothing";
  EXPECT_EQ(releases, 0);
}

TEST_F(FrametopDeskLayout, NothingIsRecordedWhileTheFlagIsSet) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  auto second = manager.hold();  // another panel of the same session
  EXPECT_EQ((*store.state)["desk_layout"][1]["place"], (json {{"x", 2560}, {"y", 0}})) << "the VR layout isn't recorded";
  EXPECT_TRUE(platform.applied.empty()) << "a stream of a live session puts nothing back";
}

TEST_F(FrametopDeskLayout, AConnectThatCantReadTheMonitorsIsRefused) {
  platform.readable = false;
  auto manager = make();
  ASSERT_EQ(manager.set_plan(off("B")), "couldn't read the monitors");
  std::string why;
  EXPECT_FALSE(manager.hold(&why)) << "no recovery record: no session";
  EXPECT_FALSE(why.empty());
  EXPECT_EQ(manager.holders(), 0);
  platform.readable = true;
  auto lease = manager.hold(&why);
  ASSERT_TRUE(lease);
  EXPECT_TRUE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, AConnectThatCantSaveItsRecordIsRefused) {
  store.full = true;
  auto manager = make();
  ASSERT_EQ(manager.set_plan(off("B")), "");
  std::string why;
  auto lease = manager.hold(&why);
  EXPECT_FALSE(lease) << "no recovery record on disk: no layout change";
  EXPECT_FALSE(why.empty());
  EXPECT_TRUE(platform.get("B").on) << "the plan didn't apply";
  EXPECT_EQ(manager.holders(), 0);
  store.full = false;
  why.clear();
  lease = manager.hold(&why);
  ASSERT_TRUE(lease) << why;
  EXPECT_TRUE(flag_on_disk());
  EXPECT_FALSE(platform.get("B").on);
}

// --- The previous run: put back before any connect ---

TEST_F(FrametopDeskLayout, TheRecordAndFlagSurviveARestart) {
  crashed_in_vr();
  ASSERT_TRUE(flag_on_disk());
  auto manager = make();
  EXPECT_TRUE(manager.load()) << "something for start() to put back";
  EXPECT_TRUE(manager.start()) << "read back from the store";
  EXPECT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
  auto lease = manager.hold();  // the next connect records again
  EXPECT_TRUE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, NothingSavedMeansNothingToStart) {
  auto manager = make();
  EXPECT_FALSE(manager.load()) << "no recovery off the listeners' startup";
  EXPECT_EQ(manager.launch_refusal(), "");
}

TEST_F(FrametopDeskLayout, AConnectBeforeThePreviousRunIsBackIsRefused) {
  crashed_in_vr();
  platform.readable = false;  // the restart's put-back can't read the desktop yet
  auto manager = make();
  EXPECT_FALSE(manager.start());
  EXPECT_NE(manager.launch_refusal(), "") << "refused before the lifecycle gate";
  std::string why;
  EXPECT_FALSE(manager.hold(&why));
  EXPECT_FALSE(why.empty());
  platform.readable = true;
  EXPECT_TRUE(manager.start());
  EXPECT_TRUE(desk_is_back());
  EXPECT_EQ(manager.launch_refusal(), "");
  auto lease = manager.hold(&why);
  ASSERT_TRUE(lease);
  EXPECT_EQ((*store.state)["desk_layout"][1]["place"], (json {{"x", 2560}, {"y", 0}})) << "recorded at the desk";
}

TEST_F(FrametopDeskLayout, AStreamOrPlanBeforeStartReadsTheStoreFirst) {
  crashed_in_vr();
  {
    auto manager = make();  // no start() yet: the monitor plan route got in first
    ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");
    EXPECT_TRUE(flag_on_disk()) << "the record isn't written over";
    EXPECT_EQ((*store.state)["desk_layout"].size(), 2u);
  }
  auto manager = make();  // nor here: a stream got in first
  EXPECT_FALSE(manager.hold()) << "refused until start() put it back";
  EXPECT_EQ((*store.state)["desk_layout"][1]["place"], (json {{"x", 2560}, {"y", 0}})) << "not recorded over";
}

TEST_F(FrametopDeskLayout, StartWaitsForTheRestartsOwnRecovery) {
  crashed_in_vr();
  queued.push_back(recovery = dispatched = 4);  // the restart queued its saved-topology recovery
  host_restore = [&] {
    platform.get("B").place = {{"x", 4000}, {"y", 0}};
  };
  auto manager = make();
  EXPECT_TRUE(manager.start());
  run_all_cleanups();
  EXPECT_EQ(waited, (std::vector<std::uint64_t> {4}));
  EXPECT_TRUE(desk_is_back()) << "the desk layout went on top";
}

// --- A session's end: one owner, five steps ---

TEST_F(FrametopDeskLayout, ALostStreamRestoresAfterTheGrace) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  lease.reset();  // the Frame vanished: its stream's teardown
  EXPECT_FALSE(desk_is_back()) << "nothing before the grace";
  EXPECT_EQ(releases, 0);
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, std::chrono::seconds {15});
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
  EXPECT_TRUE(virtual_monitors.empty()) << "the virtual monitors go with it";
  EXPECT_TRUE(connected.empty());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, TheEndWaitsForItsOwnCleanupBeforeTheDeskWrite) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  host_restore = [&] {
    platform.get("B").place = {{"x", 4000}, {"y", 0}};  // the cleanup's own saved topology
  };
  lease.reset();
  timers.run_all();
  run_all_cleanups();  // the worker, if it hadn't run yet
  EXPECT_EQ(waited, (std::vector<std::uint64_t> {1})) << "the ticket its release dispatched";
  EXPECT_TRUE(desk_is_back()) << "the desk layout is the last write";
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, ACleanupNotDoneKeepsTheRecordAndRetries) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  cleanups_finish = false;
  lease.reset();
  timers.run_all();
  EXPECT_FALSE(desk_is_back());
  EXPECT_TRUE(flag_on_disk());
  ASSERT_EQ(timers.pending.size(), 1u) << "tried again";
  EXPECT_NE(manager.launch_refusal(), "") << "no connect while the end isn't done";
  cleanups_finish = true;
  timers.run_all();
  EXPECT_EQ(releases, 1) << "the retry carries on from the step it got to";
  EXPECT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
  EXPECT_EQ(manager.launch_refusal(), "");
}

TEST_F(FrametopDeskLayout, TheLastOutputConnectorIsRetiredByNameOnceTheDeskIsBack) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  keeps_connector = true;  // released, cleaned up, and kept as the last output to capture
  lease.reset();
  timers.run_all();
  EXPECT_EQ(releases, 1);
  EXPECT_EQ(retires, 1);
  EXPECT_TRUE(connected.empty()) << "retired by its name from step 1";
  EXPECT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, ARetireThatFailsIsTriedAgainByNameWithNoOwnerLeft) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  keeps_connector = true;
  retire_ok = false;
  lease.reset();
  timers.run_all();
  EXPECT_TRUE(desk_is_back()) << "written first, so a real monitor can take over";
  EXPECT_TRUE(flag_on_disk()) << "not cleared while the connector is there";
  EXPECT_EQ(connected, (std::vector<std::string> {"Virtual-1"}));
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_NE(manager.launch_refusal(), "");
  retire_ok = true;
  timers.run_all();
  EXPECT_EQ(releases, 1) << "its owner is gone: the retry goes by name";
  EXPECT_EQ(retires, 2);
  EXPECT_TRUE(connected.empty());
  EXPECT_FALSE(flag_on_disk());
  EXPECT_EQ(manager.launch_refusal(), "");
}

TEST_F(FrametopDeskLayout, StartWaitsForTheRestartsOwnRecoveryTicketAcrossRetries) {
  crashed_in_vr();
  queued = {4, 5};
  recovery = 4;  // the recovery the restart submitted
  dispatched = 5;  // a newer cleanup since
  platform.readable = false;
  auto manager = make();
  EXPECT_FALSE(manager.start());
  platform.readable = true;
  EXPECT_TRUE(manager.start());
  EXPECT_EQ(waited, (std::vector<std::uint64_t> {4, 4})) << "its own ticket, kept across tries";
}

TEST_F(FrametopDeskLayout, TheLaunchRefusalNeverWaitsForTheManager) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  lease.reset();
  std::future<std::string> refusal;
  bool answered = false;
  platform.while_reading = [&] {
    // A launch asks while the end reads KScreen under the manager's lock.
    refusal = std::async(std::launch::async, [&] {
      return manager.launch_refusal();
    });
    answered = refusal.wait_for(std::chrono::milliseconds {300}) == std::future_status::ready;
  };
  timers.run_all();
  EXPECT_TRUE(answered) << "lock-free";
  EXPECT_NE(refusal.get(), "") << "the end is under way";
}

TEST_F(FrametopDeskLayout, APendingDeskRestoreIsInTheState) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  EXPECT_EQ(manager.state()["desk_restore"]["pending"], false);
  lease.reset();
  platform.refuse = "busy";
  timers.run_all();
  const auto pending = manager.state()["desk_restore"];
  EXPECT_EQ(pending["pending"], true);
  EXPECT_NE(pending.value("why", std::string {}).find("busy"), std::string::npos) << pending.dump();
  platform.refuse.clear();
  timers.run_all();
  EXPECT_EQ(manager.state()["desk_restore"]["pending"], false);
}

TEST_F(FrametopDeskLayout, AReleaseThatFailsKeepsTheRecordAndRetries) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  lease.reset();
  release_ok = false;
  timers.run_all();
  EXPECT_TRUE(flag_on_disk()) << "kept until the virtual monitors are gone and the desk is written";
  EXPECT_FALSE(desk_is_back());
  ASSERT_EQ(timers.pending.size(), 1u);
  release_ok = true;
  timers.run_all();
  EXPECT_EQ(releases, 2);
  EXPECT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, ADeskWriteThatFailsKeepsTheRecordAndRetries) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  lease.reset();
  platform.refuse = "busy";
  timers.run_all();
  EXPECT_FALSE(desk_is_back());
  EXPECT_TRUE(flag_on_disk());
  ASSERT_EQ(timers.pending.size(), 1u);
  platform.refuse.clear();
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, ARestoreWritesTheRecordedLayoutNotAReRead) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  lease.reset();
  timers.run_all();
  ASSERT_FALSE(platform.applied.empty());
  const auto &targets = platform.applied.back();
  ASSERT_EQ(targets.size(), 2u);
  for (const auto &t : targets) {
    EXPECT_TRUE(t.on);
    EXPECT_EQ(t.place, (json {{"x", t.id == "A" ? 0 : 2560}, {"y", 0}})) << t.id << ": as recorded";
    ASSERT_TRUE(t.scale);
    EXPECT_DOUBLE_EQ(*t.scale, 1.0) << t.id;
    ASSERT_TRUE(t.mode);
    EXPECT_TRUE(same_mode(*t.mode, hi));
  }
}

TEST_F(FrametopDeskLayout, ThePlanIsUndoneByTheDeskLayout) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(off("B")), "");
  auto lease = manager.hold();
  ASSERT_FALSE(platform.get("B").on);
  EXPECT_EQ((*store.state)["desk_layout"][1]["on"], true) << "recorded before the plan applied";
  lease.reset();
  timers.run_all();
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_TRUE(desk_is_back());
  EXPECT_TRUE((*store.state)["set"].empty());
}

TEST_F(FrametopDeskLayout, AMonitorTheRecordHasOffGoesBackOff) {
  platform.get("B").on = false;
  platform.get("B").mode.reset();
  auto manager = make();
  auto lease = manager.hold();
  platform.get("B").on = true;  // VR turned it on
  platform.get("B").mode = hi;
  lease.reset();
  timers.run_all();
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_TRUE(platform.get("A").on);
}

// --- Resumes and the grace ---

TEST_F(FrametopDeskLayout, AResumeWithinTheGraceCancelsIt) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  lease.reset();
  auto again = manager.hold();  // the Frame came back within 15 s
  timers.run_all();  // the first grace, now stale
  EXPECT_FALSE(desk_is_back()) << "the VR layout stays";
  EXPECT_EQ(releases, 0);
  EXPECT_TRUE(platform.applied.empty()) << "a resume is no connect: nothing put back first";
  EXPECT_TRUE(flag_on_disk());
  again.reset();
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
}

TEST_F(FrametopDeskLayout, AResumeBeforeTheReleaseOwnsItsMonitor) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  lease.reset();
  std::shared_ptr<void> again;
  while_releasing = [&] {
    again = manager.hold();  // the launch got the lifecycle gate first: the end hasn't released yet
  };
  timers.run_all();
  ASSERT_TRUE(again) << "it carries the session on";
  EXPECT_EQ(virtual_monitors, (std::vector<std::string> {"Virtual-1"})) << "its monitor stays";
  EXPECT_FALSE(desk_is_back());
  EXPECT_TRUE(flag_on_disk());
  again.reset();
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, AConnectOnceTheReleaseRanIsRefusedUntilTheEndIsDone) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  lease.reset();
  std::string refusal, why;
  std::shared_ptr<void> again;
  while_waiting = [&] {
    refusal = manager.launch_refusal();  // non-blocking: the end holds no lock while it waits
    again = manager.hold(&why);
  };
  timers.run_all();
  EXPECT_NE(refusal, "");
  EXPECT_FALSE(again);
  EXPECT_FALSE(why.empty());
  EXPECT_TRUE(desk_is_back()) << "the end went on";
  EXPECT_FALSE(flag_on_disk());
  again = manager.hold();
  EXPECT_TRUE(again) << "a fresh connect";
}

TEST_F(FrametopDeskLayout, AnExpiredGraceReleasesNothingAfterANewerStream) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  lease.reset();  // the grace (1)
  while_releasing = [&] {
    auto again = manager.hold();  // a stream came and went while (1) waited for the gate
    again.reset();  // its own grace (2)
  };
  timers.run_all();  // (1)
  EXPECT_EQ(virtual_monitors, (std::vector<std::string> {"Virtual-1"})) << "(1) is stale";
  EXPECT_FALSE(desk_is_back());
  ASSERT_EQ(timers.pending.size(), 1u);
  timers.run_all();  // (2)
  EXPECT_TRUE(virtual_monitors.empty());
  EXPECT_TRUE(desk_is_back());
}

// --- How the last stream ended ---

TEST_F(FrametopDeskLayout, ACleanDisconnectRestoresAtOnce) {
  auto manager = make();
  auto lease = manager.hold();
  auto other = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  lease.reset();
  manager.let_go();  // one panel's "Disconnect Monitor" while another streams
  EXPECT_FALSE(desk_is_back());
  EXPECT_EQ(releases, 0) << "let_go() only asks the owner";
  other.reset();
  manager.let_go();  // the last one's
  ASSERT_FALSE(timers.pending.empty());
  EXPECT_EQ(timers.pending.back().first, manager_t::relaunch_window) << "no grace: only a relaunch's window";
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
  EXPECT_EQ(releases, 1);
  EXPECT_FALSE(flag_on_disk());
  EXPECT_TRUE((*store.state)["desk_layout"].is_null());
}

TEST_F(FrametopDeskLayout, ACleanEndOfTheLastStreamRestoresAtOnce) {
  auto manager = make();
  auto virtual_stream = manager.hold();
  auto display = manager.hold();  // a real monitor's stream: it never sends "Disconnect Monitor"
  vr_layout();
  manager.stream_ends(manager_t::end_e::clean);
  virtual_stream.reset();
  manager.let_go();
  EXPECT_FALSE(desk_is_back());
  manager.stream_ends(manager_t::end_e::clean);  // the host ended the display's stream too
  display.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, manager_t::relaunch_window);
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
}

TEST_F(FrametopDeskLayout, ALostOrUnexplainedLastStreamWaitsTheGrace) {
  auto manager = make();
  auto first = manager.hold();
  auto second = manager.hold();
  vr_layout();
  manager.stream_ends(manager_t::end_e::clean);
  first.reset();
  manager.stream_ends(manager_t::end_e::lost);  // the Frame vanished
  second.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, manager_t::default_grace);
  timers.pending.clear();
  auto ambiguous = manager.hold();
  manager.stream_ends(manager_t::end_e::ambiguous);  // ENet's own timeout looks like a disconnect
  ambiguous.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, manager_t::default_grace);
  timers.pending.clear();
  auto failed = manager.hold();  // a launch that never streamed ends without a word
  failed.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, manager_t::default_grace);
}

TEST_F(FrametopDeskLayout, AnUnexplainedEndAfterFrametopSaidItsGoingIsAtOnce) {
  // Only the final "Disconnect Monitor" (no other client's stream left) says Frametop is going: the
  // headset off, each panel's stream stopped and let go, their teardowns racing their requests.
  auto manager = make();
  auto lease = manager.hold(nullptr, "frametop-pc-2");
  auto other = manager.hold(nullptr, "frametop-pc-3");
  EXPECT_FALSE(manager.let_go("frametop-pc-2")) << "another client's stream goes on: only this one goes";
  EXPECT_TRUE(manager.let_go("frametop-pc-3")) << "the last client: Frametop is going (pc-2's hold is still going)";
  manager.stream_ends(manager_t::end_e::ambiguous, std::nullopt, lease);
  lease.reset();
  manager.stream_ends(manager_t::end_e::ambiguous, std::nullopt, other);
  other.reset();
  ASSERT_FALSE(timers.pending.empty());
  EXPECT_EQ(timers.pending.back().first, manager_t::relaunch_window);
  manager.stream_ends(manager_t::end_e::lost);  // but a lost one still waits
  timers.pending.clear();
  lease = manager.hold(nullptr, "frametop-pc-2");
  EXPECT_TRUE(manager.let_go("frametop-pc-2"));
  manager.stream_ends(manager_t::end_e::lost, std::nullopt, lease);
  lease.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, manager_t::default_grace);
}

TEST_F(FrametopDeskLayout, OnePanelsDisconnectLeavesTheOtherStreamsLossItsGrace) {
  // Panel A hidden (its "Disconnect Monitor") while B streams; later B's stream is lost to ENet's own
  // timeout. Frametop never said it's going: B's end gets the grace, from B's own last packet.
  std::chrono::steady_clock::time_point clock {std::chrono::hours {1}};
  auto manager = make();
  manager.set_clock([&] {
    return clock;
  });
  auto a = manager.hold(nullptr, "frametop-pc-2");
  auto b = manager.hold(nullptr, "frametop-pc-3");
  vr_layout();
  EXPECT_FALSE(manager.let_go("frametop-pc-2")) << "B goes on: only A goes, its monitor released as any client's";
  manager.stream_ends(manager_t::end_e::ambiguous, clock, a);  // A's teardown
  a.reset();
  EXPECT_TRUE(timers.pending.empty()) << "the session carries on";
  EXPECT_TRUE(manager.session_owns_virtual_monitors());
  EXPECT_TRUE(flag_on_disk()) << "and its desk record";
  clock += std::chrono::seconds {60};
  const auto b_last = clock;  // B's last packet, a minute later
  clock += std::chrono::seconds {10};  // ENet's timeout, the teardown
  manager.stream_ends(manager_t::end_e::ambiguous, b_last, b);
  b.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, std::chrono::seconds {5}) << "15 s from B's own last packet, not at once";
  EXPECT_FALSE(desk_is_back());
}

TEST_F(FrametopDeskLayout, AGoingClientsCleanEndDoesntCutAnotherLaunchsGrace) {
  // A leaves on purpose (its "Disconnect Monitor", then its clean end) while B's launch is still being made;
  // B never streams (its hold goes without an end told). Frametop never said it's going: the grace runs.
  auto manager = make();
  auto a = manager.hold(nullptr, "frametop-pc-2");
  auto b = manager.hold(nullptr, "frametop-pc-3");
  vr_layout();
  EXPECT_FALSE(manager.let_go("frametop-pc-2")) << "B's launch holds: only A goes";
  manager.stream_ends(manager_t::end_e::clean, std::nullopt, a);
  a.reset();
  b.reset();  // B's launch never streamed
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, manager_t::default_grace) << "A's clean end is A's alone, not the session's";
}

TEST_F(FrametopDeskLayout, ARealMonitorsPanelStoppedOnPurposeRestoresAtOnceAndAKilledOneWaits) {
  // A display:ID panel's stream that Frametop stopped on purpose (the headset off) says so: its client's
  // "Disconnect Monitor", which may come during its teardown or after it. A stream killed without a word
  // still waits the 15 s from its client's last packet.
  std::chrono::steady_clock::time_point clock {std::chrono::hours {1}};
  auto manager = make();
  manager.set_clock([&] {
    return clock;
  });
  for (const bool after : {false, true}) {
    timers.pending.clear();
    auto display = manager.hold(nullptr, "frametop-pc-1");
    vr_layout();
    const auto last = clock;
    clock += std::chrono::seconds {2};
    if (!after) EXPECT_TRUE(manager.let_go("frametop-pc-1")) << "its goodbye, during its teardown";
    manager.stream_ends(manager_t::end_e::ambiguous, last, display);
    display.reset();
    if (after) EXPECT_TRUE(manager.let_go("frametop-pc-1")) << "its goodbye, after its teardown";
    ASSERT_FALSE(timers.pending.empty());
    EXPECT_EQ(timers.pending.back().first, manager_t::relaunch_window) << (after ? "after" : "during") << ": at once, but for a relaunch's window";
    timers.run_all();
    EXPECT_TRUE(desk_is_back());
  }
  timers.pending.clear();
  auto killed = manager.hold(nullptr, "frametop-pc-1");
  vr_layout();
  const auto last = clock;
  clock += std::chrono::milliseconds {6500};  // ENet's timeout, then the teardown
  manager.stream_ends(manager_t::end_e::ambiguous, last, killed);
  killed.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, std::chrono::milliseconds {8500}) << "killed: 15 s from its last packet";
  EXPECT_FALSE(desk_is_back());
}

TEST_F(FrametopDeskLayout, OnlyALiveSessionOwnsItsVirtualMonitors) {
  auto manager = make();
  EXPECT_FALSE(manager.session_owns_virtual_monitors()) << "stock handling: the session isn't there";
  auto lease = manager.hold();
  EXPECT_TRUE(manager.session_owns_virtual_monitors());
  lease.reset();
  EXPECT_TRUE(manager.session_owns_virtual_monitors()) << "its grace";
  timers.run_all();
  EXPECT_FALSE(manager.session_owns_virtual_monitors());
}

// --- Monitors that aren't there, and damaged records ---

TEST_F(FrametopDeskLayout, AMonitorGoneOrWithoutItsModeWaitsWhileTheRestGoesBack) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  const auto b = platform.get("B");
  platform.now.monitors.erase(platform.now.monitors.begin() + 1);  // B unplugged
  platform.get("A").modes = {lo};  // A's desk mode is gone for now
  platform.get("A").mode = lo;
  lease.reset();
  timers.run_all();
  ASSERT_EQ(platform.applied.size(), 1u);
  ASSERT_EQ(platform.applied[0].size(), 1u);
  EXPECT_EQ(platform.applied[0][0].id, "A");
  EXPECT_FALSE(platform.applied[0][0].mode) << "not a mode it doesn't have";
  EXPECT_EQ(platform.get("A").place, (json {{"x", 0}, {"y", 0}}));
  EXPECT_TRUE(flag_on_disk());
  EXPECT_EQ((*store.state)["desk_layout"].size(), 2u) << "A waits for its mode, B for itself";
  EXPECT_TRUE(timers.pending.empty()) << "not retried for what isn't there";
  EXPECT_EQ(manager.launch_refusal(), "") << "nor does it stop a connect";

  platform.now.monitors.push_back(b);  // B back, still where VR left it
  platform.get("A").modes = {hi, lo};  // and A's mode
  lease = manager.hold();  // the next connect puts the waiting entries back first
  EXPECT_EQ(platform.get("B").place, (json {{"x", 2560}, {"y", 0}}));
  EXPECT_TRUE(same_mode(*platform.get("A").mode, hi));
  lease.reset();
  timers.run_all();
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, AMonitorGoneForGoodDoesntStopRecording) {
  auto manager = make();
  auto lease = manager.hold();
  platform.now.monitors.erase(platform.now.monitors.begin() + 1);  // B gone for good
  lease.reset();
  timers.run_all();
  ASSERT_TRUE(flag_on_disk());
  platform.get("A").place = {{"x", 100}, {"y", 0}};  // the desk changed since
  lease = manager.hold();
  ASSERT_TRUE(lease);
  platform.get("A").place = {{"x", 1200}, {"y", 900}};
  lease.reset();
  timers.run_all();
  EXPECT_EQ(platform.get("A").place, (json {{"x", 100}, {"y", 0}})) << "A was recorded at this connect";
  EXPECT_TRUE(flag_on_disk()) << "B's entry still waits";
}

TEST_F(FrametopDeskLayout, AWaitingEntryThatCantGoBackRefusesTheConnect) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  const auto b = platform.get("B");
  platform.now.monitors.erase(platform.now.monitors.begin() + 1);
  lease.reset();
  timers.run_all();
  platform.now.monitors.push_back(b);
  platform.refuse = "busy";
  std::string why;
  EXPECT_FALSE(manager.hold(&why));
  EXPECT_FALSE(why.empty());
  platform.refuse.clear();
  virtual_monitor("Virtual-2");
  lease = manager.hold(&why);
  ASSERT_TRUE(lease);
  EXPECT_EQ(platform.get("B").place, (json {{"x", 2560}, {"y", 0}}));
  EXPECT_EQ(virtual_monitors, (std::vector<std::string> {"Virtual-2"})) << "a connect releases nothing";
}

TEST_F(FrametopDeskLayout, AMonitorKeptOnForTheDesktopKeepsItsOffEntry) {
  platform.get("B").on = false;  // B is off at the desk
  platform.get("B").mode.reset();
  auto manager = make();
  auto lease = manager.hold();
  platform.get("B").on = true;  // VR turned it on
  platform.get("B").mode = hi;
  const auto a = platform.get("A");
  platform.now.monitors.erase(platform.now.monitors.begin());  // A unplugged
  lease.reset();
  timers.run_all();
  EXPECT_TRUE(platform.get("B").on) << "the desktop needs one display";
  EXPECT_TRUE(flag_on_disk());
  EXPECT_EQ((*store.state)["desk_layout"].size(), 2u) << "B's off state waits as well as A";
  platform.now.monitors.insert(platform.now.monitors.begin(), a);  // A back
  lease = manager.hold();
  EXPECT_TRUE(platform.get("A").on);
  EXPECT_FALSE(platform.get("B").on) << "B goes back off";
}

TEST_F(FrametopDeskLayout, AFlagWithoutARecordPutsNothingHalfBack) {
  auto bad = json::array({to_json(monitor("A", true, true)), json {{"id", 5}}});
  for (const auto &desk : {json(nullptr), json::array(), bad}) {
    store.state = json {{"version", 1}, {"vr_layout", true}, {"desk_layout", desk}};
    platform.applied.clear();
    auto manager = make();
    EXPECT_TRUE(manager.start());
    EXPECT_TRUE(platform.applied.empty()) << desk.dump();
    EXPECT_FALSE(manager.state()["vr_layout"].get<bool>());
    auto lease = manager.hold();  // the next connect may find the VR layout: nothing recorded
    EXPECT_FALSE(flag_on_disk());
    lease.reset();
    timers.run_all();
    lease = manager.hold();  // the session after records again
    EXPECT_TRUE(flag_on_disk());
    EXPECT_EQ((*store.state)["desk_layout"].size(), 2u);
  }
}

TEST_F(FrametopDeskLayout, AMalformedRecordIsNotPutBack) {
  const auto a = to_json(monitor("A", true, true));
  auto primary_yes = a;
  primary_yes["primary"] = "yes";
  auto sideways_number = to_json(monitor("B", true));
  sideways_number["sideways"] = 3;
  for (const auto &desk : {json::array({a, json {{"id", "B"}}}), json::array({json {{"id", "A"}, {"on", "yes"}}}),
                           json::array({a, json {{"id", "B"}, {"on", true}, {"place", {{"x", "far"}}}}}),
                           json::array({primary_yes}), json::array({a, sideways_number})}) {
    store.state = json {{"version", 1}, {"vr_layout", true}, {"desk_layout", desk}};
    platform.applied.clear();
    auto manager = make();
    bool started = false;
    EXPECT_NO_THROW(started = manager.start()) << desk.dump();
    EXPECT_TRUE(started);
    EXPECT_TRUE(platform.applied.empty()) << desk.dump();
    EXPECT_TRUE(platform.get("B").on);
    auto lease = manager.hold();
    EXPECT_FALSE(flag_on_disk()) << "the unknown-layout path: nothing recorded this session";
  }
}

TEST_F(FrametopDeskLayout, AnUnreadableStoreRecordsNothingAtTheNextConnect) {
  store.unreadable = true;  // it may have held the flag: KDE may show the VR layout now
  auto manager = make();
  EXPECT_TRUE(manager.start());
  auto lease = manager.hold();
  EXPECT_FALSE(store.state && flag_on_disk()) << "the VR layout is never recorded as the desk layout";
  lease.reset();
  timers.run_all();
  store.unreadable = false;
  lease = manager.hold();  // the session after
  EXPECT_TRUE(flag_on_disk());
}

// --- Shutdown ---

TEST_F(FrametopDeskLayout, AShutdownPutsTheDeskLayoutBackAndTheNextStartClearsIt) {
  auto manager = make();
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  vr_layout();
  lease.reset();
  manager.shut_down();
  EXPECT_TRUE(desk_is_back());
  EXPECT_TRUE(flag_on_disk()) << "its virtual monitors weren't confirmed gone: kept for the next start";
  auto next = make();
  EXPECT_TRUE(next.start());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, AShutdownWhoseWriteIsFencedKeepsTheRecord) {
  auto manager = make();
  auto lease = manager.hold();
  vr_layout();
  lease.reset();
  platform.refuse = "the host is shutting down and keeps its displays";
  manager.shut_down();
  EXPECT_TRUE(flag_on_disk()) << "the next process puts it back";
}

TEST_F(FrametopMonitors, NoDeskLayoutWhereThePlatformDoesntKeepOne) {
  auto manager = make();
  auto lease = manager.hold();
  EXPECT_FALSE(store.state && (*store.state)["vr_layout"] == true);
  lease.reset();
  EXPECT_TRUE(timers.pending.empty()) << "nothing to put back, as before";
  EXPECT_EQ(manager.launch_refusal(), "");
}

TEST_F(FrametopMonitors, AnUnreadableStoreLeavesTheDeskAloneWhereNoneIsKept) {
  store.unreadable = true;
  auto manager = make();
  EXPECT_TRUE(manager.start());
  ASSERT_EQ(manager.set_plan(off("B")), "");
  auto lease = manager.hold();
  EXPECT_FALSE(platform.get("B").on) << "the plan applies as before";
}

// --- Frametop's VR layout (#19): written as given while it's in force, never with the desk's restore ---

namespace {
  // Where layout() puts B and the virtual monitor from A (its frame's A at 2560,1271).
  const json B_VR {{"x", 0 - 2560}, {"y", 1595 - 1271}};
  const json V_VR {{"x", 2886 - 2560}, {"y", 0 - 1271}};

  // The user's PC in small: A the primary (its centre panel), B beside it, and one virtual monitor
  // of Frametop's client "frametop-pc-2" (uuid u2) on output Virtual-1.
  struct FrametopVrLayout: FrametopDeskLayout {
    std::chrono::steady_clock::time_point clock {};

    void SetUp() override {
      FrametopDeskLayout::SetUp();
      auto v = monitor("Virtual-1", true);
      v.place = {{"x", 5120}, {"y", 0}};
      platform.now.virtual_outputs = {v};
      platform.now.other_outputs = 1;
      client_outputs["u2"] = "Virtual-1";
    }

    // Frametop's layout with the switch on: B left of A, A raised under the virtual monitor, B
    // off when `b_off`.
    static vr_layout_t layout(bool b_off = false) {
      vr_layout_t l;
      l.real_monitors = true;
      l.monitors["A"] = {2560, 1271};
      if (b_off) {
        l.off = {"B"};
      } else {
        l.monitors["B"] = {0, 1595};
      }
      l.virtual_monitors["frametop-pc-2"] = {2886, 0};
      l.clients["frametop-pc-2"] = "u2";
      return l;
    }

    // What Frametop sends with the switch off (ft_pclayout): only the virtual monitor, placed
    // against where the real monitors are on the PC (A at 0,0: above it, so y goes negative).
    static vr_layout_t virtual_only() {
      vr_layout_t l;
      l.virtual_monitors["frametop-pc-2"] = {326, -1271};
      l.clients["frametop-pc-2"] = "u2";
      return l;
    }

    // "Let Frametop control ... displays": Frametop's plan names its monitors, the others off.
    static json controlled() {
      return {{"monitors", {{"A", {{"on", true}}}, {"B", {{"on", true}}}}}, {"others_off", true}};
    }

    json at(const std::string &id) {
      return platform.get(id).place.is_object() ? json {{"x", platform.get(id).place.value("x", 0)}, {"y", platform.get(id).place.value("y", 0)}} : json {};
    }

    // Where it is from A, the anchor (a write is normalised, so the whole desktop may move).
    json rel(const std::string &id) {
      return {{"x", at(id)["x"].get<int>() - at("A")["x"].get<int>()}, {"y", at(id)["y"].get<int>() - at("A")["y"].get<int>()}};
    }
  };
}  // namespace

TEST(FrametopVrLayoutRoute, TheBodyAndItsRefusals) {
  std::string error;
  auto l = vr_layout_from_json(json::parse(R"({"real_monitors": true, "monitors": {"HDMI-A-1": {"x": 1920, "y": 1271}},
                                               "virtual": {"frametop-pc-2": {"x": 4992, "y": -1499}}, "off": ["DP-2"], "seq": 7})"), &error);
  ASSERT_TRUE(l) << error;
  EXPECT_TRUE(l->real_monitors);
  EXPECT_EQ(l->seq, 7u);
  EXPECT_EQ(l->monitors.at("HDMI-A-1"), (vr_point_t {1920, 1271}));
  EXPECT_EQ(l->virtual_monitors.at("frametop-pc-2"), (vr_point_t {4992, -1499}));
  EXPECT_EQ(l->off, std::vector<std::string> {"DP-2"});
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"virtual": {}})"), &error)->real_monitors) << "absent: false";
  EXPECT_FALSE(l->primary_named) << "absent: none named";
  const auto named = vr_layout_from_json(json::parse(R"({"real_monitors": true, "monitors": {}, "primary": "frametop-pc-2"})"), &error);
  ASSERT_TRUE(named) << error;
  EXPECT_EQ(named->primary_named, "frametop-pc-2") << "Frametop #23: the primary it names";
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"monitors": {}, "primary": 1})"), &error));
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"monitors": {}, "primary": "A B"})"), &error));
  const auto hidden = vr_layout_from_json(json::parse(R"({"real_monitors": true, "monitors": {}, "off": ["A", "B"], "hidden": ["A"]})"), &error);
  ASSERT_TRUE(hidden) << error;
  EXPECT_EQ(hidden->hidden, std::vector<std::string> {"A"}) << "Frametop #23: off because its panel's hidden";
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"monitors": {}, "off": ["A"], "hidden": ["B"]})"), &error)) << "only one it turns off";
  const auto away = vr_layout_from_json(json::parse(R"({"virtual": {"frametop-pc-3": {"x": 0, "y": 0}}, "virtual_off": ["frametop-pc-2"]})"), &error);
  ASSERT_TRUE(away) << error;
  EXPECT_EQ(away->virtual_off, std::vector<std::string> {"frametop-pc-2"}) << "Frametop #23: a virtual monitor put away";
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"virtual": {"v": {"x": 0, "y": 0}}, "virtual_off": ["v"]})"), &error)) << "placed and put away";
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"virtual": {}, "virtual_off": "v"})"), &error));
  for (const auto *bad : {R"([])", R"({})", R"({"monitors": {"A": {"x": 1.5, "y": 0}}})", R"({"monitors": {"A": {"x": 0}}})",
                          R"({"monitors": {"A": {"x": 0, "y": 0}}, "off": ["A"]})", R"({"monitors": {}, "off": "A"})",
                          R"({"monitors": {"A B": {"x": 0, "y": 0}}})", R"({"virtual": {"v": {"x": 99999999, "y": 0}}})",
                          R"({"virtual": {}, "real_monitors": "yes"})", R"({"virtual": {}, "seq": -1})"}) {
    error.clear();
    EXPECT_FALSE(vr_layout_from_json(json::parse(bad), &error)) << bad;
    EXPECT_FALSE(error.empty()) << bad;
  }
}

TEST(FrametopVrLayoutRoute, AuthorisedByTheMonitorsPlansToken) {
  EXPECT_EQ(scope_path("/api/frametop/layout"), "/api/frametop/monitors") << "Frametop's existing token";
  EXPECT_EQ(scope_path("/api/frametop/monitors"), "/api/frametop/monitors");
  EXPECT_EQ(scope_path("/api/clients/display-layout"), "/api/clients/display-layout") << "the generic route is left alone";
  EXPECT_EQ(scope_path("/api/frametop/layout/x"), "/api/frametop/layout/x");
}

TEST(FrametopVrLayoutRoute, TheCompositionTakesItsPlacesAsGiven) {
  using remote_display_topology::node_t;
  std::vector<node_t> nodes(3);
  nodes[0].id = nodes[0].device_id = "A", nodes[0].physical = nodes[0].active = nodes[0].preexisting = true;
  nodes[1].id = nodes[1].device_id = "B", nodes[1].physical = nodes[1].active = nodes[1].preexisting = true, nodes[1].x = 2560;
  nodes[2].id = "uuid-2", nodes[2].label = "frametop-pc-2", nodes[2].active = true, nodes[2].x = 5120;
  EXPECT_EQ(with_vr_layout(nodes, std::nullopt)[2].x, 5120) << "no VR layout: as composed";

  vr_layout_t l;
  l.monitors["A"] = {2560, 1271};
  l.off = {"B"};
  l.virtual_monitors["frametop-pc-2"] = {2886, 0};
  l.real_monitors = true;
  auto out = with_vr_layout(nodes, l);
  ASSERT_EQ(out.size(), 2u) << "B is off in it: left out, so the writer turns it off";
  EXPECT_EQ((std::pair {out[0].x, out[0].y}), (std::pair {2560, 1271}));
  EXPECT_EQ((std::pair {out[1].x, out[1].y}), (std::pair {2886, 0})) << "the client by its name";

  l.real_monitors = false;  // the switch off
  out = with_vr_layout(nodes, l);
  ASSERT_EQ(out.size(), 3u) << "nothing real is turned off";
  EXPECT_EQ((std::pair {out[0].x, out[0].y}), (std::pair {0, 0}));
  EXPECT_EQ(out[1].x, 2560) << "real monitors keep their places";
  EXPECT_EQ(out[2].x, 2886);
}

TEST_F(FrametopVrLayout, WrittenOnlyWhileTheFlagIsSet) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  manager_t::vr_taken_e taken {};
  ASSERT_EQ(manager.set_vr_layout(layout(), &taken), "") << "taken, and kept";
  EXPECT_EQ(taken, manager_t::vr_taken_e::pending);
  EXPECT_TRUE(platform.applied.empty()) << "no flag yet: nothing written";
  EXPECT_TRUE(manager.state()["vr_layout_waiting"].get<bool>());
  auto lease = manager.hold();  // Frametop's connect
  ASSERT_TRUE(lease);
  EXPECT_EQ((*store.state)["desk_layout"][0]["place"], (json {{"x", 0}, {"y", 0}})) << "the desk layout, recorded first";
  EXPECT_EQ(rel("B"), B_VR);
  EXPECT_TRUE(manager.state()["vr_layout_written"].get<bool>());
}

TEST_F(FrametopVrLayout, WrittenAsGivenWithTheSwitchOn) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  platform.applied.clear();
  manager_t::vr_taken_e taken {};
  ASSERT_EQ(manager.set_vr_layout(layout(), &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::written);
  ASSERT_EQ(platform.applied.size(), 1u) << "one write";
  EXPECT_EQ(at("B"), (json {{"x", 0}, {"y", 1595}})) << "normalised: nothing negative, the layout's own frame here";
  EXPECT_EQ(rel("B"), B_VR);
  EXPECT_EQ(rel("Virtual-1"), V_VR);
  for (const auto &t : platform.applied[0]) {
    EXPECT_FALSE(t.mode) << t.id << ": only its place";
    EXPECT_FALSE(t.scale) << t.id;
  }
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  EXPECT_EQ(platform.applied.size(), 1u) << "the same again: nothing to move";
}

TEST_F(FrametopVrLayout, AStreamEndingDuringASlowWriteReturnsAtOnce) {
  // A layout POST holds the manager through its write's readback (KScreen slow after an output goes off:
  // seconds). A stream's teardown, under the stream lifecycle gate, tells its end and lets go of its hold
  // meanwhile: neither waits for the write, or every launch would wait behind it.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold(nullptr, "frametop-pc-1");
  auto other = manager.hold(nullptr, "frametop-pc-2");
  std::promise<void> reading, go;
  auto gate = go.get_future().share();
  bool first = true;
  platform.each_read = [&] {
    if (!std::exchange(first, false)) return;
    reading.set_value();
    gate.wait();  // the readback, in KScreen's hands
  };
  std::thread post([&] {
    (void) manager.set_vr_layout(layout());
  });
  reading.get_future().wait();
  auto teardown = std::async(std::launch::async, [&] {
    manager.stream_ends(manager_t::end_e::lost, std::nullopt, lease);
    lease.reset();
  });
  const bool prompt = teardown.wait_for(std::chrono::seconds {2}) == std::future_status::ready;
  go.set_value();
  post.join();
  teardown.wait();
  EXPECT_TRUE(prompt) << "the teardown waited for the write";
  EXPECT_EQ(manager.holders(), 1) << "its hold let go, taken in once the write was done";
  platform.each_read = nullptr;
  timers.run_all();  // (anything queued meanwhile, in order)
  manager.stream_ends(manager_t::end_e::ambiguous, std::nullopt, other);
  other.reset();
  ASSERT_FALSE(timers.pending.empty());
  EXPECT_EQ(timers.pending.back().first, manager_t::default_grace) << "the last end decides, as before";
}

TEST_F(FrametopVrLayout, TheSwitchIsTheBodysNotThePlans) {
  // The plan was let go ({"monitors": {}}: others_off false) but Frametop says it controls them.
  auto manager = make();
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  EXPECT_EQ(rel("B"), B_VR) << "written as given";
}

TEST_F(FrametopVrLayout, TheVirtualOnlyBodyFrametopSendsWithTheSwitchOff) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");  // others_off: still no reason to move real monitors
  auto lease = manager.hold();
  platform.applied.clear();
  auto body = virtual_only();
  body.monitors["A"] = {999, 999};  // ignored without real_monitors
  body.off = {"B"};
  ASSERT_EQ(manager.set_vr_layout(body), "");
  ASSERT_EQ(platform.applied.size(), 1u) << "one write";
  EXPECT_EQ(rel("Virtual-1"), (json {{"x", 326}, {"y", -1271}})) << "as given, from A";
  EXPECT_EQ(rel("B"), (json {{"x", 2560}, {"y", 0}})) << "the real ones only all moved together (nothing negative)";
  EXPECT_EQ(at("Virtual-1"), (json {{"x", 326}, {"y", 0}}));
  EXPECT_TRUE(platform.get("B").on) << "its off list is ignored too";
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  EXPECT_EQ(composed->monitors.at("A"), (vr_point_t {0, 1271})) << "the real monitors where they are";
  EXPECT_EQ(composed->monitors.at("B"), (vr_point_t {2560, 1271}));
  EXPECT_TRUE(composed->off.empty());
}

TEST_F(FrametopVrLayout, TurningTheSwitchOffPutsTheRealMonitorsItMovedBack) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  ASSERT_EQ(rel("B"), B_VR);
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");  // the switch off: the plan let go
  ASSERT_EQ(manager.set_vr_layout(virtual_only()), "");
  EXPECT_EQ(rel("B"), (json {{"x", 2560}, {"y", 0}})) << "back on its desk place beside A, from the record";
  EXPECT_EQ(rel("Virtual-1"), (json {{"x", 326}, {"y", -1271}}));
  EXPECT_EQ(at("A"), (json {{"x", 0}, {"y", 1271}})) << "normalised: the virtual monitor above at y 0";
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  EXPECT_EQ(composed->monitors.at("B"), (vr_point_t {2560, 1271})) << "the composition puts them on their desk places";
  EXPECT_TRUE(composed->off.empty());
}

TEST_F(FrametopVrLayout, AMonitorWithoutAShownPanelIsOffAndStaysOff) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_EQ(rel("Virtual-1"), V_VR);
  // Another stream ends: the plan's recheck agrees with the layout, so B isn't turned on again.
  auto second = manager.hold();
  const auto writes = platform.applied.size();
  second.reset();
  timers.run_all();
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_EQ(platform.applied.size(), writes) << "nothing to change: no flapping";
  EXPECT_EQ((*store.state)["desk_layout"][1]["on"], true) << "it stays on in the desk layout";
}

TEST_F(FrametopVrLayout, AWriteThatFailsIsRefusedAndNeverHappensLater) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(virtual_only()), "");  // the switch off, written
  platform.refuse = "kscreen-doctor failed";
  EXPECT_NE(manager.set_vr_layout(layout(true)), "") << "refused";
  platform.refuse.clear();
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  EXPECT_TRUE(composed->off.empty()) << "the one before stands: not the refused one's off list";
  EXPECT_EQ(composed->monitors.at("A"), (vr_point_t {0, 1271})) << "where the one before put it";
  EXPECT_TRUE(platform.get("B").on);
  auto second = manager.hold();  // another stream: nothing writes the refused one
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_EQ(at("A"), (json {{"x", 0}, {"y", 1271}}));
}

TEST_F(FrametopVrLayout, OneThatWaitedAndFailsAtTheConnectIsForgotten) {
  auto manager = make();
  auto kept = layout();
  kept.seq = 7;
  manager_t::vr_taken_e taken {};
  ASSERT_EQ(manager.set_vr_layout(kept, &taken), "");
  ASSERT_EQ(taken, manager_t::vr_taken_e::pending);
  platform.refuse = "kscreen-doctor failed";  // KWin refuses the connect's write
  auto lease = manager.hold();
  ASSERT_TRUE(lease) << "the stream goes on: only the layout is refused";
  platform.refuse.clear();
  EXPECT_FALSE(manager.vr_layout_in_force()) << "the next Remote Monitor's composition doesn't write it again";
  EXPECT_EQ(manager.state()["vr_layout_waiting"], false);
  EXPECT_EQ(manager.state()["vr_layout_written"], false);
  auto second = manager.hold();  // another stream: nothing writes the refused one
  EXPECT_NE(rel("B"), B_VR);
  ASSERT_EQ(manager.set_vr_layout(kept, &taken), "") << "Frametop's next send";
  EXPECT_EQ(taken, manager_t::vr_taken_e::written) << "written fresh, not stale against the forgotten one";
  EXPECT_EQ(rel("B"), B_VR);
}

TEST_F(FrametopVrLayout, TheVirtualMonitorsConnectorIsLookedUpAtEachWrite) {
  auto manager = make();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");  // pending: its client's connector then was Virtual-1
  auto other = monitor("Virtual-2", true);
  other.place = {{"x", 7000}, {"y", 0}};
  platform.now.virtual_outputs.push_back(other);
  client_outputs["u2"] = "Virtual-2";  // reconnected on another connector; Virtual-1 is someone else's now
  auto lease = manager.hold();
  EXPECT_EQ(rel("Virtual-2"), V_VR);
  EXPECT_EQ(rel("Virtual-1"), (json {{"x", 5120}, {"y", 0}})) << "another client's monitor isn't moved (from A)";
}

TEST_F(FrametopVrLayout, AnOlderSendThatLandsLateIsIgnored) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  auto newer = layout();
  newer.seq = 20;
  ASSERT_EQ(manager.set_vr_layout(newer), "");
  auto older = layout(true);
  older.seq = 19;
  manager_t::vr_taken_e taken {};
  ASSERT_EQ(manager.set_vr_layout(older, &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::stale);
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_EQ(rel("B"), B_VR);
}

TEST_F(FrametopVrLayout, TheDeskLayoutComesBackOverIt) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  lease.reset();
  timers.run_all();  // the grace: the session ends
  EXPECT_TRUE(desk_is_back());
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_FALSE(manager.vr_layout_in_force());
  // The session's layout is forgotten with it: the next connect records the desk and writes nothing.
  platform.applied.clear();
  auto next = manager.hold();
  EXPECT_TRUE(desk_is_back());
  EXPECT_EQ(manager.state()["vr_layout_waiting"], false);
}

TEST_F(FrametopVrLayout, OneThatComesWhileTheEndRunsWaitsForTheNextConnect) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  virtual_monitor("Virtual-1");
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  lease.reset();
  // Step 1 runs without the manager's lock: a layout sent then (the headset back on) isn't written.
  while_releasing = [&] {
    EXPECT_EQ(manager.set_vr_layout(layout()), "");
    EXPECT_FALSE(manager.vr_layout_in_force());
  };
  const auto before = platform.applied.size();
  timers.run_all();
  ASSERT_TRUE(desk_is_back());
  ASSERT_GT(platform.applied.size(), before);
  for (std::size_t i = before; i < platform.applied.size(); ++i) {
    for (const auto &t : platform.applied[i]) EXPECT_NE(t.place, B_VR) << "no VR write in the end";
  }
  EXPECT_TRUE(manager.state()["vr_layout_waiting"].get<bool>());
  auto next = manager.hold();
  EXPECT_EQ(rel("B"), B_VR) << "written at the next connect, after its record";
  EXPECT_EQ((*store.state)["desk_layout"][0]["place"], (json {{"x", 0}, {"y", 0}}));
}

TEST_F(FrametopVrLayout, OneLeftFromAnEndExpiresBeforeAnotherSessionsConnect) {
  auto manager = make();
  manager.set_clock([this] {
    return clock;
  });
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  lease.reset();
  while_releasing = [&] {
    EXPECT_EQ(manager.set_vr_layout(layout()), "");  // a late send of the session ending
  };
  timers.run_all();
  ASSERT_TRUE(desk_is_back());
  clock += manager_t::pending_ttl + std::chrono::seconds {1};  // the next session, much later
  auto next = manager.hold();
  EXPECT_TRUE(desk_is_back()) << "the old session's layout isn't written";
  EXPECT_EQ(manager.state()["vr_layout_waiting"], false);
}

TEST_F(FrametopVrLayout, AWriteAndTheEndNeverInterleave) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  lease.reset();  // the grace waits in timers
  std::future<void> end;
  bool end_waited = false;
  // Inside the layout's write (the manager's lock held), the session's end starts on another thread.
  platform.while_reading = [&] {
    end = std::async(std::launch::async, [&] {
      timers.run_all();
    });
    end_waited = end.wait_for(std::chrono::milliseconds {100}) == std::future_status::timeout;
  };
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  end.get();
  EXPECT_TRUE(end_waited) << "the end waits for the write";
  EXPECT_TRUE(desk_is_back()) << "and the desk layout is written after it, over it";
  const auto &last = platform.applied.back();
  EXPECT_TRUE(std::any_of(last.begin(), last.end(), [](const target_t &t) {
    return t.id == "A" && t.place == json {{"x", 0}, {"y", 0}};
  })) << "the desk write is the last";
}

TEST_F(FrametopMonitors, NoVrLayoutWhereThePlatformDoesntKeepADeskLayout) {
  auto manager = make();
  vr_layout_t l;
  l.monitors["A"] = {10, 10};
  EXPECT_NE(manager.set_vr_layout(l), "") << "Hyprland and Windows: refused";
  auto lease = manager.hold();
  EXPECT_TRUE(platform.applied.empty());
}

// --- A VR layout's write: refusals, the switch, the composition ---

TEST_F(FrametopVrLayout, AnOffListTheDesktopRefusesIsRefusedWithItsPlaces) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(virtual_only()), "");
  // The places already match, but turning B off fails: nothing of it is taken.
  auto l = layout(true);
  l.monitors["A"] = {0, 0};
  platform.refuse_when = [](const std::vector<target_t> &targets) {
    return std::any_of(targets.begin(), targets.end(), [](const target_t &t) {
      return t.id == "B" && !t.on;
    }) ? std::string {"B can't go off"} : std::string {};
  };
  manager_t::vr_taken_e taken = manager_t::vr_taken_e::stale;
  EXPECT_NE(manager.set_vr_layout(l, &taken), "") << "refused, not written";
  EXPECT_TRUE(platform.get("B").on);
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  EXPECT_TRUE(composed->off.empty()) << "the one before stands";
  platform.refuse_when = nullptr;
  auto second = manager.hold();  // nothing later turns B off for the refused one
  EXPECT_TRUE(platform.get("B").on);
}

TEST_F(FrametopVrLayout, AWriteTheDesktopIgnoresIsRefused) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  platform.deaf = true;
  EXPECT_NE(manager.set_vr_layout(layout()), "") << "checked after: it didn't take";
  EXPECT_FALSE(manager.state()["vr_layout_written"].get<bool>());
}

TEST_F(FrametopVrLayout, AWriteTheDesktopShiftsWholeStillTook) {
  // KWin keeping its top left at 0,0: everything moved down by the same 1271.
  auto manager = make();
  auto lease = manager.hold();
  platform.refuse_when = [this](const std::vector<target_t> &targets) {
    for (const auto &t : targets) {
      if (t.on && t.place.contains("y") && t.place["y"].get<int>() < 0) {
        for (auto *list : {&platform.now.monitors, &platform.now.virtual_outputs}) {
          for (auto &m : *list) {
            if (m.place.contains("y")) m.place["y"] = m.place["y"].get<int>() + 1271;
          }
        }
        auto &v = platform.get(t.id);
        v.place = {{"x", t.place["x"]}, {"y", t.place["y"].get<int>() + 1271}};
        platform.deaf = true;  // (this call: already done here)
      }
    }
    return std::string {};
  };
  EXPECT_EQ(manager.set_vr_layout(virtual_only()), "");
  platform.deaf = false;
  EXPECT_EQ(at("Virtual-1"), (json {{"x", 326}, {"y", 0}}));
  EXPECT_EQ(at("A"), (json {{"x", 0}, {"y", 1271}})) << "the real monitors stay where they are beside each other";
}

TEST_F(FrametopVrLayout, TheGetGivesTheDeskGeometryNotTheVrPlaces) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  ASSERT_EQ(rel("B"), B_VR);
  const auto desk = manager.state()["desk"];
  ASSERT_TRUE(desk.is_array());
  ASSERT_EQ(desk.size(), 2u);
  EXPECT_EQ(desk[1]["id"], "B");
  EXPECT_EQ(desk[1]["position"], (json {{"x", 2560}, {"y", 0}})) << "where the desk layout has it";
  EXPECT_EQ(desk[1]["mode"]["width"], 2560);
  EXPECT_DOUBLE_EQ(desk[1]["scale"].get<double>(), 1.0);
  lease.reset();
  timers.run_all();
  EXPECT_TRUE(manager.state()["desk"].is_null()) << "none once it's back";
}

TEST_F(FrametopVrLayout, AfterTheSwitchTheCompositionTakesTheRealMonitorsWhereTheyAreNow) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  ASSERT_EQ(manager.set_vr_layout(virtual_only()), "");  // the switch off: back on their desk places
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  EXPECT_EQ(composed->monitors.at("B"), (vr_point_t {2560, 1271}));
  // A composition from a baseline cached at activation (the VR places) puts them where they are now.
  using remote_display_topology::node_t;
  std::vector<node_t> nodes(3);
  nodes[0].id = nodes[0].device_id = "A", nodes[0].physical = nodes[0].active = nodes[0].preexisting = true;
  nodes[0].x = 2560, nodes[0].y = 1271;
  nodes[1].id = nodes[1].device_id = "B", nodes[1].physical = nodes[1].active = nodes[1].preexisting = true, nodes[1].y = 1595;
  nodes[2].id = "C", nodes[2].device_id = "C", nodes[2].physical = nodes[2].active = nodes[2].preexisting = true;
  const auto out = with_vr_layout(nodes, composed);
  ASSERT_EQ(out.size(), 2u) << "C isn't on now: not turned on";
  EXPECT_EQ((std::pair {out[0].x, out[0].y}), (std::pair {0, 1271}));
  EXPECT_EQ((std::pair {out[1].x, out[1].y}), (std::pair {2560, 1271}));
}

TEST(FrametopWriteBoundary, APostDuringAnActivationIsAppliedAfterItNotLost) {
  display_target::registry_t leases;
  std::promise<void> holding, done;
  std::thread activation([&] {
    auto lease = leases.begin_mutation();  // the composition's write
    holding.set_value();
    done.get_future().wait_for(std::chrono::milliseconds {150});
  });
  holding.get_future().wait();
  bool written = false;
  const auto started = std::chrono::steady_clock::now();
  const bool ran = run_queued([&] {
    return leases.begin_mutation();
  }, [&] {
    written = true;
  }, std::chrono::seconds {5}, std::chrono::milliseconds {10});
  activation.join();
  EXPECT_TRUE(ran);
  EXPECT_TRUE(written) << "queued behind the activation";
  EXPECT_GE(std::chrono::steady_clock::now() - started, std::chrono::milliseconds {100}) << "after it, not alongside";
}

TEST(FrametopWriteBoundary, StillBusyAfterTheWaitRunsNothing) {
  display_target::registry_t leases;
  std::promise<void> holding, release;
  std::thread activation([&] {
    auto lease = leases.begin_mutation();
    holding.set_value();
    release.get_future().wait();
  });
  holding.get_future().wait();
  bool written = false;
  EXPECT_FALSE(run_queued([&] {
    return leases.begin_mutation();
  }, [&] {
    written = true;
  }, std::chrono::milliseconds {60}, std::chrono::milliseconds {10}));
  EXPECT_FALSE(written);
  release.set_value();
  activation.join();
}

// --- One coordinate frame ---

TEST_F(FrametopVrLayout, ASecondCompositionAfterANegativeYWriteKeepsOneFrame) {
  platform.normalise = true;  // KWin keeps the desktop's top left at 0,0
  auto manager = make();
  auto lease = manager.hold();
  auto body = virtual_only();  // the virtual monitor above A (y -1271 in the desk frame)
  body.anchor.emplace("A", vr_point_t {0, 0});
  body.seq = 1;
  ASSERT_EQ(manager.set_vr_layout(body), "");
  ASSERT_EQ(at("A"), (json {{"x", 0}, {"y", 1271}})) << "KWin moved the whole desktop down";
  ASSERT_EQ(at("Virtual-1"), (json {{"x", 326}, {"y", 0}}));
  // The composition (a virtual monitor's release, say) in live coordinates, from a baseline cached
  // before: the virtual monitor still stands on A, no gap.
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  using remote_display_topology::node_t;
  std::vector<node_t> nodes(2);
  nodes[0].id = nodes[0].device_id = "A", nodes[0].physical = nodes[0].active = nodes[0].preexisting = true;
  nodes[1].id = "u2", nodes[1].label = "frametop-pc-2", nodes[1].active = true;
  const auto out = with_vr_layout(nodes, composed);
  ASSERT_EQ(out.size(), 3u) << "A, the virtual monitor, and B (the whole desktop: not in this baseline)";
  EXPECT_EQ((std::pair {out[0].x, out[0].y}), (std::pair {0, 1271}));
  EXPECT_EQ((std::pair {out[1].x, out[1].y}), (std::pair {326, 0})) << "touching A, in the same frame";
  EXPECT_EQ((std::pair {out[2].x, out[2].y}), (std::pair {2560, 1271}));
  // The same layout again: nothing to move (no write chasing KWin's shift).
  body.seq = 2;
  const auto writes = platform.applied.size();
  ASSERT_EQ(manager.set_vr_layout(body), "");
  EXPECT_EQ(platform.applied.size(), writes);
}

TEST_F(FrametopVrLayout, AnIgnoredMoveOfOneVirtualMonitorIsRefused) {
  // Only the virtual monitor moves; the desktop says it took it and leaves it. A stationary anchor
  // shows it didn't.
  auto manager = make();
  auto lease = manager.hold();
  platform.ignored = {"Virtual-1"};
  EXPECT_NE(manager.set_vr_layout(virtual_only()), "");
  EXPECT_FALSE(manager.state()["vr_layout_written"].get<bool>());
}

TEST_F(FrametopVrLayout, AFailedReadbackPutsThePreviousTopologyBack) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  platform.ignored = {"Virtual-1"};  // B moves, the virtual monitor doesn't
  EXPECT_NE(manager.set_vr_layout(layout()), "");
  EXPECT_EQ(at("B"), (json {{"x", 2560}, {"y", 0}})) << "B goes back where it was before the write";
  EXPECT_EQ(at("A"), (json {{"x", 0}, {"y", 0}}));
}

// --- One whole topology ---

TEST(FrametopVrTopology, TheWholeDesktopInOneFrame) {
  // Switch on: the named go where it says, the unnamed active ones stay where they are live.
  inventory_t live;
  auto a = monitor("A", true, true);
  auto b = monitor("B", true);
  auto c = monitor("C", true);
  c.place = {{"x", 5120}, {"y", 0}};
  live.monitors = {a, b, c};
  vr_layout_t l;
  l.real_monitors = true;
  l.monitors = {{"A", {2560, 1271}}, {"B", {0, 1595}}};
  l.anchor.emplace("A", vr_point_t {2560, 1271});
  const std::set<std::string> moved;
  const auto t = vr_topology({live, nullptr, l, moved, {}});
  ASSERT_TRUE(t);
  EXPECT_EQ(t->anchor, "A");
  EXPECT_EQ(t->offset, (vr_point_t {0, -1271})) << "normalised: B's live x -2560 and A's y 0 the top left";
  EXPECT_EQ(t->outputs.at("B"), (vr_output_t {true, {0, 1595}}));
  EXPECT_EQ(t->outputs.at("C"), (vr_output_t {true, {5120 + 2560, 1271}})) << "C, unnamed, where it is live, in the frame";
}

TEST_F(FrametopVrLayout, AFailedWriteRollsTheWholeDesktopBack) {
  // The write moves only the virtual monitor; the desktop moves B too (not in the write) and
  // leaves the virtual monitor: the readback fails, and B comes back as well.
  auto manager = make();
  auto lease = manager.hold();
  platform.ignored = {"Virtual-1"};
  platform.side_effect = [this] {
    platform.get("B").place = {{"x", 9000}, {"y", 0}};
  };
  EXPECT_NE(manager.set_vr_layout(virtual_only()), "");
  EXPECT_EQ(at("B"), (json {{"x", 2560}, {"y", 0}})) << "an output not in the write, back as before it";
  EXPECT_EQ(at("Virtual-1"), (json {{"x", 5120}, {"y", 0}}));
}

TEST_F(FrametopVrLayout, AnUnplacedRealMonitorThroughAKdeShiftStaysWhereItIsLive) {
  // C, active, has no panel: the layout doesn't name it. KWin shifts the desktop after a
  // negative-y write; the composition puts C where it is live, not where a baseline had it.
  auto c = monitor("C", true);
  c.place = {{"x", 5120}, {"y", 0}};
  platform.now.monitors.push_back(c);
  platform.normalise = true;
  auto manager = make();  // (no plan: one with others_off would turn C off)
  auto lease = manager.hold();
  auto l = layout();
  l.anchor.emplace("A", vr_point_t {2560, 1271});
  ASSERT_EQ(manager.set_vr_layout(l), "");
  const auto c_live = at("C");
  ASSERT_TRUE(platform.get("C").on);
  ASSERT_NE(c_live, (json {{"x", 5120}, {"y", 0}})) << "KWin moved the whole desktop";
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  using remote_display_topology::node_t;
  std::vector<node_t> nodes(1);
  nodes[0].id = nodes[0].device_id = "C", nodes[0].physical = nodes[0].active = nodes[0].preexisting = true;
  nodes[0].x = 5120, nodes[0].y = 0;  // the baseline cached at activation
  const auto out = with_vr_layout(nodes, composed);
  ASSERT_GE(out.size(), 1u);
  EXPECT_EQ(out[0].device_id, "C");
  EXPECT_EQ((json {{"x", out[0].x}, {"y", out[0].y}}), c_live);
}

TEST_F(FrametopVrLayout, SwitchOnWithOnlyVirtualPanelsIsWritten) {
  // No real monitor has a panel: Frametop names none (all off) and sends no anchor. The desktop
  // keeps A on; the virtual monitor goes beside it, and the readback counts A as kept.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  vr_layout_t l;
  l.real_monitors = true;
  l.off = {"A", "B"};
  l.virtual_monitors["frametop-pc-2"] = {0, 0};
  l.clients["frametop-pc-2"] = "u2";
  manager_t::vr_taken_e taken = manager_t::vr_taken_e::stale;
  ASSERT_EQ(manager.set_vr_layout(l, &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::written);
  EXPECT_TRUE(platform.get("A").on) << "the desktop's last";
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_EQ(at("Virtual-1"), (json {{"x", 2560}, {"y", 0}})) << "beside A, its top right";
}

TEST_F(FrametopVrLayout, AMonitorMovedByHandInKdeIsKeptWithTheSwitchOff) {
  auto manager = make();
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(virtual_only()), "");
  platform.get("B").place = {{"x", 2560}, {"y", 300}};  // the user, in KDE's settings
  auto again = virtual_only();
  again.virtual_monitors["frametop-pc-2"] = {0, -1271};
  ASSERT_EQ(manager.set_vr_layout(again), "");
  EXPECT_EQ(at("B"), (json {{"x", 2560}, {"y", 300}})) << "not undone: no VR write moved it";
}

// --- The baseline, the off list and the primary ---

TEST_F(FrametopVrLayout, AReleaseAfterTheSwitchKeepsARealMonitorItsBaselineMissed) {
  // B off in VR while a second virtual monitor connects (its baseline is taken then); the switch
  // goes off and B comes back; that virtual monitor disconnects: the release's composition, from
  // the baseline without B, still has B where it is, so B isn't turned off again.
  auto v2 = monitor("Virtual-2", true);
  v2.place = {{"x", 7000}, {"y", 0}};
  platform.now.virtual_outputs.push_back(v2);
  client_outputs["u3"] = "Virtual-2";
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");  // B off in VR
  ASSERT_FALSE(platform.get("B").on);
  using remote_display_topology::node_t;
  std::vector<node_t> baseline(2);  // taken while B was off
  baseline[0].id = baseline[0].device_id = "A", baseline[0].physical = baseline[0].active = baseline[0].preexisting = true;
  baseline[1].id = "u2", baseline[1].label = "frametop-pc-2", baseline[1].active = true;
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");  // the switch off: the plan let go
  ASSERT_EQ(manager.set_vr_layout(virtual_only()), "");
  ASSERT_TRUE(platform.get("B").on) << "B is back";
  const auto out = with_vr_layout(baseline, manager.vr_layout_in_force(), [this](const node_t &n) -> std::optional<std::string> {
    const auto it = client_outputs.find(n.id);
    return it == client_outputs.end() ? std::nullopt : std::optional<std::string> {it->second};
  });
  const auto b = std::find_if(out.begin(), out.end(), [](const node_t &n) {
    return n.physical && n.device_id == "B";
  });
  ASSERT_NE(b, out.end()) << "B is in the composition, so the writer leaves it on";
  EXPECT_EQ((std::pair {b->x, b->y}), (std::pair {2560, 1271})) << "(the whole desktop down 1271: the virtual monitor above A)";
  const auto a = std::find_if(out.begin(), out.end(), [](const node_t &n) {
    return n.physical && n.device_id == "A";
  });
  ASSERT_NE(a, out.end());
  EXPECT_TRUE(a->primary) << "the primary stays the primary";
}

TEST_F(FrametopVrLayout, AVirtualMonitorTheLayoutDoesntNameKeepsItsLivePlace) {
  // Virtual-2 (client u3) is still owned, its panel not placed: the layout doesn't name it. A
  // composition (another virtual monitor made or released) leaves it where it is.
  auto v2 = monitor("Virtual-2", true);
  v2.place = {{"x", 7000}, {"y", 0}};
  platform.now.virtual_outputs.push_back(v2);
  client_outputs["u3"] = "Virtual-2";
  auto manager = make();
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(virtual_only()), "");
  using remote_display_topology::node_t;
  std::vector<node_t> nodes(3);
  nodes[0].id = nodes[0].device_id = "A", nodes[0].physical = nodes[0].active = nodes[0].preexisting = true;
  nodes[1].id = "u2", nodes[1].label = "frametop-pc-2", nodes[1].active = true;
  nodes[2].id = "u3", nodes[2].label = "frametop-pc-3", nodes[2].active = true, nodes[2].x = 2560;  // composed: appended
  const auto out = with_vr_layout(nodes, manager.vr_layout_in_force(), [this](const node_t &n) -> std::optional<std::string> {
    const auto it = client_outputs.find(n.id);
    return it == client_outputs.end() ? std::nullopt : std::optional<std::string> {it->second};
  });
  const auto v = std::find_if(out.begin(), out.end(), [](const node_t &n) {
    return n.id == "u3";
  });
  ASSERT_NE(v, out.end());
  EXPECT_EQ((std::pair {v->x, v->y}), (std::pair {7000, 1271})) << "where it is live (the desktop moved down 1271 with the write)";
  const auto named = std::find_if(out.begin(), out.end(), [](const node_t &n) {
    return n.id == "u2";
  });
  EXPECT_EQ((std::pair {named->x, named->y}), (std::pair {326, 0}));
}

TEST_F(FrametopVrLayout, AVirtualMonitorHiddenThenShownWithAnotherInItsRow) {
  // The PC's row A | Virtual-1 | Virtual-2 with the switch on. Virtual-1's panel hidden: its stream
  // stops, the row closes up (Virtual-2 where Virtual-1 was) and the layout puts it away. Virtual-1 goes
  // off, never under Virtual-2; its client's "Disconnect Monitor" releases it while Virtual-2 streams,
  // and the session carries on. Shown again, a new stream makes it, and the row opens back out.
  auto v2 = monitor("Virtual-2", true);
  v2.place = {{"x", 7680}, {"y", 0}};
  platform.now.virtual_outputs.push_back(v2);
  client_outputs["u3"] = "Virtual-2";
  auto manager = make();
  auto stream_1 = manager.hold(nullptr, "frametop-pc-2");
  auto stream_2 = manager.hold(nullptr, "frametop-pc-3");
  vr_layout_t row;
  row.real_monitors = true;
  row.monitors["A"] = {0, 0};
  row.off = {"B"};
  row.virtual_monitors["frametop-pc-2"] = {2560, 0};
  row.virtual_monitors["frametop-pc-3"] = {5120, 0};
  row.clients = {{"frametop-pc-2", "u2"}, {"frametop-pc-3", "u3"}};
  ASSERT_EQ(manager.set_vr_layout(row), "");
  ASSERT_EQ(rel("Virtual-1"), (json {{"x", 2560}, {"y", 0}}));
  ASSERT_EQ(rel("Virtual-2"), (json {{"x", 5120}, {"y", 0}}));

  // Hidden: the layout first (Frametop's order), Virtual-1 put away and Virtual-2 closed up into its place.
  auto closed = row;
  closed.virtual_monitors.erase("frametop-pc-2");
  closed.virtual_monitors["frametop-pc-3"] = {2560, 0};
  closed.virtual_off = {"frametop-pc-2"};
  ASSERT_EQ(manager.set_vr_layout(closed), "");
  EXPECT_FALSE(platform.get("Virtual-1").on) << "put away: off, not left on under Virtual-2";
  EXPECT_EQ(rel("Virtual-2"), (json {{"x", 2560}, {"y", 0}}));
  // A composition meanwhile (another monitor made or released) leaves it out, so it isn't turned on.
  using remote_display_topology::node_t;
  std::vector<node_t> nodes(3);
  nodes[0].id = nodes[0].device_id = "A", nodes[0].physical = nodes[0].active = nodes[0].preexisting = true;
  nodes[1].id = "u2", nodes[1].label = "frametop-pc-2", nodes[1].active = true;
  nodes[2].id = "u3", nodes[2].label = "frametop-pc-3", nodes[2].active = true;
  const auto composed = with_vr_layout(nodes, manager.vr_layout_in_force(), [this](const node_t &n) -> std::optional<std::string> {
    const auto it = client_outputs.find(n.id);
    return it == client_outputs.end() ? std::nullopt : std::optional<std::string> {it->second};
  });
  EXPECT_TRUE(std::none_of(composed.begin(), composed.end(), [](const node_t &n) {
    return n.id == "u2";
  })) << "the put-away monitor isn't composed";

  // Its stream's "Disconnect Monitor": Virtual-2 still streams, so only its client goes, and nvhttp
  // releases its monitor as any client's (here: the output gone).
  EXPECT_FALSE(manager.let_go("frametop-pc-2"));
  manager.stream_ends(manager_t::end_e::ambiguous, std::nullopt, stream_1);
  stream_1.reset();
  std::erase_if(platform.now.virtual_outputs, [](const monitor_t &m) {
    return m.id == "Virtual-1";
  });
  client_outputs.erase("u2");
  EXPECT_TRUE(timers.pending.empty()) << "the session carries on";
  EXPECT_TRUE(flag_on_disk());
  EXPECT_EQ(manager.set_vr_layout(closed), "") << "written again with the put-away monitor gone";

  // Shown again: the layout names it again (pending, not made yet), then its stream makes it (appended by
  // the composition) and the layout sent once it's live puts it back in the row.
  ASSERT_EQ(manager.set_vr_layout(row), "") << "a pending virtual monitor: taken";
  EXPECT_EQ(rel("Virtual-2"), (json {{"x", 5120}, {"y", 0}})) << "the row open again";
  stream_1 = manager.hold(nullptr, "frametop-pc-2");
  auto v1 = monitor("Virtual-1", true);
  v1.place = {{"x", 10240}, {"y", 0}};
  platform.now.virtual_outputs.push_back(v1);
  client_outputs["u2"] = "Virtual-1";
  ASSERT_EQ(manager.set_vr_layout(row), "");
  EXPECT_TRUE(platform.get("Virtual-1").on);
  EXPECT_EQ(rel("Virtual-1"), (json {{"x", 2560}, {"y", 0}}));
  EXPECT_EQ(rel("Virtual-2"), (json {{"x", 5120}, {"y", 0}}));
}

TEST_F(FrametopVrLayout, AVirtualMonitorPutAwayButKeptStaysOffUntilShown) {
  // Its client's release didn't happen (the last stream's, or one retained for retry): the layout alone
  // keeps it off, and the one that shows it again doesn't turn it on behind the stream's own composition.
  auto manager = make();
  auto lease = manager.hold();
  auto l = layout(true);
  l.virtual_monitors.erase("frametop-pc-2");
  l.virtual_off = {"frametop-pc-2"};
  ASSERT_EQ(manager.set_vr_layout(l), "");
  EXPECT_FALSE(platform.get("Virtual-1").on);
  EXPECT_EQ(manager.set_vr_layout(l), "") << "it holds: off";
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "") << "shown again: pending, for the stream's composition";
  const auto in_force = manager.vr_layout_in_force();
  ASSERT_TRUE(in_force);
  EXPECT_TRUE(in_force->virtual_off.empty());
}

TEST_F(FrametopVrLayout, AShownMonitorNotPlacedInTheSecondWriteIsAskedAgain) {
  // B's panel shown again: the layout places B, the plan turns B on, and the second write places it. KWin
  // refuses that placement: not "written", and the seq not taken, so Frametop's retry of the same send is.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  auto hidden = layout(true);
  hidden.seq = 5;
  ASSERT_EQ(manager.set_vr_layout(hidden), "");
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}}}, {"B", {{"on", false}}}}}, {"others_off", true}}), "");
  ASSERT_FALSE(platform.get("B").on);
  ASSERT_EQ(manager.set_plan(controlled()), "");  // shown: the plan turns B on (no stream of it yet)...
  platform.get("B").on = false;  // (...at its stream's hold: still off when the layout comes)
  platform.get("B").place = json::object();
  auto shown = layout();
  shown.seq = 6;
  platform.refuse_when = [this](const std::vector<target_t> &targets) {
    const bool b_on_now = platform.get("B").on;
    return b_on_now && std::any_of(targets.begin(), targets.end(), [](const target_t &t) {
      return t.id == "B" && t.on;
    }) ? std::string {"B can't go there"} : std::string {};
  };
  manager_t::vr_taken_e taken = manager_t::vr_taken_e::stale;
  const auto error = manager.set_vr_layout(shown, &taken);
  EXPECT_TRUE(error.starts_with(manager_t::busy)) << "asked again, not written: " << error;
  platform.refuse_when = nullptr;
  taken = manager_t::vr_taken_e::stale;
  EXPECT_EQ(manager.set_vr_layout(shown, &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::written) << "the same seq taken now";
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_EQ(rel("B"), B_VR);
}

TEST_F(FrametopVrLayout, TheNamedPrimaryIsMadeAndChecked) {
  // Frametop #23: its centre panel hidden, the panel standing in for it names its monitor as
  // the primary, a real one or a virtual one by its client, and the write makes it KDE's primary and
  // checks it; shown again, the centre panel's monitor is named, and is the primary again.
  platform.kde_priorities = true;
  platform.get("A").place["priority"] = 1;
  platform.get("B").place["priority"] = 2;
  platform.get("Virtual-1").place["priority"] = 3;
  auto manager = make();
  auto lease = manager.hold();
  auto l = layout();
  l.primary_named = "B";
  ASSERT_EQ(manager.set_vr_layout(l), "");
  EXPECT_TRUE(platform.get("B").primary);
  EXPECT_FALSE(platform.get("A").primary);
  l.primary_named = "frametop-pc-2";
  ASSERT_EQ(manager.set_vr_layout(l), "");
  EXPECT_TRUE(platform.get("Virtual-1").primary) << "a virtual monitor, by its client";
  l.primary_named = "A";
  ASSERT_EQ(manager.set_vr_layout(l), "");
  EXPECT_TRUE(platform.get("A").primary) << "the centre panel's again";
  const auto composed = manager.vr_layout_in_force();
  ASSERT_TRUE(composed);
  EXPECT_EQ(composed->primary, "A") << "the composition keeps it";
}

TEST_F(FrametopVrLayout, EveryRealMonitorOffWhileAVirtualOneIsOn) {
  // Frametop #23: both real monitors' panels hidden while the virtual monitor streams. The
  // virtual output keeps the desktop on, so neither real one is kept on, the plan that says so is taken,
  // and the frame goes by the virtual one.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  vr_layout_t l;
  l.real_monitors = true;
  l.off = {"A", "B"};
  l.hidden = {"A", "B"};   // (their panels hidden: with none at all, #19 keeps one on, below)
  l.virtual_monitors["frametop-pc-2"] = {0, 0};
  l.clients["frametop-pc-2"] = "u2";
  ASSERT_EQ(manager.set_vr_layout(l), "");
  EXPECT_FALSE(platform.get("A").on);
  EXPECT_FALSE(platform.get("B").on);
  EXPECT_TRUE(platform.get("Virtual-1").on);
  EXPECT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", false}}}, {"B", {{"on", false}}}}}, {"others_off", true}}), "");
  ASSERT_EQ(manager.set_vr_layout(l), "") << "written again with no real monitor on";
  EXPECT_FALSE(platform.get("A").on);
}

TEST_F(FrametopVrLayout, HiddenThenShownAgainWhileAVirtualOneStreams) {
  // Frametop #23: both real monitors' panels hidden while the virtual monitor
  // streams, then shown again. The layout that shows them names them placed again, with nothing hidden
  // left: still taken, its frame going by the live virtual monitor while every real one is off, and the
  // plan, which wants them on again, turns them on and they're placed.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  vr_layout_t hidden;
  hidden.real_monitors = true;
  hidden.off = {"A", "B"};
  hidden.hidden = {"A", "B"};
  hidden.virtual_monitors["frametop-pc-2"] = {0, 0};
  hidden.clients["frametop-pc-2"] = "u2";
  // hidden: the layout first, which names them hidden, then the plan of them all off (Frametop's order)
  ASSERT_EQ(manager.set_vr_layout(hidden), "");
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", false}}}, {"B", {{"on", false}}}}}, {"others_off", true}}), "");
  ASSERT_FALSE(platform.get("A").on);
  ASSERT_FALSE(platform.get("B").on);
  // shown again: the plan first (Frametop's order), then the layout with both placed and none off
  ASSERT_EQ(manager.set_plan(controlled()), "");
  EXPECT_EQ(manager.set_vr_layout(layout()), "") << "the way back to a real output: taken";
  EXPECT_TRUE(platform.get("A").on);
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_EQ(rel("B"), B_VR) << "placed as the layout has it";
}

TEST_F(FrametopVrLayout, TheSwitchOffWithEveryRealMonitorHidden) {
  // Frametop #23: both real monitors' panels hidden while the virtual monitor streams,
  // then "Let Frametop control ... displays" turned off: the plan let go, and Frametop's switch-off layout
  // (only the virtual monitor, against the desk). No real monitor is on to tie its frame to, so it's tied
  // to the desk record, and the real monitors the VR layout turned off come back on at their desk places
  // in that same write, the desk's primary made the primary again (else KDE leaves the
  // taskbar on the virtual output it handed it to).
  platform.kde_priorities = true;
  platform.get("A").place["priority"] = 1;
  platform.get("B").place["priority"] = 2;
  platform.get("Virtual-1").place["priority"] = 3;
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  vr_layout_t hidden;
  hidden.real_monitors = true;
  hidden.off = {"A", "B"};
  hidden.hidden = {"A", "B"};
  hidden.virtual_monitors["frametop-pc-2"] = {0, 0};
  hidden.clients["frametop-pc-2"] = "u2";
  ASSERT_EQ(manager.set_vr_layout(hidden), "");
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", false}}}, {"B", {{"on", false}}}}}, {"others_off", true}}), "");
  ASSERT_FALSE(platform.get("A").on);
  ASSERT_FALSE(platform.get("B").on);
  ASSERT_TRUE(platform.get("Virtual-1").primary) << "KDE handed the primary to the virtual output";
  ASSERT_EQ(platform.get("Virtual-1").place["priority"], 1);
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");  // the switch off: the plan let go
  const auto writes = platform.applied.size();
  auto body = virtual_only();
  body.anchor.emplace("A", vr_point_t {0, 0});  // (Frametop's: the desk's primary at its desk place)
  EXPECT_EQ(manager.set_vr_layout(body), "") << "tied to the desk record: taken";
  EXPECT_TRUE(platform.get("A").on);
  EXPECT_TRUE(platform.get("B").on);
  EXPECT_EQ(rel("B"), (json {{"x", 2560}, {"y", 0}})) << "back on its desk place beside A";
  EXPECT_EQ(rel("Virtual-1"), (json {{"x", 326}, {"y", -1271}}));
  EXPECT_TRUE(platform.get("A").primary) << "the desk's primary, the primary again";
  EXPECT_EQ(platform.get("A").place["priority"], 1);
  EXPECT_FALSE(platform.get("Virtual-1").primary);
  // in the switch-off write itself, the one that brings A back (no plan holds the real monitors then:
  // their streams ended with their panels hidden, so nothing else would)
  ASSERT_GT(platform.applied.size(), writes);
  const auto &write = platform.applied[writes];
  const auto a = std::find_if(write.begin(), write.end(), [](const target_t &t) {
    return t.id == "A";
  });
  ASSERT_NE(a, write.end());
  EXPECT_TRUE(a->on);
  EXPECT_EQ(a->place.value("priority", 0), 1) << "made the primary in the write that brings it back";
}

TEST_F(FrametopVrLayout, ThePcTestsStepsHideAndShowThenTheSwitchOff) {
  // The PC test of Frametop #23 (KDE 6.8, 2026-12-08) in order, A as HDMI-A-1 (the desk's primary) and B
  // as DP-2, the plan and the layouts as Frametop sends them (hiding: the layout, then the plan; showing:
  // the plan, then the layout). Step 5's switch-off write brought HDMI back but left DP-2 off: every real
  // output the hidden panels turned off comes back on at its desk place in that one write.
  platform.kde_priorities = true;
  platform.get("A").place["priority"] = 1;
  platform.get("B").place["priority"] = 2;
  platform.get("Virtual-1").place["priority"] = 3;
  auto manager = make();
  const auto plan = [](bool a, bool b) {
    return json {{"monitors", {{"A", {{"on", a}}}, {"B", {{"on", b}}}}}, {"others_off", true}};
  };
  const auto body = [](std::vector<std::string> shown, std::vector<std::string> hidden, std::string primary) {
    vr_layout_t l;
    l.real_monitors = true;
    for (const auto &id : shown) l.monitors[id] = id == "A" ? vr_point_t {2560, 1271} : vr_point_t {0, 1595};
    l.off = l.hidden = hidden;
    l.virtual_monitors["frametop-pc-2"] = {2886, 0};
    l.clients["frametop-pc-2"] = "u2";
    l.primary_named = primary;
    return l;
  };
  ASSERT_EQ(manager.set_plan(plan(true, true)), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(body({"A", "B"}, {}, "A")), "");
  // 1, 2, 3: hide B; show B and hide A; hide both
  ASSERT_EQ(manager.set_vr_layout(body({"A"}, {"B"}, "A")), "");
  ASSERT_EQ(manager.set_plan(plan(true, false)), "");
  ASSERT_FALSE(platform.get("B").on);
  ASSERT_EQ(manager.set_plan(plan(true, true)), "");
  ASSERT_EQ(manager.set_vr_layout(body({"B"}, {"A"}, "B")), "");
  ASSERT_EQ(manager.set_plan(plan(false, true)), "");
  ASSERT_FALSE(platform.get("A").on);
  ASSERT_TRUE(platform.get("B").primary);
  ASSERT_EQ(manager.set_vr_layout(body({}, {"A", "B"}, "frametop-pc-2")), "");
  ASSERT_EQ(manager.set_plan(plan(false, false)), "");
  ASSERT_FALSE(platform.get("A").on);
  ASSERT_FALSE(platform.get("B").on);
  // 4: show both
  ASSERT_EQ(manager.set_plan(plan(true, true)), "");
  ASSERT_EQ(manager.set_vr_layout(body({"A", "B"}, {}, "A")), "");
  ASSERT_TRUE(platform.get("A").on);
  ASSERT_TRUE(platform.get("B").on);
  ASSERT_TRUE(platform.get("A").primary);
  // 5a: hide both again
  ASSERT_EQ(manager.set_vr_layout(body({}, {"A", "B"}, "frametop-pc-2")), "");
  ASSERT_EQ(manager.set_plan(plan(false, false)), "");
  ASSERT_FALSE(platform.get("A").on);
  ASSERT_FALSE(platform.get("B").on);
  // 5b: the switch off: the plan let go, then the switch-off layout (Frametop's, with the real monitors'
  // desk places it doesn't move, anchored on the desk's primary at its desk place)
  ASSERT_EQ(manager.set_plan({{"monitors", json::object()}}), "");
  vr_layout_t off;
  off.monitors["A"] = {0, 0};
  off.monitors["B"] = {2560, 0};
  off.virtual_monitors["frametop-pc-2"] = {5120, 0};
  off.clients["frametop-pc-2"] = "u2";
  off.anchor.emplace("A", vr_point_t {0, 0});
  EXPECT_EQ(manager.set_vr_layout(off), "");
  EXPECT_TRUE(platform.get("A").on);
  EXPECT_TRUE(platform.get("B").on) << "every real output the hidden panels turned off, back on";
  EXPECT_EQ(rel("B"), (json {{"x", 2560}, {"y", 0}})) << "at its desk place";
  EXPECT_TRUE(platform.get("A").primary);
}

TEST_F(FrametopVrLayout, ARollbackPutsThePrimaryBackToo) {
  // The write turns A, the primary, off (KDE hands the primary to B) and doesn't check out: the
  // rollback turns A on and makes it the primary again, and checks it is.
  platform.kde_primary = true;
  platform.get("A").place["priority"] = 1;
  platform.get("B").place["priority"] = 2;
  auto manager = make();
  auto lease = manager.hold();
  auto l = layout();
  l.off = {"A"};
  l.monitors.erase("A");
  l.anchor.emplace("B", vr_point_t {0, 1595});
  platform.ignored = {"Virtual-1"};
  EXPECT_NE(manager.set_vr_layout(l), "");
  EXPECT_TRUE(platform.get("A").on);
  EXPECT_TRUE(platform.get("A").primary) << "the primary before the write, again";
  EXPECT_FALSE(platform.get("B").primary);
}

// --- the last two fixes on #19 ---

TEST(FrametopVrLayoutRoute, OneNodeIsPrimaryTheLivePrimary) {
  // A virtual node with a stale primary flag comes before B, the live primary, which the whole
  // desktop appends: the writer takes the first node flagged primary, and that's B.
  using remote_display_topology::node_t;
  std::vector<node_t> nodes(2);
  nodes[0].id = "u2", nodes[0].label = "frametop-pc-2", nodes[0].active = true, nodes[0].primary = true;  // stale
  nodes[1].id = nodes[1].device_id = "A", nodes[1].physical = nodes[1].active = nodes[1].preexisting = true, nodes[1].primary = true;
  vr_layout_t l;
  l.real_monitors = l.complete = true;
  l.monitors = {{"A", {0, 0}}, {"B", {2560, 0}}};
  l.virtual_outputs = {{"Virtual-1", {326, -1271}}};
  l.primary = "B";
  const auto out = with_vr_layout(nodes, l, [](const node_t &n) -> std::optional<std::string> {
    return n.id == "u2" ? std::optional<std::string> {"Virtual-1"} : std::nullopt;
  });
  const auto first = std::find_if(out.begin(), out.end(), [](const node_t &n) {
    return n.primary;
  });
  ASSERT_NE(first, out.end());
  EXPECT_EQ(first->device_id, "B") << "the writer's pick (private_display.cpp: the first node flagged primary)";
  EXPECT_EQ(std::count_if(out.begin(), out.end(), [](const node_t &n) {
              return n.primary;
            }), 1);
}

TEST_F(FrametopVrLayout, ARollbackPutsThePriorityOrderBackWhole) {
  // Saved order A, C, B, Virtual-1. The write turns B and C off (KDE renumbers: Virtual-1 is 2)
  // and doesn't check out. Virtual-1 hasn't moved, but the rollback puts the whole order back,
  // and checks it: A, C, B, Virtual-1 again, not Virtual-1 ahead of B.
  platform.kde_priorities = true;
  auto c = monitor("C", true);
  c.place = {{"x", 5120}, {"y", 0}};
  platform.now.monitors.push_back(c);
  platform.get("A").place["priority"] = 1;
  platform.get("C").place["priority"] = 2;
  platform.get("B").place["priority"] = 3;
  platform.get("Virtual-1").place["priority"] = 4;
  auto manager = make();
  auto lease = manager.hold();
  vr_layout_t l;
  l.real_monitors = true;
  l.monitors = {{"A", {0, 0}}};
  l.off = {"B", "C"};
  l.virtual_monitors["frametop-pc-2"] = {2560, 0};
  l.clients["frametop-pc-2"] = "u2";
  l.anchor.emplace("A", vr_point_t {0, 0});
  platform.ignored = {"Virtual-1"};  // the readback fails on it
  EXPECT_NE(manager.set_vr_layout(l), "");
  const auto rank = [this](const std::string &id) {
    return platform.get(id).place.value("priority", 0);
  };
  EXPECT_TRUE(platform.get("B").on && platform.get("C").on);
  EXPECT_EQ(rank("A"), 1);
  EXPECT_EQ(rank("C"), 2);
  EXPECT_EQ(rank("B"), 3);
  EXPECT_EQ(rank("Virtual-1"), 4) << "behind B, as before the write";
}

TEST(FrametopVrTopology, TheRollbackCheckSeesThePriorityOrderAndTheModeScaleRotation) {
  inventory_t live;
  auto a = monitor("A", true, true);
  a.place["priority"] = 1;
  auto b = monitor("B", true);
  b.place["priority"] = 2;
  live.monitors = {a, b};
  vr_topology_t was;
  was.outputs = {{"A", {true, {0, 0}}}, {"B", {true, {2560, 0}}}};
  was.anchor = "A";
  was.exact = {{"A", a}, {"B", b}};
  EXPECT_TRUE(vr_topology_holds(was, live));
  auto swapped = live;
  swapped.monitors[0].place["priority"] = 2, swapped.monitors[1].place["priority"] = 1;
  std::string why;
  EXPECT_FALSE(vr_topology_holds(was, swapped, &why)) << "the priority order";
  auto scaled = live;
  scaled.monitors[1].scale = 1.25;
  EXPECT_FALSE(vr_topology_holds(was, scaled));
  auto turned = live;
  turned.monitors[1].place["rotation"] = 8;
  EXPECT_FALSE(vr_topology_holds(was, turned));
  auto other_mode = live;
  other_mode.monitors[1].mode = lo;
  EXPECT_FALSE(vr_topology_holds(was, other_mode));
}

// --- the PC test of #19 (KDE Plasma 6.8.3, kwin 6.8.3): A, B and D as KScreen met them ---

namespace {
  // The user's PC: HDMI-A-1 the primary (3840x2160 at 1.25: 3072x1728) at 1920,0, DP-2
  // (1920x1080) at 0,226, and Frametop's Virtual-1 (3840x2160 at 1.7: 2259x1271) at 4992,0.
  struct FrametopPcTest: FrametopDeskLayout {
    void SetUp() override {
      FrametopDeskLayout::SetUp();
      const video_mode_t uhd {3840, 2160, 60000}, fhd {1920, 1080, 60000};
      auto hdmi = monitor("HDMI-A-1", true, true);
      hdmi.mode = uhd, hdmi.modes = {uhd}, hdmi.scale = 1.25;
      hdmi.place = {{"x", 1920}, {"y", 0}, {"priority", 1}};
      auto dp = monitor("DP-2", true);
      dp.mode = fhd, dp.modes = {fhd}, dp.scale = 1.0;
      dp.place = {{"x", 0}, {"y", 226}, {"priority", 2}};
      auto v = monitor("Virtual-1", true);
      v.mode = uhd, v.modes = {uhd}, v.scale = 1.7;
      v.place = {{"x", 4992}, {"y", 0}, {"priority", 3}};
      platform.now.monitors = {hdmi, dp};
      platform.now.virtual_outputs = {v};
      platform.now.other_outputs = 1;
      platform.kwin = true;
      client_outputs["uv"] = "Virtual-1";
    }

    manager_t start() {
      return FrametopDeskLayout::make();
    }

    static vr_layout_t body(bool real) {
      vr_layout_t l;
      l.real_monitors = real;
      l.clients["frametop-linux-pc-virtual"] = "uv";
      return l;
    }

    vr_point_t where(const std::string &id) {
      return {platform.get(id).place["x"].get<int>(), platform.get(id).place["y"].get<int>()};
    }
  };
}  // namespace

TEST_F(FrametopPcTest, ALayoutWithTheVirtualMonitorAboveIsWritten) {
  // A: HDMI-A-1 at 0,0 (its anchor), DP-2 right of it at 3072,0 (live: where Virtual-1 is now),
  // Virtual-1 above it at y -1271. Written normalised, as KWin takes it.
  auto manager = start();
  manager.set_pause([](auto) {});
  auto lease = manager.hold();
  auto l = body(true);
  l.monitors = {{"HDMI-A-1", {0, 0}}, {"DP-2", {3072, 0}}};
  l.virtual_monitors["frametop-linux-pc-virtual"] = {0, -1271};
  l.anchor.emplace("HDMI-A-1", vr_point_t {0, 0});
  l.seq = 101;
  manager_t::vr_taken_e taken = manager_t::vr_taken_e::stale;
  ASSERT_EQ(manager.set_vr_layout(l, &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::written);
  const auto h = where("HDMI-A-1");
  EXPECT_EQ(where("DP-2"), (vr_point_t {h.x + 3072, h.y}));
  EXPECT_EQ(where("Virtual-1"), (vr_point_t {h.x, h.y - 1271}));
  EXPECT_EQ(std::min({h.x, where("DP-2").x, where("Virtual-1").x}), 0);
  EXPECT_EQ(std::min({h.y, where("DP-2").y, where("Virtual-1").y}), 0) << "nothing negative: KWin takes it";
}

TEST_F(FrametopPcTest, BTurningARealMonitorOffWaitsForKScreenToSettle) {
  // B: DP-2 off, Virtual-1 right of HDMI-A-1. KScreen's query times out for a while after DP-2 goes
  // off; the readback waits for it rather than rolling back.
  auto manager = start();
  int waits = 0;
  manager.set_pause([&](auto) {
    ++waits;
  });
  auto lease = manager.hold();
  auto l = body(true);
  l.monitors = {{"HDMI-A-1", {0, 0}}};
  l.virtual_monitors["frametop-linux-pc-virtual"] = {3072, 0};
  l.off = {"DP-2"};
  l.anchor.emplace("HDMI-A-1", vr_point_t {0, 0});
  l.seq = 103;
  ASSERT_EQ(manager.set_vr_layout(l), "");
  EXPECT_FALSE(platform.get("DP-2").on);
  EXPECT_EQ(where("Virtual-1"), (vr_point_t {where("HDMI-A-1").x + 3072, where("HDMI-A-1").y}));
  EXPECT_GE(waits, 3) << "asked again until KScreen answered";
}

TEST_F(FrametopPcTest, DTheSwitchOffPutsDp2BackWithTheVirtualMonitorLeftOfIt) {
  // C first: DP-2 moved by VR to HDMI-A-1's left at the top (0,0). Then D, the switch off: DP-2
  // back on its desk place, Virtual-1 left of it (x -2259 in the desk frame).
  auto manager = start();
  manager.set_pause([](auto) {});
  auto lease = manager.hold();
  auto c = body(true);
  c.monitors = {{"HDMI-A-1", {0, 0}}, {"DP-2", {-1920, 0}}};
  c.anchor.emplace("HDMI-A-1", vr_point_t {0, 0});
  c.seq = 50;
  ASSERT_EQ(manager.set_vr_layout(c), "");
  ASSERT_EQ(where("DP-2"), (vr_point_t {0, 0}));
  auto d = body(false);
  d.monitors = {{"HDMI-A-1", {1920, 0}}, {"DP-2", {0, 226}}};
  d.virtual_monitors["frametop-linux-pc-virtual"] = {-2259, 226};
  d.anchor.emplace("HDMI-A-1", vr_point_t {1920, 0});
  d.seq = 104;
  ASSERT_EQ(manager.set_vr_layout(d), "");
  const auto dp = where("DP-2");
  EXPECT_EQ(where("HDMI-A-1"), (vr_point_t {dp.x + 1920, dp.y - 226})) << "DP-2 on its desk place beside HDMI-A-1";
  EXPECT_EQ(where("Virtual-1"), (vr_point_t {dp.x - 2259, dp.y}));
  EXPECT_EQ(where("Virtual-1").x, 0) << "normalised: nothing negative";
}

// --- #25: the windows KWin moved off a monitor the VR layout turned off go back with the desk ---

namespace {
  window_t win(const std::string &id, const std::string &output, int x, int y, int width = 800, int height = 600) {
    return {id, output, x, y, width, height};
  }

  struct FrametopWindowReturn: FrametopVrLayout {
    void SetUp() override {
      FrametopVrLayout::SetUp();
      // w1 on B, which the VR layout turns off; w2 on A, which stays on.
      platform.wins = {win("w1", "B", 100, 50), win("w2", "A", 10, 10, 640, 480)};
    }

    bool at(const std::string &id, const window_t &where) {
      return same_place(platform.window(id), where);
    }

    // The session: the switch on, B off in VR (KWin moves w1 off it), then the stream lost and
    // the grace run out.
    void end(std::shared_ptr<void> &lease) {
      lease.reset();
      timers.run_all();
      run_all_cleanups();
    }
  };
}  // namespace

TEST_F(FrametopWindowReturn, AWindowOnAMonitorOffInTheVrLayoutGoesBackWithTheDeskLayout) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_FALSE(platform.get("B").on);
  ASSERT_EQ(platform.window("w1").output, "A") << "KWin moved it off B";
  EXPECT_EQ(manager.state()["windows_to_return"], 1);
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50))) << "back on B, where it was";
  EXPECT_TRUE(at("w2", win("w2", "A", 10, 10, 640, 480)));
  ASSERT_EQ(platform.moved.size(), 1u);
  ASSERT_EQ(platform.moved[0].size(), 1u) << "only the window KWin moved";
  EXPECT_EQ(platform.moved[0][0].from.output, "A") << "moved only if it's still where KWin left it";
  EXPECT_EQ(manager.state()["windows_to_return"], 0);
}

TEST_F(FrametopWindowReturn, AWindowItsUserMovedIsLeftWhereTheyPutIt) {
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  platform.window("w1") = win("w1", "Virtual-1", 300, 200);  // dragged onto the virtual monitor
  // Another VR write before the end: where it leaves w1 isn't taken as KWin's place for it.
  auto moved = layout(true);
  moved.virtual_monitors["frametop-pc-2"] = {2560, 0};
  ASSERT_EQ(manager.set_vr_layout(moved), "");
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", win("w1", "Virtual-1", 300, 200)));
  EXPECT_TRUE(platform.moved.empty() || platform.moved.back().empty());
}

TEST_F(FrametopWindowReturn, AWindowTheEndsReleaseMovesAgainStillGoesBack) {
  // KWin put w1 on the virtual monitor; the end's release takes that away, and KWin moves w1
  // again before the desk layout is written.
  platform.evacuate_to = "Virtual-1";
  virtual_monitor("Virtual-1");
  host_restore = [this] {
    platform.turn_off("Virtual-1");
  };
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_EQ(platform.window("w1").output, "Virtual-1");
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50)));
}

TEST_F(FrametopWindowReturn, AMonitorThePlanTurnsOffGetsItsWindowsBackToo) {
  // "Let Frametop control ... displays" with B without a display: the plan turns it off at the
  // connect, before any VR layout.
  auto manager = make();
  ASSERT_EQ(manager.set_plan({{"monitors", {{"A", {{"on", true}}}}}, {"others_off", true}}), "");
  auto lease = manager.hold();
  ASSERT_FALSE(platform.get("B").on);
  ASSERT_EQ(platform.window("w1").output, "A");
  end(lease);
  ASSERT_TRUE(platform.get("B").on);
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50)));
}

TEST_F(FrametopWindowReturn, WindowsThatCantBeReadLeaveTheDeskLayoutAsItWas) {
  platform.windows_readable = false;
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  end(lease);
  EXPECT_TRUE(desk_is_back()) << "the desk layout comes back all the same";
  EXPECT_FALSE(flag_on_disk());
  EXPECT_TRUE(platform.moved.empty());
}

TEST_F(FrametopWindowReturn, TheyGoBackOnceKScreenConfirmsTheDeskLayout) {
  // KScreen's query times out from the desk write on: the write can't be confirmed, so the record,
  // the flag and the windows stay for the retry; once KScreen answers, the desk layout is confirmed
  // and the windows go home.
  auto manager = make();
  manager.set_pause([](auto) {});
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  platform.side_effect = [this] {
    platform.slow_reads = 1000;
  };
  end(lease);
  EXPECT_TRUE(flag_on_disk()) << "not confirmed: kept";
  EXPECT_EQ(platform.window("w1").output, "A") << "nothing goes home before the desk layout is confirmed";
  platform.slow_reads = 0;
  timers.run_all();
  EXPECT_FALSE(flag_on_disk());
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50)));
}

TEST_F(FrametopWindowReturn, AWindowKWinMovesWhenItsVirtualMonitorGoesStillGoesBack) {
  // Another panel's stream ends mid-session and its virtual monitor goes: KWin, not the user, moves
  // the window KWin had put there.
  platform.evacuate_to = "Virtual-1";
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_EQ(platform.window("w1").output, "Virtual-1");
  platform.turn_off("Virtual-1");
  ASSERT_EQ(platform.window("w1").output, "A");
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50)));
}

TEST_F(FrametopWindowReturn, AWindowMovedByHandWhileTheEndRetriesIsLeftToo) {
  virtual_monitor("Virtual-1");
  keeps_connector = true;  // Linux's last output: retired by name, which fails for now
  retire_ok = false;
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  end(lease);
  ASSERT_TRUE(platform.get("B").on) << "the desk layout is written before the retire, which retries";
  platform.window("w1") = win("w1", "A", 500, 500);  // its user moves it meanwhile
  retire_ok = true;
  timers.run_all();
  ASSERT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
  EXPECT_TRUE(at("w1", win("w1", "A", 500, 500)));
}

TEST_F(FrametopWindowReturn, AShutdownPutsThemBackWithTheDeskLayout) {
  auto manager = make();
  manager.set_pause([](auto) {});
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  manager.shut_down();
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50)));
}

TEST_F(FrametopWindowReturn, AWindowMovedByHandWhileTheEndWaitsForTheCleanupIsLeft) {
  // The end's check ran before its release; the user moves the window while the host's
  // display cleanup runs, and the return mustn't take that place for KWin's.
  virtual_monitor("Virtual-1");
  while_waiting = [this] {
    platform.window("w1") = win("w1", "A", 500, 500);
  };
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", win("w1", "A", 500, 500)));
}

TEST_F(FrametopWindowReturn, ASilentKScreenAfterTheDeskWriteHoldsNothingUpLong) {
  // Each KScreen query takes 5 s and answers nothing. The wait for the monitors to settle
  // has a deadline on the clock, counting each query; the manager isn't held for it.
  auto manager = make();
  manager.set_clock([this] {
    return clock;
  });
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  std::vector<std::chrono::milliseconds> pauses;
  manager.set_pause([&](std::chrono::milliseconds wait) {  // (the pause moves the clock too)
    pauses.push_back(wait);
    clock += wait;
  });
  int reads = 0;
  bool held = false;
  std::future<int> other;  // (outlives the read: with the lock held, it ends once the lock goes)
  std::chrono::steady_clock::time_point written {};
  bool confirmed = false;
  platform.side_effect = [&] {  // the desk write: its readback confirms it, then KScreen stops answering
    platform.each_read = [&] {
      if (!std::exchange(confirmed, true)) {
        written = clock;
        platform.untils.clear();  // (the readback's; the windows' wait's from here)
        return;
      }
      platform.slow_reads = 1000;
      ++reads;
      // Each query takes 3.825 s, or stops at its own deadline: two leave 100 ms of the 8 s.
      const auto took = std::chrono::milliseconds {3825};
      clock = platform.until ? std::min(clock + took, std::max(clock, *platform.until)) : clock + took;
      if (reads == 1) {
        other = std::async(std::launch::async, [&] {
          return manager.holders();
        });
        held = other.wait_for(std::chrono::milliseconds {500}) != std::future_status::ready;
      }
    };
  };
  end(lease);
  platform.each_read = nullptr;
  EXPECT_LE(reads, 3) << "about settle_time on the clock, not settle_time / settle_step queries";
  EXPECT_LE(clock - written, manager_t::settle_time) << "a query or pause started near the deadline stops at it";
  ASSERT_FALSE(platform.untils.empty());
  EXPECT_EQ(platform.untils.front(), written + manager_t::settle_time) << "each query is given the deadline itself";
  for (const auto &wait : pauses) EXPECT_LE(wait, manager_t::settle_step);
  EXPECT_FALSE(held) << "the manager's lock isn't held while KScreen is asked";
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50))) << "then KWin's own check of the output";
}

TEST_F(FrametopWindowReturn, AWindowMovedByHandOffAVirtualMonitorThatThenGoesIsLeft) {
  // KWin put w1 on the virtual monitor; the user drags it off onto A while the
  // host's cleanup runs, and then the cleanup takes the virtual monitor away.
  platform.evacuate_to = "Virtual-1";
  virtual_monitor("Virtual-1");
  while_waiting = [this] {
    platform.window("w1") = win("w1", "A", 500, 500);
  };
  host_restore = [this] {
    platform.turn_off("Virtual-1");
  };
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_EQ(platform.window("w1").output, "Virtual-1");
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", win("w1", "A", 500, 500))) << "not where KWin would have put it: its user's";
}

TEST(FrametopWindowReturnRecord, KWinsEvacuationIsToldFromAMoveByHand) {
  // As KWin 6.8's Window::checkWorkspacePosition for a window whose output went: the same size at
  // the same place from the new output's top left, pulled back in past its edge; a fitted one
  // fitted there.
  const outputs_t on {{"A", {2560, 1600}}};
  const window_t placed {"w", "Virtual-1", 100, 50, 800, 600};
  EXPECT_TRUE(evacuated(placed, {"w", "A", 100, 50, 800, 600}, on));
  EXPECT_FALSE(evacuated(placed, {"w", "A", 500, 500, 800, 600}, on));
  EXPECT_FALSE(evacuated(placed, {"w", "A", 100, 50, 900, 600}, on));
  EXPECT_FALSE(evacuated(placed, {"w", "A", 100, 50, 800, 600}, {{"A", {2560, 1600}}, {"Virtual-1", {2259, 1271}}}))
    << "its output is still there: not moved off it";
  EXPECT_TRUE(evacuated({"w", "Virtual-1", 3000, 50, 800, 600}, {"w", "A", 1920, 50, 800, 600}, on)) << "2560 - min(800, 2560 / 4)";
  window_t max_placed {"w", "Virtual-1", 0, 0, 2259, 1271};
  window_t max_now {"w", "A", 0, 0, 2560, 1600};
  max_placed.maximize = max_now.maximize = 3;
  // A fitted window's reads can't tell KWin's fitting from its user's snap or
  // maximise, so it's left where it is.
  EXPECT_FALSE(evacuated(max_placed, max_now, on));
  EXPECT_FALSE(evacuated(max_placed, {"w", "A", 0, 0, 2560, 1600}, on)) << "no longer fitted: its user's";
  window_t snapped {"w", "A", 100, 50, 800, 600};
  snapped.tiled = true;
  EXPECT_FALSE(evacuated(placed, snapped, on)) << "the same geometry, fitted since: its user's";
  // A change of fitted state alone is a move.
  EXPECT_FALSE(same_place(placed, snapped));
  // And of any part of it, the frame unchanged.
  auto maximised = placed, full = placed, vertical = placed, tiled = placed;
  maximised.maximize = 3;
  full.maximize = 3, full.full_screen = true;
  vertical.maximize = 1;
  tiled.maximize = 3, tiled.tiled = true;
  EXPECT_TRUE(same_place(maximised, maximised));
  EXPECT_FALSE(same_place(maximised, full)) << "maximised, then full-screen";
  EXPECT_FALSE(same_place(maximised, vertical)) << "maximised, then only vertically";
  EXPECT_FALSE(same_place(maximised, tiled)) << "maximised, then tiled";
}

TEST_F(FrametopWindowReturn, AMaximisedWindowSnappedAfterItsVirtualMonitorGoesIsLeft) {
  // KWin had w1 maximised on the virtual monitor; the cleanup takes the monitor
  // away and KWin fits w1 on A, and its user snaps it to A's left half before the next read.
  platform.evacuate_to = "Virtual-1";
  platform.wins = {{"w1", "B", 0, 0, 2560, 1600, false, 3}};
  virtual_monitor("Virtual-1");
  host_restore = [this] {
    platform.turn_off("Virtual-1");
    platform.window("w1") = {"w1", "A", 0, 0, 1280, 1600, false, 0, true};
  };
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_EQ(platform.window("w1").output, "Virtual-1");
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(at("w1", {"w1", "A", 0, 0, 1280, 1600, false, 0, true})) << "left where its user snapped it";
}

TEST_F(FrametopWindowReturn, AWindowWhoseFittedStateChangedBetweenReadsIsLeft) {
  // Its user maximises w1 on A after KWin moved it there (the same frame by chance): a move.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_EQ(platform.window("w1").output, "A");
  platform.window("w1").maximize = 3;
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_EQ(platform.window("w1").output, "A");
}

TEST_F(FrametopWindowReturn, AMaximisedWindowMadeFullScreenWithTheSameFrameIsLeft) {
  // W1 is maximised on B, which has no panel space reserved, and KWin keeps it
  // maximised on A. Its user makes it full-screen there: the frame doesn't change, the state does.
  platform.wins = {{"w1", "B", 0, 0, 2560, 1600, false, 3}};
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_EQ(platform.window("w1").output, "A");
  platform.window("w1").full_screen = true;
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_EQ(platform.window("w1").output, "A") << "left full-screen where its user made it so";
  EXPECT_TRUE(platform.moved.empty() || platform.moved.back().empty());
}

TEST_F(FrametopWindowReturn, AReconnectWaitsWhileTheWindowsGoBack) {
  // A connect while the last session's windows are still going back would turn B off again
  // with nothing recorded for w1, which is still on A; it's refused until they're back.
  auto manager = make();
  manager.set_pause([](auto) {});
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  bool tried = false, refused = false;
  std::string why, admission;
  bool confirmed = false;
  platform.side_effect = [&] {  // the desk write; its readback, then the windows' wait
    platform.each_read = [&] {
      if (!std::exchange(confirmed, true)) return;  // (the readback, under the manager's lock)
      if (std::exchange(tried, true)) return;
      admission = manager.launch_refusal();
      auto again = manager.hold(&why);
      refused = !again;
      if (again) {
        manager.set_vr_layout(layout(true));  // the new session's VR layout: B off again
        again.reset();
      }
    };
  };
  end(lease);
  platform.each_read = nullptr;
  ASSERT_TRUE(tried);
  EXPECT_TRUE(refused) << "a connect waits for the windows";
  EXPECT_FALSE(why.empty());
  EXPECT_FALSE(admission.empty());
  EXPECT_TRUE(at("w1", win("w1", "B", 100, 50)));
  EXPECT_EQ(manager.launch_refusal(), "");
  auto next = manager.hold();
  EXPECT_TRUE(next) << "and is taken once they're back";
}

TEST_F(FrametopWindowReturn, EveryReturnSaysWhatItDidWithEachWindowOnce) {
  // As the PC test of #25 met it: four windows on B. KWin moves them onto A with the VR write. w3 is
  // moved during VR and w4 is resized there (each counts as its user's). The desk write's own
  // restore (KWin's placement tracker) puts w1, w2 and w3 back; nothing is left for the script, and
  // the return still says what it found.
  platform.wins = {win("w1", "B", 202, 72, 1688, 1008), win("w2", "B", 960, 0, 960, 540), win("w3", "B", 1002, 521, 881, 545),
                   win("w4", "B", 881, 405, 1024, 674)};
  platform.wins[1].tiled = true;
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  ASSERT_EQ(manager.state()["windows_to_return"], 4);
  platform.window("w3") = win("w3", "A", 200, 1100, 881, 545);
  platform.window("w4") = win("w4", "A", 702, 464, 1842, 1025);
  platform.side_effect = [&] {  // the desk write: KWin puts back what it remembers
    platform.window("w1") = win("w1", "B", 202, 72, 1688, 1008);
    platform.window("w2") = win("w2", "B", 960, 0, 960, 540);
    platform.window("w2").tiled = true;
    platform.window("w3") = win("w3", "B", 1002, 521, 881, 545);
  };
  end(lease);
  ASSERT_TRUE(desk_is_back());
  EXPECT_TRUE(platform.moved.empty() || platform.moved.back().empty());
  const auto lines = returns_logged();
  ASSERT_EQ(lines.size(), 1u) << "one line per return, though nothing was moved";
  const auto &line = lines[0];
  EXPECT_NE(line.find("put back 0"), std::string::npos) << line;
  EXPECT_NE(line.find("already home 2 (w1, w2)"), std::string::npos) << line;
  EXPECT_NE(line.find("left, moved by their user 2 (w3, w4)"), std::string::npos) << line;
  EXPECT_NE(line.find("left by KWin's check 0"), std::string::npos) << line;
}

TEST_F(FrametopWindowReturn, AReturnSaysWhatItPutBackAndWhatTheScriptLeft) {
  platform.wins.push_back(win("w3", "B", 10, 10, 300, 200));
  platform.script_skips = {"w3"};  // a transient of its own isn't going back
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
  end(lease);
  const auto lines = returns_logged();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_NE(lines[0].find("put back 1 (w1)"), std::string::npos) << lines[0];
  EXPECT_NE(lines[0].find("left by KWin's check 1 (w3)"), std::string::npos) << lines[0];
}

TEST_F(FrametopWindowReturn, AReturnWithNothingRecordedOrUnreadableStillSaysSo) {
  {
    platform.wins = {win("w2", "A", 10, 10, 640, 480)};  // nothing on B
    auto manager = make();
    ASSERT_EQ(manager.set_plan(controlled()), "");
    auto lease = manager.hold();
    ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
    end(lease);
    const auto lines = returns_logged();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("none were moved off their monitors"), std::string::npos) << lines[0];
  }
  logs.clear();
  platform.wins = {win("w1", "B", 100, 50)};
  platform.get("B").on = true;
  {
    auto manager = make();
    ASSERT_EQ(manager.set_plan(controlled()), "");
    auto lease = manager.hold();
    ASSERT_EQ(manager.set_vr_layout(layout(true)), "");
    platform.side_effect = [this] {
      platform.windows_readable = false;  // from the desk write on
    };
    end(lease);
    const auto lines = returns_logged();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("couldn't be read: left where they are 1 (w1)"), std::string::npos) << lines[0];
  }
}

TEST_F(FrametopPcTest, EAWindowOnDp2ComesBackAfterTheHeadsetComesOff) {
  // The PC test of #25: DP-2 has no panel, so it's off in the VR layout and KWin moves its window
  // onto HDMI-A-1; Frametop lets go at headset off ("Disconnect Monitor"), and it's back on DP-2.
  platform.wins = {win("konsole", "DP-2", 200, 100, 1000, 700)};
  auto manager = start();
  manager.set_pause([](auto) {});
  auto lease = manager.hold();
  auto l = body(true);
  l.monitors = {{"HDMI-A-1", {0, 0}}};
  l.virtual_monitors["frametop-linux-pc-virtual"] = {3072, 0};
  l.off = {"DP-2"};
  l.anchor.emplace("HDMI-A-1", vr_point_t {0, 0});
  ASSERT_EQ(manager.set_vr_layout(l), "");
  ASSERT_FALSE(platform.get("DP-2").on);
  ASSERT_EQ(platform.window("konsole").output, "HDMI-A-1");
  manager.stream_ends(manager_t::end_e::clean);
  lease.reset();
  timers.run_all();
  ASSERT_TRUE(platform.get("DP-2").on);
  EXPECT_TRUE(same_place(platform.window("konsole"), win("konsole", "DP-2", 200, 100, 1000, 700)));
}


// --- The desk layout's end confirmed, its owner, the grace's start, the seq, the write boundary ---

TEST_F(FrametopDeskLayout, TheDeskRecordStaysUntilItsReadbackConfirmsIt) {
  // The desktop says it took the desk write but leaves B as VR had it (KWin can accept a write without
  // applying it): the record and the flag stay, and the end is tried again until B is back too.
  auto manager = make();
  manager.set_pause([](auto) {});
  auto lease = manager.hold();
  vr_layout();
  platform.ignored = {"B"};
  lease.reset();
  timers.run_all();
  EXPECT_FALSE(desk_is_back());
  EXPECT_TRUE(flag_on_disk()) << "not confirmed: the record stays";
  EXPECT_EQ(manager.state()["desk_restore"]["step"], "write the desk layout");
  platform.ignored.clear();
  timers.run_all();  // the retry
  EXPECT_TRUE(desk_is_back());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, ADeskWriteOutOfPriorityOrderIsNotConfirmed) {
  // The places, modes and scales all as recorded, but the primary isn't the one it was: not the desk.
  platform.get("A").place["priority"] = 1;
  platform.get("B").place["priority"] = 2;
  auto manager = make();
  manager.set_pause([](auto) {});
  auto lease = manager.hold();
  vr_layout();
  platform.side_effect = [this] {  // the desk write: something else ranks B first after it
    platform.each_read = [this] {
      platform.get("A").place["priority"] = 2;
      platform.get("B").place["priority"] = 1;
    };
  };
  lease.reset();
  timers.run_all();
  EXPECT_TRUE(flag_on_disk()) << "the priority order isn't as recorded";
  platform.each_read = nullptr;
  platform.get("A").place["priority"] = 1;
  platform.get("B").place["priority"] = 2;
  timers.run_all();
  EXPECT_FALSE(flag_on_disk());

  // The recorded order kept (A before B), but an output the record doesn't have (plugged in during the
  // session) holds priority 1: A, the recorded primary, isn't the primary.
  auto again = manager.hold();
  vr_layout();
  auto c = monitor("C", true);
  c.place = {{"x", 5120}, {"y", 0}};
  platform.now.monitors.push_back(c);
  platform.side_effect = [this] {
    platform.each_read = [this] {
      platform.get("C").place["priority"] = 1, platform.get("C").primary = true;
      platform.get("A").place["priority"] = 2, platform.get("A").primary = false;
      platform.get("B").place["priority"] = 3;
    };
  };
  again.reset();
  timers.run_all();
  EXPECT_TRUE(flag_on_disk()) << "A isn't the primary";
  platform.each_read = nullptr;
  platform.get("A").place["priority"] = 1, platform.get("A").primary = true;
  platform.get("B").place["priority"] = 2;
  platform.get("C").place["priority"] = 3, platform.get("C").primary = false;
  timers.run_all();
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, AnotherDesktopsSessionKeepsTheDeskRecordForItsOwner) {
  platform.owner = "1000:desktop";
  crashed_in_vr();  // user A's session died with the VR layout in force
  ASSERT_TRUE(flag_on_disk());
  platform.owner = "1001:desktop";  // user B logs in: a run of B's
  {
    auto manager = make();
    manager.set_pause([](auto) {});
    EXPECT_TRUE(manager.start()) << "nothing of B's to put back";
    EXPECT_TRUE(platform.applied.empty()) << "A's desk layout isn't written on B's desktop";
    EXPECT_FALSE(desk_is_back());
    auto lease = manager.hold();  // B's own session, saved over the file
    lease.reset();
    timers.run_all();
  }
  ASSERT_TRUE(store.state);
  EXPECT_EQ((*store.state)["owner"], "1001:desktop");
  ASSERT_TRUE((*store.state).contains("others"));
  EXPECT_EQ((*store.state)["others"]["1000:desktop"]["vr_layout"], true) << "A's record kept for A";
  vr_layout();  // (where A's VR left the monitors, as B found them)
  platform.applied.clear();
  platform.owner = "1000:desktop";  // A again
  auto manager = make();
  manager.set_pause([](auto) {});
  EXPECT_TRUE(manager.start());
  EXPECT_TRUE(desk_is_back()) << "A's record, put back for A";
  EXPECT_FALSE((*store.state).contains("others"));
}

TEST_F(FrametopDeskLayout, ARecordFromBeforeOwnersIsTakenByTheFirstDesktop) {
  crashed_in_vr();
  store.state->erase("owner");  // a build that didn't record its owner
  platform.owner = "1000:desktop";
  auto manager = make();
  manager.set_pause([](auto) {});
  EXPECT_TRUE(manager.start());
  EXPECT_TRUE(desk_is_back());
}

TEST_F(FrametopDeskLayout, TheGraceCountsFromTheClientsLastActivity) {
  // The Frame vanished 9 s before the teardown told the manager (a ping timeout, then the teardown):
  // the desk layout comes back 15 s after the Frame was last heard from, so 6 s after the teardown.
  std::chrono::steady_clock::time_point clock {std::chrono::hours {1}};
  auto manager = make();
  manager.set_clock([&] {
    return clock;
  });
  auto lease = manager.hold();
  vr_layout();
  manager.stream_ends(manager_t::end_e::lost, clock - std::chrono::seconds {9});
  lease.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, std::chrono::seconds {6});
  timers.pending.clear();
  // A resume before then cancels it, and the next one counts from its own stream's client.
  auto again = manager.hold();
  manager.stream_ends(manager_t::end_e::lost, clock - std::chrono::seconds {20});
  again.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, std::chrono::milliseconds {0}) << "past the grace already";
}

TEST_F(FrametopDeskLayout, AResumeBeforeTheGraceFromLastActivityCancelsIt) {
  std::chrono::steady_clock::time_point clock {std::chrono::hours {1}};
  auto manager = make();
  manager.set_clock([&] {
    return clock;
  });
  auto lease = manager.hold();
  vr_layout();
  manager.stream_ends(manager_t::end_e::lost, clock - std::chrono::seconds {9});
  lease.reset();
  auto again = manager.hold();  // back within the 6 s left
  timers.run_all();  // that grace, now stale
  EXPECT_FALSE(desk_is_back());
  EXPECT_TRUE(flag_on_disk());
}

TEST_F(FrametopVrLayout, ALayoutFromALaterSessionIsNeverStaleAgainstAnEarlierOne) {
  // Frametop numbers its sends on its own clock: a clock that stepped back, or a new session, never
  // makes every later layout stale.
  auto manager = make();
  manager.set_pause([](auto) {});
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  auto first = layout();
  first.seq = 1000;
  ASSERT_EQ(manager.set_vr_layout(first), "");
  lease.reset();
  timers.run_all();
  run_all_cleanups();
  ASSERT_FALSE(flag_on_disk()) << "the session ended";
  auto next = manager.hold();  // a new session
  auto later = layout(true);
  later.seq = 5;  // the sender's clock stepped back meanwhile
  manager_t::vr_taken_e taken = manager_t::vr_taken_e::stale;
  ASSERT_EQ(manager.set_vr_layout(later, &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::written);
  EXPECT_FALSE(platform.get("B").on);
}

TEST_F(FrametopVrLayout, ALayoutFromAnotherBootOfItsSenderIsNotStale) {
  auto manager = make();
  manager.set_pause([](auto) {});
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold();
  auto first = layout();
  first.seq = 1000, first.boot = "boot-1";
  ASSERT_EQ(manager.set_vr_layout(first), "");
  auto older = layout(true);
  older.seq = 999, older.boot = "boot-1";
  manager_t::vr_taken_e taken = manager_t::vr_taken_e::written;
  ASSERT_EQ(manager.set_vr_layout(older, &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::stale) << "the same boot: older";
  auto rebooted = layout(true);
  rebooted.seq = 5, rebooted.boot = "boot-2";
  ASSERT_EQ(manager.set_vr_layout(rebooted, &taken), "");
  EXPECT_EQ(taken, manager_t::vr_taken_e::written);
}

TEST_F(FrametopVrLayout, APlanAndItsRecheckWriteInsideTheDesktopsWriteBoundary) {
  bool inside = false;
  int calls = 0, outside = 0;
  display_write = [&](const std::function<void()> &write) {
    ++calls;
    inside = true;
    write();
    inside = false;
    return true;
  };
  platform.refuse_when = [&](const std::vector<target_t> &) {
    if (!inside) ++outside;
    return std::string {};
  };
  auto manager = make();
  manager.set_pause([](auto) {});
  auto first = manager.hold();
  auto second = manager.hold();
  ASSERT_EQ(manager.set_vr_layout(layout()), "");  // (the service's route runs this one in it)
  const int before = calls;
  outside = 0;  // (from here: the plan and the recheck)
  ASSERT_EQ(manager.set_plan(off("B")), "");
  ASSERT_FALSE(platform.get("B").on);
  second.reset();  // one stream ends while another goes on: a recheck
  ASSERT_FALSE(timers.pending.empty());
  timers.run_all();
  EXPECT_EQ(calls - before, 2) << "the plan, and the recheck";
  EXPECT_EQ(outside, 0) << "every write of the plan and the recheck inside the boundary";
  display_write = [](const std::function<void()> &) {
    return false;  // busy the whole while
  };
  auto busy = make();
  EXPECT_TRUE(busy.set_plan(controlled()).starts_with(manager_t::busy));
}

TEST(FrametopVrLayoutRoute, TheAnchorIsRangeChecked) {
  std::string error;
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"virtual": {}, "anchor": {"id": "A", "x": 70000, "y": 0}})"), &error));
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"virtual": {}, "anchor": {"id": "A", "x": 0, "y": -9999999999}})"), &error));
  EXPECT_TRUE(vr_layout_from_json(json::parse(R"({"virtual": {}, "anchor": {"id": "A", "x": -65535, "y": 65535}})"), &error));
  EXPECT_FALSE(vr_layout_from_json(json::parse(R"({"virtual": {}, "boot": 7})"), &error));
  EXPECT_EQ(vr_layout_from_json(json::parse(R"({"virtual": {}, "boot": "abc-1"})"), &error)->boot, "abc-1");
}

TEST_F(FrametopVrLayout, AWriteAndItsRollbackStayWithinTheirBudget) {
  // Each KScreen query takes 3 s (or stops at its deadline), and the desktop ignores the write: the
  // check and the rollback end within vr_write_budget, so the POST's answer gets back in time.
  std::chrono::steady_clock::time_point clock {std::chrono::hours {1}};
  auto manager = make();
  manager.set_clock([&] {
    return clock;
  });
  manager.set_pause([&](std::chrono::milliseconds wait) {
    clock += wait;
  });
  auto lease = manager.hold();
  platform.deaf = true;
  platform.each_read = [&] {
    const auto took = std::chrono::seconds {3};
    clock = platform.until ? std::min<std::chrono::steady_clock::time_point>(clock + took, std::max(clock, *platform.until)) : clock + took;
  };
  const auto started = clock;
  EXPECT_NE(manager.set_vr_layout(layout(true)), "") << "it didn't take";
  platform.each_read = nullptr;
  EXPECT_LE(clock - started, manager_t::vr_write_budget);
}

TEST(FrametopClientHeard, ENetsOwnDisconnectIsNotTheClientHeard) {
  // The PC test: the Frame's last packet, then ENet's peer timeout 6.5 s later raises the disconnect.
  using clock_t = std::chrono::steady_clock;
  const clock_t::time_point launch {std::chrono::hours {1}};
  client_heard_t heard;
  EXPECT_FALSE(heard.last()) << "never started";
  heard.start(launch);
  heard.event(control_event_e::connected, launch + std::chrono::milliseconds {200});
  const auto last_packet = launch + std::chrono::seconds {30};
  heard.event(control_event_e::received, last_packet);
  heard.event(control_event_e::none, last_packet + std::chrono::seconds {3});
  heard.event(control_event_e::disconnected, last_packet + std::chrono::milliseconds {6500});
  EXPECT_EQ(heard.last(), last_packet);
}

TEST_F(FrametopDeskLayout, ARestoreStartsFifteenSecondsAfterTheLastPacketNotTheDisconnect) {
  // The client's last packet, ENet's disconnect 6.5 s later, then 1.2 s of teardown before the hold goes:
  // the end starts 15 s after the last packet (7.3 s after the teardown), not 15 s after the disconnect.
  std::chrono::steady_clock::time_point clock {std::chrono::hours {1}};
  auto manager = make();
  manager.set_clock([&] {
    return clock;
  });
  client_heard_t heard;
  heard.start(clock);
  auto lease = manager.hold();
  vr_layout();
  clock += std::chrono::seconds {20};
  heard.event(control_event_e::received, clock);  // its last packet
  clock += std::chrono::milliseconds {6500};
  heard.event(control_event_e::disconnected, clock);  // ENet's peer timeout
  clock += std::chrono::milliseconds {1200};  // the teardown
  manager.stream_ends(manager_t::end_e::ambiguous, heard.last());
  lease.reset();
  ASSERT_EQ(timers.pending.size(), 1u);
  EXPECT_EQ(timers.pending[0].first, std::chrono::milliseconds {15000 - 6500 - 1200});
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
}

// --- A stream started over, and the PC's state while a write is under way (council round 4) ---

TEST_F(FrametopDeskLayout, TheOnlyVirtualMonitorsStreamStartedOverKeepsTheSession) {
  // Frametop's only stream, a virtual monitor's, starts over (a resize, a reroute to a direct address):
  // ft-stream says no "Disconnect Monitor" then, so its end waits the grace, and the launch a second later
  // carries the session on: no desk restore, its monitor kept for it to reclaim.
  auto manager = make();
  auto lease = manager.hold(nullptr, "frametop-pc-2");
  virtual_monitor("Virtual-1");
  vr_layout();
  manager.stream_ends(manager_t::end_e::ambiguous, std::nullopt, lease);
  lease.reset();
  timers.run_within(std::chrono::seconds {1});  // the restart takes a second
  lease = manager.hold(nullptr, "frametop-pc-2");
  ASSERT_TRUE(lease);
  timers.run_all();
  EXPECT_EQ(releases, 0) << "nothing released";
  EXPECT_EQ(virtual_monitors, (std::vector<std::string> {"Virtual-1"}));
  EXPECT_FALSE(desk_is_back());
  EXPECT_TRUE(manager.session_owns_virtual_monitors());
  EXPECT_TRUE(flag_on_disk());
}

TEST_F(FrametopDeskLayout, AnOlderFramesDisconnectOnARestartWaitsForItsRelaunch) {
  // An ft-stream from before said "Disconnect Monitor" on every exit, a restart's too: the session's end
  // waits a short relaunch window before it puts anything back, so the same client's launch a second
  // later carries the session on, its monitor kept. With no launch, the desk comes back after it.
  auto manager = make();
  auto lease = manager.hold(nullptr, "frametop-pc-2");
  virtual_monitor("Virtual-1");
  vr_layout();
  EXPECT_TRUE(manager.let_go("frametop-pc-2"));
  manager.stream_ends(manager_t::end_e::ambiguous, std::nullopt, lease);
  lease.reset();
  timers.run_within(std::chrono::seconds {1});
  EXPECT_FALSE(desk_is_back()) << "not at once";
  EXPECT_EQ(releases, 0);
  lease = manager.hold(nullptr, "frametop-pc-2");  // its relaunch
  ASSERT_TRUE(lease);
  timers.run_all();
  EXPECT_EQ(releases, 0) << "the session carried on";
  EXPECT_EQ(virtual_monitors, (std::vector<std::string> {"Virtual-1"}));
  EXPECT_FALSE(desk_is_back());
  EXPECT_TRUE(manager.let_go("frametop-pc-2"));  // its goodbye after its teardown, no launch after
  manager.stream_ends(manager_t::end_e::ambiguous, std::nullopt, lease);
  lease.reset();
  ASSERT_FALSE(timers.pending.empty());
  EXPECT_LE(timers.pending.back().first, std::chrono::seconds {5}) << "well inside the grace";
  timers.run_all();
  EXPECT_TRUE(desk_is_back());
  EXPECT_TRUE(virtual_monitors.empty());
}

TEST_F(FrametopVrLayout, AGetDuringASlowWriteAnswersAtOnce) {
  // A VR write holds the manager through its readback (KScreen slow after an output goes off: seconds).
  // Frametop's GET meanwhile (a glow, the headset back on) gets the state as it was last read, at once,
  // instead of waiting out the write; once the write is done it's read afresh.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold(nullptr, "frametop-pc-2");
  const auto before = manager.state();  // Frametop's GET for the sizes, before its POST
  std::promise<void> reading, go;
  auto gate = go.get_future().share();
  std::atomic<bool> first {true};
  platform.each_read = [&] {
    if (!first.exchange(false)) return;
    reading.set_value();
    gate.wait();  // the write's read, in KScreen's hands
  };
  std::thread post([&] {
    (void) manager.set_vr_layout(layout());
  });
  reading.get_future().wait();
  auto get = std::async(std::launch::async, [&] {
    return manager.state();
  });
  const bool prompt = get.wait_for(std::chrono::seconds {2}) == std::future_status::ready;
  go.set_value();
  post.join();
  const auto during = get.get();
  platform.each_read = nullptr;
  EXPECT_TRUE(prompt) << "the GET waited for the write";
  EXPECT_EQ(during["monitors"], before["monitors"]) << "as last read";
  EXPECT_EQ(during.value("snapshot", false), true) << "and says so";
  EXPECT_EQ(manager.state().value("snapshot", false), false) << "after the write: read afresh";
}

TEST_F(FrametopVrLayout, TheCompositionReadsTheMonitorsWithoutTheManagersLock) {
  // A Remote Monitor's composition asks for the VR layout in force each time; KScreen's query (seconds
  // when it's slow) goes without the manager's lock, so a stream's hold or state doesn't wait behind it.
  auto manager = make();
  ASSERT_EQ(manager.set_plan(controlled()), "");
  auto lease = manager.hold(nullptr, "frametop-pc-2");
  ASSERT_EQ(manager.set_vr_layout(layout()), "");
  std::future<bool> other;
  bool unlocked = false;
  platform.each_read = [&] {
    if (other.valid()) return;
    other = std::async(std::launch::async, [&] {
      return manager.session_owns_virtual_monitors();
    });
    unlocked = other.wait_for(std::chrono::seconds {1}) == std::future_status::ready;
  };
  const auto composed = manager.vr_layout_in_force();
  platform.each_read = nullptr;
  if (other.valid()) other.wait();
  ASSERT_TRUE(composed);
  EXPECT_TRUE(unlocked) << "KScreen's query held the manager's lock";
  EXPECT_EQ(composed->virtual_monitors.count("frametop-pc-2"), 1u);
}

// --- A KDE desktop with no real monitor (council round 4, K2) ---

TEST_F(FrametopVrLayout, ADeskWithNoRealMonitorIsRecordedAndKeptThroughARestart) {
  // A PC read fine whose desktop has only virtual outputs: its desk is recorded as one with no real
  // monitor (not refused as unreadable), the flag set; a restart keeps it as that, not as unknown.
  platform.now.monitors.clear();
  {
    auto manager = make();
    std::string refused;
    auto lease = manager.hold(&refused, "frametop-pc-2");
    ASSERT_TRUE(lease) << refused;
    EXPECT_TRUE(flag_on_disk());
    EXPECT_EQ((*store.state)["desk_layout"], json::array()) << "recorded: no real monitor";
    EXPECT_EQ((*store.state)["desk_no_real_monitor"], true) << "said so: [] alone is no record (AFlagWithoutARecordPutsNothingHalfBack)";
    EXPECT_EQ(manager.state()["desk"], json::array());
    new std::shared_ptr<void>(std::move(lease));  // the run dies with it held
  }
  auto manager = make();
  manager.start();
  EXPECT_EQ((*store.state).value("desk_unknown", true), false) << "a desk with no real monitor, not an unreadable one";
  EXPECT_FALSE(flag_on_disk()) << "put back (nothing to write) and let go";
  std::string refused;
  auto lease = manager.hold(&refused, "frametop-pc-2");
  EXPECT_TRUE(lease) << refused;
}

TEST_F(FrametopVrLayout, ADeskThatCantBeReadIsStillRefusedForARetry) {
  platform.now.monitors.clear();
  platform.readable = false;
  auto manager = make();
  std::string refused;
  EXPECT_FALSE(manager.hold(&refused, "frametop-pc-2"));
  EXPECT_FALSE(refused.empty());
  EXPECT_FALSE(flag_on_disk());
}

TEST_F(FrametopVrLayout, WithNoRealMonitorAVirtualOutputAnchorsTheLayout) {
  // Only virtual outputs: the layout's frame hangs off a virtual monitor it places, whatever the switch.
  platform.now.monitors.clear();
  auto second = monitor("Virtual-2", true);
  second.place = {{"x", 0}, {"y", 0}};
  platform.now.virtual_outputs[0].place = {{"x", 2560}, {"y", 0}};
  platform.now.virtual_outputs.push_back(second);
  client_outputs["u3"] = "Virtual-2";
  auto manager = make();
  auto lease = manager.hold(nullptr, "frametop-pc-2");
  ASSERT_TRUE(lease);
  for (const bool on : {true, false}) {
    vr_layout_t l;
    l.real_monitors = on;
    l.virtual_monitors["frametop-pc-2"] = {0, 0};  // Virtual-1 left, Virtual-2 right of it
    l.virtual_monitors["frametop-pc-3"] = {2560, 0};
    l.clients["frametop-pc-2"] = "u2";
    l.clients["frametop-pc-3"] = "u3";
    ASSERT_EQ(manager.set_vr_layout(l), "") << "switch " << on;
    EXPECT_EQ(at("Virtual-2")["x"].get<int>() - at("Virtual-1")["x"].get<int>(), 2560) << "switch " << on;
    EXPECT_EQ(at("Virtual-2")["y"], at("Virtual-1")["y"]);
    EXPECT_TRUE(manager.vr_layout_in_force()) << "the composition places them too";
    // back to the other way round for the next pass
    platform.get("Virtual-1").place = {{"x", 2560}, {"y", 0}};
    platform.get("Virtual-2").place = {{"x", 0}, {"y", 0}};
  }
}
