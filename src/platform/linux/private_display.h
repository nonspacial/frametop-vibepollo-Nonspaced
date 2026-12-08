/**
 * @file src/platform/linux/private_display.h
 * @brief Linux private-streaming-display lifecycle managed through KScreen.
 */
#pragma once

#include "src/remote_display_topology.h"
#include "src/display_target_lease.h"

#include <chrono>
#include <display_device/types.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rtsp_stream {
  struct launch_session_t;
}

namespace platf::linux_private_display {
  struct prepare_result_t {
    bool requested {false};
    bool active {false};
    std::string output_name;
    std::string error;
  };

  /**
   * Fence process shutdown from compositor and connector mutation. The
   * request operation is a single lock-free atomic store and is safe from the
   * synchronous Linux signal-wait path before teardown begins.
   */
  void request_process_shutdown_preserve() noexcept;
  bool process_shutdown_preserve_requested() noexcept;

  /** Disable unowned private outputs left enabled after a compositor/service crash. */
  bool initialize();

  /** Resolve virtual-display policy and reserve an exact private output for the session. */
  prepare_result_t prepare_session(
    rtsp_stream::launch_session_t &session,
    bool no_active_sessions,
    bool allow_display_changes
  );

  /** Apply resolution, refresh, HDR, scale, primary-output, and layout policy. */
  bool apply_session(rtsp_stream::launch_session_t &session);
  /** Publish verified current HDR/readiness state after a composed apply. */
  bool publish_current_session_state(rtsp_stream::launch_session_t &session);

  /** Reserve or reclaim the stable private connector owned by a paired client. */
  bool remote_create_or_reclaim(
    const std::string &client_uuid,
    const remote_display_topology::mode_t &mode
  );

  /** Downgrade requested mode features not supported by the reserved output. */
  void remote_resolve_mode(
    const std::string &client_uuid,
    remote_display_topology::mode_t &mode
  );

  /** Desktop scale the topology writer will give each client's reserved output at its mode, from one KScreen query. */
  std::unordered_map<std::string, double> remote_resolve_layout_scales(
    const std::vector<std::pair<std::string, remote_display_topology::mode_t>> &clients
  );

  /** Atomically apply the coordinator's complete physical/client desktop graph. */
  bool remote_apply_composed_topology(
    const std::vector<remote_display_topology::node_t> &nodes
  );

  /** Verify that a client's exact connector has the requested mode and is capture-enumerated. */
  std::optional<std::string> remote_exact_capture_output(
    const std::string &client_uuid,
    const remote_display_topology::mode_t &mode
  );

  /** Release only this client's connector reservation; topology apply performs the disable. */
  bool remote_remove_owned_display(const std::string &client_uuid);

  std::optional<display_target::observation_t> observe_exact_target(const display_target::descriptor_t &target);

  /** Inspect stable ownership while constructing the Remote Monitor baseline. */
  bool is_private_output(const std::string &output_name);
  /** Identify an output backed by the managed kernel driver. */
  bool is_kernel_output(const std::string &output_name);
  std::optional<std::string> output_for_client(const std::string &client_uuid);
  /** The scale a client's output had when last seen on (kept across restarts), if any. */
  std::optional<double> retained_client_scale(const std::string &client_uuid);
  /** Whose desktop session this is ("UID:ROLE"): the saved display snapshot's owner, which Frametop's
   *  desk layout record is bound to as well. */
  std::string session_owner();

  /** Queue topology restoration through the session helper; true means accepted. */
  bool revert();

  /** Queue restoration and forget cached state only after successful completion. */
  bool reset_persistence();

  struct termination_result_t {
    bool topology_restored {false};
    bool virtual_displays_removed {false};
    bool physical_display_recovered {false};
  };

  /** Synchronously restore when possible and disconnect every managed kernel output, overriding owners. */
  termination_result_t terminate_all();

  /** Generation-fenced delayed restore with a lifecycle-specific diagnostic reason. */
  void schedule_revert(std::chrono::milliseconds delay, std::string reason);
  void cancel_scheduled_revert();
  /// Frametop's desk layout is written after the display cleanup it asked for. The ticket the
  /// newest restore was submitted with (0: none yet).
  std::uint64_t last_cleanup_ticket();
  /// The ticket the start-up recovery of saved topology was submitted with (0: none queued).
  std::uint64_t recovery_ticket();
  /// Waits up to `timeout` for the restore submitted as `ticket` to have run or been dropped
  /// (or the one that replaced it). Call without the stream lifecycle gate (restores take it).
  bool wait_cleanup(std::uint64_t ticket, std::chrono::milliseconds timeout);
  /// Frametop: whether each output is retired: gone, disconnected, off, or reserved by a client
  /// again (not Frametop's released one any more). False when KScreen can't be read.
  bool outputs_retired(const std::vector<std::string> &names);
  /// Frametop: disconnects each released managed output by name that no client reserves, once
  /// another output can be captured (as remote_remove_owned_display does). True when all are
  /// retired after. Call under the stream lifecycle gate.
  bool retire_released_outputs(const std::vector<std::string> &names);

  /** Drain standalone restoration or cancel pending machine-host work before teardown. */
  void shutdown_restore_worker(bool drain);

  /** Runtime capability/readiness and Web UI display enumeration. */
  bool capable();
  bool ready();
  bool hdr_capable();
  /** Detect an HDR-capable private kernel connector without requiring KScreen state. */
  bool kernel_hdr_pool_available();
  bool kernel_pool_available();
  std::vector<std::string> private_output_names();
  /** Count configured outputs actually provisioned by the managed kernel pool. */
  std::size_t client_output_capacity();
  std::optional<display_device::EnumeratedDeviceList> enumerate_devices(
    display_device::DeviceEnumerationDetail detail
  );
  std::string enumerate_devices_json(display_device::DeviceEnumerationDetail detail);

  /// Frametop's monitor plan (frametop_monitors_kscreen): KScreen's configuration, and
  /// kscreen-doctor arguments applied under the same gates as every display change here
  /// (through the session broker from the machine service). "" when applied, else why not.
  std::optional<nlohmann::json> kscreen_configuration();
  /// As kscreen_configuration(), its helper's answer given up on at `deadline` (read-only).
  std::optional<nlohmann::json> kscreen_configuration(std::chrono::steady_clock::time_point deadline);
  std::string kscreen_apply(const std::vector<std::string> &arguments);
}  // namespace platf::linux_private_display
