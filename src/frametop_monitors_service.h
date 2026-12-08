/**
 * @file src/frametop_monitors_service.h
 * @brief The host's one Frametop monitor plan (frametop_monitors::manager_t), on this
 *        platform's monitors, kept in frametop_monitors.json beside the state files.
 */
#pragma once

#include "src/frametop_monitors.h"

#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>

namespace platf {
  /// This platform's monitors (Windows, Hyprland, KDE Plasma); nullptr where there is no way
  /// to change them.
  std::unique_ptr<frametop_monitors::platform_t> make_frametop_monitors();
}  // namespace platf

namespace frametop_monitors::service {
  /// At startup: reads the saved state now, and if a previous run left something to put back,
  /// does that on its own thread (off the listeners' startup), trying again for a while if the
  /// desktop isn't there yet. Frametop's launches are refused until it's done.
  void start();

  /// At a clean shutdown, after the streams: every monitor back as it was (KDE and Windows keep
  /// what was applied after Vibepollo exits).
  void stop();

  /// Why a Frametop launch can't start now (manager_t::launch_refusal), "" if it can; asked
  /// before the stream lifecycle gate, for Frametop's clients only.
  std::string launch_refusal();

  /// Whether `client_name`'s virtual monitor belongs to a live (or ending) Frametop session:
  /// then only the session's end releases it ("Disconnect Monitor" and the Web UI only stop it).
  bool session_owns_virtual_monitor(const std::string &client_name);

  /// A Frametop stream's hold on the plan, for paired client `client_name`; nullptr where monitors can't
  /// be changed, or with *refused when its connect couldn't make the desk layout safe (the launch is refused).
  std::shared_ptr<void> hold(const std::string &client_name, std::string *refused = nullptr);

  /// A Remote Monitor stream's hold, for a client Frametop paired (is_frametop_client) where this
  /// owns the desk layout (KDE Plasma); nullptr for any other, so stock Resume is as it was.
  std::shared_ptr<void> hold_virtual_monitor(const std::string &client_name, std::string *refused = nullptr);

  /// What the host does at a Frametop session's end (manager_t::host_t), set by nvhttp before
  /// its listeners start.
  void set_host(manager_t::host_t host);

  /// A stream holding the plan ends (its teardown, before its `hold` goes): manager_t::stream_ends.
  void stream_ends(manager_t::end_e how, std::optional<std::chrono::steady_clock::time_point> last_activity,
                   const std::shared_ptr<void> &hold);

  /// A client's "Disconnect Monitor" was done (manager_t::let_go): true when it's Frametop's
  /// (is_frametop_client) and Frametop is going, so the session's end releases its virtual monitor (the
  /// desk layout back now if none of its streams is left); false when it isn't Frametop's, or only that
  /// client goes while another of Frametop's streams goes on (release its monitor as for any client).
  bool disconnected_monitor(const std::string &client_name);

  /// What a stream of the existing display `id` does with the plan (hold_after without one).
  manager_t::display_use_e display_use(const std::string &id);

  /// GET /api/frametop/monitors: {"status": true, "backend", "monitors": [...], ...}, or
  /// {"status": false, "error"} where monitors can't be changed.
  nlohmann::json state();

  /// POST /api/frametop/monitors: "" when the plan was taken, else why not (busy_prefix first when
  /// the desktop's write boundary stayed busy: nothing changed).
  std::string set_plan(const nlohmann::json &body);

  /// POST /api/frametop/layout: Frametop's VR layout (frametop_vr_layout.h), its virtual monitors'
  /// paired clients looked up first. "" when taken, with *taken "written", "pending" (for the next
  /// connect) or "stale" (older than one taken); else why not (and it's not kept).
  std::string set_vr_layout(const nlohmann::json &body, std::string *taken = nullptr);

  /// How set_plan's and set_vr_layout's answers start when the desktop was busy the whole time
  /// (nothing changed, nothing kept): the route answers 503, and Frametop asks again.
  inline constexpr std::string_view busy_prefix = manager_t::busy;

  /// The Remote Monitor composition with Frametop's VR layout in force (with_vr_layout); as
  /// composed while it isn't, or where there's no manager.
  std::vector<remote_display_topology::node_t> composed_with_vr_layout(const std::vector<remote_display_topology::node_t> &nodes);
}  // namespace frametop_monitors::service
