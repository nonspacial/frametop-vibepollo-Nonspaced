/**
 * @file tests/unit/platform/linux/test_frametop_monitors_linux.cpp
 * @brief Frametop's monitor plan on Hyprland and KDE Plasma: what is read from each and what is
 *        sent to it.
 */
#include "../../../tests_common.h"

#include "src/platform/linux/frametop_monitors_hyprland.h"
#include "src/platform/linux/frametop_kwin_windows.h"
#include "src/platform/linux/frametop_monitors_kscreen.h"

#include <algorithm>
#include <string>
#include <vector>

namespace {
  using json = nlohmann::json;
  using frametop_monitors::target_t;
  using frametop_monitors::video_mode_t;
  namespace hypr = platf::frametop_monitors_hyprland;
  namespace kscreen = platf::frametop_monitors_kscreen;

  bool never_virtual(const std::string &) {
    return false;
  }

  json hypr_monitors() {
    return json::parse(R"([
      {"name": "eDP-2", "description": "BOE laptop panel", "width": 2560, "height": 1600, "refreshRate": 240.0,
       "x": 1536, "y": 2880, "scale": 1.25, "transform": 0, "disabled": false,
       "availableModes": ["2560x1600@240.00Hz", "2560x1600@60.00Hz", "1920x1200@59.95Hz", "bogus"]},
      {"name": "DP-1", "description": "", "width": 1920, "height": 1080, "refreshRate": 60.0,
       "x": 0, "y": 0, "scale": 1.0, "transform": 1, "disabled": true,
       "availableModes": ["1920x1080@60.00Hz", "1920x1080@144.00Hz"]},
      {"name": "HEADLESS-2", "width": 1280, "height": 720, "refreshRate": 60.0, "disabled": false},
      {"name": "FT-W1", "width": 1280, "height": 720, "refreshRate": 60.0, "disabled": false},
      {"name": "VB-1", "width": 1280, "height": 720, "refreshRate": 60.0, "disabled": false}
    ])");
  }
}  // namespace

TEST(FrametopMonitorsHyprland, ListsTheRealMonitorsAndCountsTheRest) {
  const auto now = hypr::parse_monitors(hypr_monitors(), [](const std::string &name) {
    return name == "VB-1";
  });
  ASSERT_TRUE(now);
  ASSERT_EQ(now->monitors.size(), 2u);
  EXPECT_EQ(now->other_outputs, 3);

  const auto &laptop = now->monitors[0];
  EXPECT_EQ(laptop.id, "eDP-2");
  EXPECT_EQ(laptop.name, "BOE laptop panel");
  EXPECT_TRUE(laptop.on);
  ASSERT_TRUE(laptop.mode);
  EXPECT_EQ(laptop.mode->refresh_mhz, 240000u);
  ASSERT_EQ(laptop.modes.size(), 3u);
  EXPECT_EQ(laptop.modes[2].refresh_mhz, 59950u);
  EXPECT_EQ(laptop.place["x"], 1536);
  EXPECT_EQ(laptop.place["scale"], 1.25);

  const auto &off = now->monitors[1];
  EXPECT_EQ(off.name, "DP-1");  // no description: its name
  EXPECT_FALSE(off.on);
  EXPECT_FALSE(off.mode);  // a disabled output's fields are stale
  EXPECT_TRUE(off.place.empty());
  EXPECT_EQ(off.modes.size(), 2u);  // still listed, to pick one before it comes on
  EXPECT_FALSE(laptop.sideways);
  EXPECT_TRUE(laptop.any_mode) << "Hyprland makes a custom mode for a size it doesn't list";
}

TEST(FrametopMonitorsHyprland, ListsTheScalesItsModeTakes) {
  const auto now = hypr::parse_monitors(hypr_monitors(), never_virtual);
  ASSERT_TRUE(now);
  const auto &laptop = now->monitors[0];
  ASSERT_TRUE(laptop.scale);
  EXPECT_DOUBLE_EQ(*laptop.scale, 1.25);
  ASSERT_EQ(laptop.scales.size(), 6u) << "whole-pixel sizes of 2560x1600, and what 150% and 175% fit to";
  const std::vector<double> listed {1.0, 1.25, 1.6, 200 / 120.0, 2.0, 2.5};
  for (std::size_t i = 0; i < listed.size(); ++i) EXPECT_NEAR(laptop.scales[i], listed[i], 1e-9);
  EXPECT_TRUE(now->monitors[1].scales.empty()) << "off: its scale comes with it";
}

TEST(FrametopMonitorsHyprland, APickedScaleFitsTheMode) {
  const auto now = hypr::parse_monitors(hypr_monitors(), never_virtual);
  ASSERT_TRUE(now);
  target_t t;
  t.id = "eDP-2";
  t.on = true;
  t.scale = 2.0;
  EXPECT_EQ(hypr::rule_for(t, *now).scale, "2");
  t.scale = 1.5;  // 1706.67 px wide: Hyprland would swap it
  EXPECT_EQ(hypr::rule_for(t, *now).scale, "1.6");
  t.scale = 1.75;  // the nearest 120th that gives whole pixels: 200/120, 1536x960
  EXPECT_EQ(hypr::rule_for(t, *now).scale, "1.666667");
  t.scale = 1.5;
  t.mode = video_mode_t {1920, 1200, 59950};
  EXPECT_EQ(hypr::rule_for(t, *now).scale, "1.5") << "1920x1200 takes 1.5";
}

TEST(FrametopMonitorsHyprland, AQuarterTurnIsSideways) {
  auto listed = hypr_monitors();
  listed[0]["transform"] = 3;
  const auto now = hypr::parse_monitors(listed, never_virtual);
  ASSERT_TRUE(now);
  EXPECT_TRUE(now->monitors[0].sideways);
}

TEST(FrametopMonitorsHyprland, RefusesWhatIsNotItsList) {
  EXPECT_FALSE(hypr::parse_monitors(json::object(), never_virtual));
  EXPECT_FALSE(hypr::parse_monitors(json::parse(R"([{"id": 1}])"), never_virtual));
}

TEST(FrametopMonitorsHyprland, RuleKeepsThePlaceAndSaysDisabledFalse) {
  const auto now = hypr::parse_monitors(hypr_monitors(), never_virtual);
  ASSERT_TRUE(now);
  target_t t;
  t.id = "eDP-2";
  t.on = true;
  t.mode = video_mode_t {2560, 1600, 60000};
  const auto rule = hypr::rule_for(t, *now);
  EXPECT_EQ(rule.mode, "2560x1600@60");
  EXPECT_EQ(rule.position, "1536x2880");
  EXPECT_EQ(rule.scale, "1.25");
  EXPECT_EQ(hypr::lua_rule(rule),
            "hl.monitor({output = \"eDP-2\", mode = \"2560x1600@60\", position = \"1536x2880\", scale = 1.25, "
            "transform = 0, disabled = false})");
}

TEST(FrametopMonitorsHyprland, OnAgainTakesTheSavedPlace) {
  const auto now = hypr::parse_monitors(hypr_monitors(), never_virtual);
  ASSERT_TRUE(now);
  target_t t;
  t.id = "DP-1";
  t.on = true;
  t.mode = video_mode_t {1920, 1080, 59950};
  t.place = {{"x", -1920}, {"y", 0}, {"scale", 1.0}, {"transform", 1}};
  const auto rule = hypr::rule_for(t, *now);
  EXPECT_EQ(rule.mode, "1920x1080@59.95");
  EXPECT_EQ(rule.position, "-1920x0");
  EXPECT_EQ(rule.scale, "1");
  EXPECT_EQ(rule.transform, 1);

  target_t fresh;
  fresh.id = "DP-1";
  fresh.on = true;  // no mode, no place: Hyprland picks
  const auto chosen = hypr::rule_for(fresh, *now);
  EXPECT_EQ(chosen.mode, "preferred");
  EXPECT_EQ(chosen.position, "auto");
  EXPECT_EQ(hypr::lua_rule(chosen),
            "hl.monitor({output = \"DP-1\", mode = \"preferred\", position = \"auto\", scale = \"auto\", "
            "transform = 0, disabled = false})");
}

TEST(FrametopMonitorsHyprland, OffRuleAndUnsafeWords) {
  hypr::rule_t off;
  off.output = "DP-1";
  off.on = false;
  EXPECT_EQ(hypr::lua_rule(off), "hl.monitor({output = \"DP-1\", disabled = true})");

  hypr::rule_t bad = off;
  bad.output = "DP-1\"}) os.execute(\"x";
  EXPECT_EQ(hypr::lua_rule(bad), "");
  bad.output = "-DP";
  EXPECT_FALSE(hypr::rule_is_safe(bad));

  hypr::rule_t on;
  on.output = "DP-1";
  on.mode = "1920x1080@60\"";
  EXPECT_FALSE(hypr::rule_is_safe(on));
  on.mode = "1920x1080@60.0001";
  EXPECT_FALSE(hypr::rule_is_safe(on));
  on.mode = "1920x1080@60";
  on.position = "1x2x3";
  EXPECT_FALSE(hypr::rule_is_safe(on));
  on.position = "auto";
  on.scale = "0";
  EXPECT_FALSE(hypr::rule_is_safe(on));
  on.scale = "1.5";
  on.transform = 8;
  EXPECT_FALSE(hypr::rule_is_safe(on));
  on.transform = 7;
  EXPECT_TRUE(hypr::rule_is_safe(on));
}

namespace {
  // Hyprland that takes each rule and shows it at once.
  struct fake_hypr_t: hypr::link_t {
    json monitors_now = hypr_monitors();
    std::vector<std::string> rules;

    std::optional<json> monitors() override {
      return monitors_now;
    }

    std::string apply(const hypr::rule_t &rule) override {
      rules.push_back(hypr::lua_rule(rule));
      for (auto &m : monitors_now) {
        if (m["name"] == rule.output) m["disabled"] = !rule.on;
      }
      return {};
    }
  };
}  // namespace

TEST(FrametopMonitorsHyprland, TurnsOnBeforeOff) {
  auto link = std::make_unique<fake_hypr_t>();
  auto *fake = link.get();
  hypr::platform_t platform {std::move(link), never_virtual};
  const auto now = platform.inventory();
  ASSERT_TRUE(now);
  target_t off {"eDP-2", false, std::nullopt, json::object()};
  target_t on {"DP-1", true, std::nullopt, json::object()};
  EXPECT_EQ(platform.apply({off, on}, *now), "");
  ASSERT_EQ(fake->rules.size(), 2u);
  EXPECT_NE(fake->rules[0].find("\"DP-1\""), std::string::npos);
  EXPECT_NE(fake->rules[1].find("disabled = true"), std::string::npos);
}

namespace {
  json kscreen_config() {
    return json::parse(R"({"outputs": [
      {"name": "DP-1", "connected": true, "enabled": true, "priority": 1, "currentModeId": "3",
       "pos": {"x": 0, "y": 0}, "scale": 1.5, "rotation": 1,
       "modes": [{"id": "3", "size": {"width": 3840, "height": 2160}, "refreshRate": 59.997},
                 {"id": "4", "size": {"width": 3840, "height": 2160}, "refreshRate": 30.0},
                 {"id": "5", "size": {"width": 1920, "height": 1080}, "refreshRate": 60.0}]},
      {"name": "HDMI-A-1", "connected": true, "enabled": false, "priority": 0,
       "modes": [{"id": "1", "size": {"width": 1920, "height": 1080}, "refreshRate": 60.0}]},
      {"name": "DP-2", "connected": false, "enabled": false},
      {"name": "Virtual-1", "connected": true, "enabled": true, "priority": 2, "modes": []}
    ]})");
  }
}  // namespace

TEST(FrametopMonitorsKScreen, ListsConnectedMonitors) {
  const auto now = kscreen::parse_outputs(kscreen_config(), [](const std::string &name) {
    return name == "Virtual-1";
  });
  ASSERT_TRUE(now);
  ASSERT_EQ(now->monitors.size(), 2u);
  EXPECT_EQ(now->other_outputs, 1);
  const auto &main = now->monitors[0];
  EXPECT_TRUE(main.primary);
  ASSERT_TRUE(main.mode);
  EXPECT_EQ(main.mode->refresh_mhz, 59997u);
  EXPECT_EQ(main.modes.size(), 3u);
  EXPECT_EQ(main.place["priority"], 1);
  EXPECT_FALSE(now->monitors[1].on);
  EXPECT_FALSE(now->monitors[1].primary);
  EXPECT_FALSE(main.sideways) << "rotation 1 is none";
  auto turned = kscreen_config();
  turned["outputs"][0]["rotation"] = 8;
  EXPECT_TRUE(kscreen::parse_outputs(turned, never_virtual)->monitors[0].sideways);
  EXPECT_FALSE(kscreen::parse_outputs(json::array(), never_virtual));
}

TEST(FrametopMonitorsKScreen, AVirtualOutputIsListedApartForTheVrLayout) {
  auto config = kscreen_config();
  config["outputs"][3]["pos"] = {{"x", 5120}, {"y", 0}};
  config["outputs"][3]["scale"] = 1.7;
  const auto now = kscreen::parse_outputs(config, [](const std::string &name) {
    return name == "Virtual-1";
  });
  ASSERT_TRUE(now);
  EXPECT_EQ(now->monitors.size(), 2u) << "not one of the monitors";
  ASSERT_EQ(now->virtual_outputs.size(), 1u);
  const auto &v = now->virtual_outputs[0];
  EXPECT_EQ(v.id, "Virtual-1");
  EXPECT_TRUE(v.on);
  EXPECT_EQ(v.place["x"], 5120) << "its place, for Frametop's VR layout";
  ASSERT_TRUE(v.scale);
  EXPECT_DOUBLE_EQ(*v.scale, 1.7);
  // Placed by a target of its own, as a real monitor is (kscreen-doctor's position).
  std::string error;
  EXPECT_EQ(kscreen::arguments_for({{"Virtual-1", true, std::nullopt, {{"x", 2886}, {"y", 0}}}}, config, &error),
            (std::vector<std::string> {"output.Virtual-1.enable", "output.Virtual-1.position.2886,0"}));
}

TEST(FrametopMonitorsKScreen, ArgumentsPickTheModeIdAndPutOnFirst) {
  target_t off {"DP-1", false, std::nullopt, json::object()};
  target_t on {"HDMI-A-1", true, video_mode_t {1920, 1080, 60000}, json::object()};
  target_t back {"DP-1", true, video_mode_t {3840, 2160, 60000},
                 {{"x", 0}, {"y", 0}, {"scale", 1.5}, {"rotation", 2}, {"priority", 1}}};
  std::string error;
  EXPECT_EQ(kscreen::arguments_for({off, on}, kscreen_config(), &error),
            (std::vector<std::string> {"output.HDMI-A-1.enable", "output.HDMI-A-1.mode.1", "output.DP-1.disable"}));
  EXPECT_EQ(kscreen::arguments_for({back}, kscreen_config(), &error),
            (std::vector<std::string> {"output.DP-1.enable", "output.DP-1.mode.3", "output.DP-1.position.0,0",
                                       "output.DP-1.scale.1.5", "output.DP-1.rotation.left", "output.DP-1.priority.1"}));
}

TEST(FrametopMonitorsKScreen, APickedScaleIsSentOverThePlaces) {
  target_t back {"DP-1", true, std::nullopt, {{"x", 0}, {"y", 0}, {"scale", 1.5}}, 1.25};
  std::string error;
  EXPECT_EQ(kscreen::arguments_for({back}, kscreen_config(), &error),
            (std::vector<std::string> {"output.DP-1.enable", "output.DP-1.position.0,0", "output.DP-1.scale.1.25"}));
  const auto now = kscreen::parse_outputs(kscreen_config(), never_virtual);
  ASSERT_TRUE(now);
  EXPECT_FALSE(now->monitors[0].scales.empty());
}

TEST(FrametopMonitorsKScreen, ArgumentsRefuseWhatIsNotThere) {
  std::string error;
  target_t missing {"DP-9", false, std::nullopt, json::object()};
  EXPECT_TRUE(kscreen::arguments_for({missing}, kscreen_config(), &error).empty());
  EXPECT_NE(error.find("DP-9"), std::string::npos);
  target_t no_mode {"HDMI-A-1", true, video_mode_t {800, 600, 60000}, json::object()};
  EXPECT_TRUE(kscreen::arguments_for({no_mode}, kscreen_config(), &error).empty());
  EXPECT_TRUE(kscreen::arguments_for({missing}, json::object(), &error).empty());
}

TEST(FrametopMonitorsKScreen, ItsDeskRecordIsItsSessionsOwners) {
  EXPECT_EQ(kscreen::platform_t(nullptr, never_virtual, nullptr, "1000:desktop").session_owner(), "1000:desktop");
}

TEST(FrametopMonitorsKScreen, OwnsTheDeskLayoutAndWritesItsWholePlace) {
  EXPECT_TRUE(kscreen::platform_t(nullptr, never_virtual).keeps_desk_layout());
  EXPECT_FALSE(hypr::platform_t(nullptr, never_virtual).keeps_desk_layout()) << "Hyprland's grace is the plan's own";
  // A desk layout target: the place recorded from kscreen-doctor -j, written whole.
  const auto now = kscreen::parse_outputs(kscreen_config(), never_virtual);
  ASSERT_TRUE(now);
  const auto &was = now->monitors[0];
  std::string error;
  const auto arguments = kscreen::arguments_for({{was.id, true, was.mode, was.place, was.scale}}, kscreen_config(), &error);
  ASSERT_FALSE(arguments.empty()) << error;
  const auto has = [&](const std::string &a) {
    return std::find(arguments.begin(), arguments.end(), a) != arguments.end();
  };
  EXPECT_TRUE(has("output." + was.id + ".position." + std::to_string(was.place["x"].get<int>()) + "," + std::to_string(was.place["y"].get<int>())));
  EXPECT_TRUE(has("output." + was.id + ".priority.1"));
  EXPECT_TRUE(std::any_of(arguments.begin(), arguments.end(), [&](const std::string &a) {
    return a.starts_with("output." + was.id + ".scale.");
  }));
}

// --- #25: KWin's windows, through the window runner ---

namespace {
  namespace kw = frametop_kwin_windows;
  using frametop_monitors::window_move_t;
  using frametop_monitors::window_t;

  const std::string id1 = "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}";
  const std::string id2 = "{f00dcafe-0000-4000-8000-123456789abc}";

  // The window runner as the platform reaches it: each request, and the answer it gives.
  struct fake_runner_t: kscreen::windows_link_t {
    std::vector<std::vector<std::string>> asked;
    std::function<std::optional<json>(const std::vector<std::string> &)> answer;

    std::optional<json> run(const std::vector<std::string> &arguments) override {
      asked.push_back(arguments);
      return answer ? answer(arguments) : std::nullopt;
    }
  };

  // The platform with a fake runner; *runner stays the platform's.
  kscreen::platform_t kde(fake_runner_t **runner) {
    auto owned = std::make_unique<fake_runner_t>();
    *runner = owned.get();
    return kscreen::platform_t(nullptr, never_virtual, std::move(owned));
  }
}  // namespace

TEST(FrametopKWinWindows, TheWindowsAreReadFromTheScriptsAnswer) {
  fake_runner_t *r = nullptr;
  auto platform = kde(&r);
  auto &runner = *r;
  runner.answer = [](const std::vector<std::string> &) {
    return json {{"windows", {{{"id", id1}, {"output", "DP-2"}, {"x", 200}, {"y", 100}, {"width", 1000}, {"height", 700}},
                              {{"id", "not-an-id"}, {"output", "DP-2"}, {"x", 0}, {"y", 0}, {"width", 10}, {"height", 10}},
                              {{"id", id2}, {"output", "HDMI-A-1"}, {"x", -5}, {"y", 0}, {"width", 0}, {"height", 10}}}},
                 {"moved", json::array()},
                 {"skipped", json::array()}};
  };
  const auto windows = platform.windows();
  ASSERT_TRUE(windows);
  ASSERT_EQ(windows->size(), 1u) << "a window without a KWin id or without a size is left out";
  EXPECT_TRUE(same_place((*windows)[0], window_t {id1, "DP-2", 200, 100, 1000, 700}));
  EXPECT_EQ(runner.asked, (std::vector<std::vector<std::string>> {{"list"}}));
  runner.answer = [](const std::vector<std::string> &) {
    return json {{"focused", true}, {"windows", json::array()}};  // not the script's answer
  };
  EXPECT_FALSE(platform.windows());
  runner.answer = nullptr;  // no answer (KWin, the broker or the runner not there)
  EXPECT_FALSE(platform.windows());
  EXPECT_FALSE(kscreen::platform_t(nullptr, never_virtual).windows()) << "no runner: no windows";
}

TEST(FrametopKWinWindows, AMoveIsOneCheckedWordEachWay) {
  const window_move_t move {{id1, "HDMI-A-1", 200, 100, 1000, 700}, {id1, "DP-2", -20, 30, 1000, 700}};
  const auto word = kw::move_argument(move);
  EXPECT_EQ(word, id1 + "|HDMI-A-1|200|100|1000|700|DP-2|-20|30|1000|700|0|0|0");
  const auto back = kw::parse_move(word);
  ASSERT_TRUE(back);
  EXPECT_TRUE(same_place(back->from, move.from));
  EXPECT_TRUE(same_place(back->to, move.to));
  // Each part of its state travels, for the script's own check.
  auto state = move;
  state.from.full_screen = true, state.from.maximize = 2, state.from.tiled = true;
  EXPECT_EQ(kw::move_argument(state), id1 + "|HDMI-A-1|200|100|1000|700|DP-2|-20|30|1000|700|1|2|1");
  const auto state_back = kw::parse_move(kw::move_argument(state));
  ASSERT_TRUE(state_back);
  EXPECT_TRUE(same_place(state_back->from, state.from));
  state.from.maximize = 4;
  EXPECT_EQ(kw::move_argument(state), "") << "not a maximise mode";
  // Nothing but an id, connector names and integers is carried, on either side.
  EXPECT_EQ(kw::move_argument({{id1, "DP-2'+x", 0, 0, 1, 1}, {id1, "DP-2", 0, 0, 1, 1}}), "");
  EXPECT_EQ(kw::move_argument({{id1, "DP-2", 0, 0, 1, 1}, {id2, "DP-2", 0, 0, 1, 1}}), "") << "not the same window";
  // Each case has every field, so it's refused for its own reason.
  const std::string good = "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1|0|0|0";
  ASSERT_TRUE(kw::parse_move(good)) << "the base the cases below each change one thing of";
  for (const auto *bad : {"{x}|DP-2|0|0|1|1|DP-2|0|0|1|1|0|0|0",  // not KWin's id
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP 2|0|0|1|1|0|0|0",  // not a connector
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|0|0|0|0",  // no height
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0x1|0|1|1|DP-2|0|0|1|1|0|0|0",  // not a number
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1|2|0|0",  // full-screen 2
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1|0|4|0",  // maximise mode 4
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1|0|0|x"}) {  // tiled x
    EXPECT_FALSE(kw::parse_move(bad)) << bad;
  }
  // Missing or extra fields.
  for (const auto *bad : {"{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1|0|0",
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1|0|0|0|",
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1|0|0|0|0",
                          "{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}|DP-2|0|0|1|1|DP-2|0|0|1|1"}) {
    EXPECT_FALSE(kw::parse_move(bad)) << bad;
  }
  // The script gets them as JSON data, in ASCII.
  const auto script = kw::script(std::vector<window_move_t> {move}, ":1.42");
  EXPECT_NE(script.find("\"to\":{\"full_screen\":false,\"height\":700,\"maximize\":0,\"output\":\"DP-2\",\"tiled\":false,\"width\":1000,\"x\":-20,\"y\":30}"), std::string::npos);
  EXPECT_NE(script.find("callDBus(\":1.42\","), std::string::npos);
  EXPECT_NE(kw::script(std::nullopt, ":1.42").find("var request={};"), std::string::npos) << "a list";
}

TEST(FrametopKWinWindows, MovesGoInRunsOfAtMost32AndSayWhatWasntMoved) {
  fake_runner_t *r = nullptr;
  auto platform = kde(&r);
  auto &runner = *r;
  const std::string not_where_read = "{00000027-0000-4000-8000-000000000000}";  // window 39
  runner.answer = [&](const std::vector<std::string> &arguments) {
    json moved = json::array(), skipped = json::array();
    for (std::size_t i = 1; i < arguments.size(); ++i) {
      const auto id = arguments[i].substr(0, 38);
      (id == not_where_read ? skipped : moved).push_back(id);
    }
    return json {{"windows", json::array()}, {"moved", moved}, {"skipped", skipped}};
  };
  std::vector<window_move_t> moves;
  for (int i = 0; i < 40; ++i) {
    char id[40];
    std::snprintf(id, sizeof id, "{%08x-0000-4000-8000-000000000000}", i);
    moves.push_back({{id, "HDMI-A-1", i, 0, 100, 100}, {id, "DP-2", 0, i, 100, 100}});
  }
  moves.push_back({{id1, "HDMI-A-1", 0, 0, 100, 100}, {id1, "DP;2", 0, 0, 100, 100}});  // never sent
  const auto done = platform.move_windows(moves);
  ASSERT_EQ(runner.asked.size(), 2u);
  EXPECT_EQ(runner.asked[0].size(), 33u);
  EXPECT_EQ(runner.asked[0][0], "move");
  EXPECT_EQ(runner.asked[1].size(), 9u);
  EXPECT_EQ(done.moved.size(), 39u);
  EXPECT_EQ(done.skipped, (std::vector<std::string> {id1, not_where_read})) << "never sent, then left by the script";
  EXPECT_EQ(done.error, "");
  runner.answer = [](const std::vector<std::string> &arguments) {
    json moved = json::array();
    for (std::size_t i = 1; i < arguments.size(); ++i) moved.push_back(arguments[i].substr(0, 38));
    return json {{"windows", json::array()}, {"moved", moved}, {"skipped", json::array()}};
  };
  EXPECT_EQ(platform.move_windows({moves[0]}).moved.size(), 1u);
  runner.answer = nullptr;  // no answer: neither moved nor left
  const auto unanswered = platform.move_windows({moves[0]});
  EXPECT_TRUE(unanswered.moved.empty() && unanswered.skipped.empty());
  EXPECT_NE(unanswered.error, "");
  EXPECT_NE(kscreen::platform_t(nullptr, never_virtual).move_windows({moves[0]}).error, "");
}

TEST(FrametopKWinWindows, AReadWithADeadlineGivesKScreensQueryThatDeadline) {
  // The windows' wait passes its deadline to the query itself.
  struct link_t: kscreen::link_t {
    std::vector<std::optional<std::chrono::steady_clock::time_point>> asked;

    std::optional<json> query() override {
      asked.push_back(std::nullopt);
      return json {{"outputs", json::array()}};
    }

    std::optional<json> query_until(std::chrono::steady_clock::time_point deadline) override {
      asked.push_back(deadline);
      return json {{"outputs", json::array()}};
    }

    std::string apply(const std::vector<std::string> &) override {
      return {};
    }
  };

  auto owned = std::make_unique<link_t>();
  auto *link = owned.get();
  kscreen::platform_t platform(std::move(owned), never_virtual);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds {2750};
  EXPECT_TRUE(platform.inventory_until(deadline));
  EXPECT_TRUE(platform.inventory());
  ASSERT_EQ(link->asked.size(), 2u);
  EXPECT_EQ(link->asked[0], deadline);
  EXPECT_FALSE(link->asked[1]);
}
