/**
 * @file src/platform/linux/frametop_monitors_kscreen.h
 * @brief Frametop's monitor plan on KDE Plasma: the monitors from `kscreen-doctor -j`, and each
 *        change as kscreen-doctor arguments (the ones the session broker's display-apply takes).
 *
 * KScreen saves what it applies as the desktop's configuration, so the plan's journal is what
 * puts a monitor back after a crash; a reboot alone doesn't.
 */
#pragma once

#include "src/frametop_monitors.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace platf::frametop_monitors_kscreen {
  using frametop_monitors::inventory_t;
  using frametop_monitors::target_t;

  /// The connected monitors in `kscreen-doctor -j`, without the outputs `is_virtual` names
  /// (counted in other_outputs while on). nullopt when it isn't KScreen's answer.
  std::optional<inventory_t> parse_outputs(const nlohmann::json &configuration,
                                           const std::function<bool(const std::string &)> &is_virtual);

  /// kscreen-doctor arguments that make every target so, those coming on first; empty with
  /// *error when one can't be (no such output, or no mode id for the mode).
  std::vector<std::string> arguments_for(const std::vector<target_t> &targets, const nlohmann::json &configuration,
                                         std::string *error);

  /// How this reaches KScreen: kscreen-doctor directly, or through the session broker.
  struct link_t {
    virtual ~link_t() = default;
    virtual std::optional<nlohmann::json> query() = 0;
    /// As query(), giving up at `deadline`.
    virtual std::optional<nlohmann::json> query_until(std::chrono::steady_clock::time_point) {
      return query();
    }
    /// "" when applied, else why not.
    virtual std::string apply(const std::vector<std::string> &arguments) = 0;
  };

  /// How this reaches KWin's windows: the window runner (frametop_kwin_windows.h), given {"list"}
  /// or {"move", ARG...}; its answer, or nullopt when there was none.
  struct windows_link_t {
    virtual ~windows_link_t() = default;
    virtual std::optional<nlohmann::json> run(const std::vector<std::string> &arguments) = 0;
  };

  class platform_t final: public frametop_monitors::platform_t {
  public:
    /// `owner`: whose desktop session this is (private display's snapshot owner, "UID:ROLE").
    platform_t(std::unique_ptr<link_t> link, std::function<bool(const std::string &)> is_virtual,
               std::unique_ptr<windows_link_t> windows = nullptr, std::string owner = {});
    std::string backend() const override;
    std::optional<inventory_t> inventory() override;
    std::optional<inventory_t> inventory_until(std::chrono::steady_clock::time_point deadline) override;
    std::string apply(const std::vector<target_t> &targets, const inventory_t &now) override;
    /// KScreen's place is the whole of it (position, scale, rotation, priority).
    bool keeps_desk_layout() const override;
    /// The session's UID and role, as given: a desk layout record is that session's.
    std::string session_owner() const override;
    /// KWin's windows, through the window runner (none without one).
    std::optional<std::vector<frametop_monitors::window_t>> windows() override;
    /// At most frametop_kwin_windows::max_moves to a run: the script's answers, a move it can't be
    /// given counted as left; a run without an answer neither moved nor left, with the error.
    frametop_monitors::windows_moved_t move_windows(const std::vector<frametop_monitors::window_move_t> &moves) override;

  private:
    std::unique_ptr<link_t> link_;
    std::unique_ptr<windows_link_t> windows_;
    std::function<bool(const std::string &)> is_virtual_;
    std::string owner_;
  };
}  // namespace platf::frametop_monitors_kscreen
