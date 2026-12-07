/**
 * @file src/frametop_monitors_service.h
 * @brief The host's one Frametop monitor plan (frametop_monitors::manager_t), on this
 *        platform's monitors, kept in frametop_monitors.json beside the state files.
 */
#pragma once

#include "src/frametop_monitors.h"

#include <functional>
#include <memory>
#include <shared_mutex>
#include <nlohmann/json.hpp>
#include <string>

namespace platf {
  /// This platform's monitors (Windows, Hyprland, KDE Plasma); nullptr where there is no way
  /// to change them.
  std::unique_ptr<frametop_monitors::platform_t> make_frametop_monitors();
}  // namespace platf

namespace frametop_monitors::service {
  /// At startup: puts back what a previous run left changed, trying again for a while if the
  /// desktop isn't there yet.
  void start();

  /// At a clean shutdown, after the streams: every monitor back as it was (KDE and Windows keep
  /// what was applied after Vibepollo exits).
  void stop();

  /// A launch's admission (manager_t::admit), taken before the stream lifecycle gate; empty
  /// where monitors can't be changed.
  std::shared_lock<std::shared_mutex> admit();

  /// A Frametop stream's hold on the plan; nullptr where monitors can't be changed, or with
  /// *refused when its connect couldn't make the desk layout safe (the launch is refused).
  std::shared_ptr<void> hold(std::string *refused = nullptr);

  /// A Remote Monitor stream's hold, for a client Frametop paired (is_frametop_client) where this
  /// owns the desk layout (KDE Plasma); nullptr for any other, so stock Resume is as it was.
  std::shared_ptr<void> hold_virtual_monitor(const std::string &client_name, std::string *refused = nullptr);

  /// What the host does at a Frametop session's end (manager_t::host_t), set by nvhttp before
  /// its listeners start.
  void set_host(manager_t::host_t host);

  /// A stream holding the plan ends (its teardown, before its hold goes): manager_t::stream_ends.
  void stream_ends(manager_t::end_e how);

  /// A client's "Disconnect Monitor" was done: Frametop's (is_frametop_client) puts the desk
  /// layout back now if none of its streams is left (manager_t::let_go).
  void disconnected_monitor(const std::string &client_name);

  /// What a stream of the existing display `id` does with the plan (hold_after without one).
  manager_t::display_use_e display_use(const std::string &id);

  /// GET /api/frametop/monitors: {"status": true, "backend", "monitors": [...], ...}, or
  /// {"status": false, "error"} where monitors can't be changed.
  nlohmann::json state();

  /// POST /api/frametop/monitors: "" when the plan was taken, else why not.
  std::string set_plan(const nlohmann::json &body);
}  // namespace frametop_monitors::service
