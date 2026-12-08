/**
 * @file src/frametop_monitors_service.cpp
 * @brief The host's one Frametop monitor plan (see the header).
 */
#include "frametop_monitors_service.h"

#include "src/config.h"
#include "src/logging.h"
#include "src/state_storage.h"

#include <boost/property_tree/ptree.hpp>  // state_storage overloads on it

#include <chrono>
#include <filesystem>
#include <mutex>
#include <thread>

namespace frametop_monitors::service {
  namespace {
    using namespace std::literals;

    class file_store_t final: public store_t {
    public:
      bool keeps_desk_layout = false;  // the platform's: only then may the file hold a desk layout

      loaded_t load() override {
        nlohmann::json tree;
        const auto result = statefile::load_json(path(), tree);
        if (result == statefile::json_load_result_e::loaded && tree.is_object()) return {tree};
        if (result == statefile::json_load_result_e::missing) return {};
        std::error_code ec;
        if (keeps_desk_layout) {
          // The next save writes over it: keep a copy (a desk layout in it is put back by hand).
          std::filesystem::copy_file(path(), path() + ".unreadable", std::filesystem::copy_options::overwrite_existing, ec);
        }
        BOOST_LOG(warning) << "Frametop monitors: couldn't read " << path() << (keeps_desk_layout && !ec ? " (kept as .unreadable)" : "")
                           << ": started without a saved plan" << (keeps_desk_layout ? " or desk layout" : "");
        return {std::nullopt, true};
      }

      bool save(const nlohmann::json &state) override {
        try {
          statefile::write_json_atomic(path(), state);
          return true;
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "Frametop monitors: couldn't save " << path() << ": " << e.what();
          return false;
        }
      }

    private:
      static std::string path() {
        // Beside this instance's own state (as frametop_windows.json): two instances of one user
        // share the folder of vibeshine_state but not their plans.
        const std::filesystem::path state = config::nvhttp.file_state;
        return ((state.has_parent_path() ? state.parent_path() : std::filesystem::path {"."}) / "frametop_monitors.json").string();
      }
    };

    // Each wait is its own sleeping thread: a few a day, and the manager ignores stale ones.
    void schedule(std::chrono::milliseconds after, std::function<void()> run) {
      std::thread([after, run = std::move(run)] {
        std::this_thread::sleep_for(after);
        run();
      }).detach();
    }

    void log(const std::string &line) {
      BOOST_LOG(info) << "Frametop monitors: " << line;
    }

    // What the host does at a session's end (nvhttp's, set before its listeners start).
    std::mutex host_mutex;
    manager_t::host_t host_hooks;

    manager_t::host_t current_host() {
      std::lock_guard lock {host_mutex};
      return host_hooks;
    }

    struct service_t {
      std::unique_ptr<platform_t> platform;
      file_store_t store;
      std::unique_ptr<manager_t> manager;
    };

    // Never destroyed: holds and timers may outlive static destruction at exit.
    service_t *instance() {
      static service_t *const service = [] {
        auto *s = new service_t;
        s->platform = platf::make_frametop_monitors();
        if (s->platform) {
          s->store.keeps_desk_layout = s->platform->keeps_desk_layout();
          // A session's end, on this host (nvhttp's hooks; none yet: nothing to do).
          manager_t::host_t host;
          host.release_virtual_monitors = [](const std::function<bool()> &still_wanted) {
            const auto hooks = current_host();
            return hooks.release_virtual_monitors ? hooks.release_virtual_monitors(still_wanted) : manager_t::release_t {};
          };
          host.cleanup_done = [](std::uint64_t ticket) {
            const auto hooks = current_host();
            return !hooks.cleanup_done || hooks.cleanup_done(ticket);
          };
          host.recovery_cleanup = [] {
            const auto hooks = current_host();
            return hooks.recovery_cleanup ? hooks.recovery_cleanup() : 0;
          };
          host.retired = [](const std::vector<std::string> &outputs) {
            const auto hooks = current_host();
            return !hooks.retired || hooks.retired(outputs);
          };
          host.retire_outputs = [](const std::function<bool()> &still_wanted, const std::vector<std::string> &outputs) {
            const auto hooks = current_host();
            return !hooks.retire_outputs || hooks.retire_outputs(still_wanted, outputs);
          };
          host.client_output = [](const std::string &uuid) -> std::optional<std::string> {
            const auto hooks = current_host();
            return hooks.client_output ? hooks.client_output(uuid) : std::nullopt;
          };
          host.display_write = [](const std::function<void()> &write) {
            const auto hooks = current_host();
            if (!hooks.display_write) {
              write();
              return true;
            }
            return hooks.display_write(write);
          };
          s->manager = std::make_unique<manager_t>(*s->platform, s->store, schedule, manager_t::default_grace, log, host);
        }
        return s;
      }();
      return service;
    }
  }  // namespace

  void start() {
    auto *manager = instance()->manager.get();
    if (!manager || !manager->load()) return;
    // Off the listeners' startup: the first try can wait for the host's own recovery. Then,
    // started before anyone logged in (after a crash or a reboot, then no login yet), keep
    // trying until it's done or a stream takes over, every 15 s for half an hour, then each
    // minute (KDE keeps what was applied, so only this brings a monitor back there).
    std::thread([manager] {
      const auto slow_after = std::chrono::steady_clock::now() + 30min;
      while (!manager->start()) {
        std::this_thread::sleep_for(std::chrono::steady_clock::now() < slow_after ? 15s : 60s);
      }
    }).detach();
  }

  void stop() {
    if (auto *manager = instance()->manager.get()) manager->shut_down();
  }

  std::string launch_refusal() {
    auto *manager = instance()->manager.get();
    return manager ? manager->launch_refusal() : std::string {};
  }

  bool session_owns_virtual_monitor(const std::string &client_name) {
    auto *manager = instance()->manager.get();
    return manager && is_frametop_client(client_name) && manager->session_owns_virtual_monitors();
  }

  std::shared_ptr<void> hold(const std::string &client_name, std::string *refused) {
    auto *manager = instance()->manager.get();
    return manager ? manager->hold(refused, client_name) : nullptr;
  }

  std::shared_ptr<void> hold_virtual_monitor(const std::string &client_name, std::string *refused) {
    auto *manager = instance()->manager.get();
    if (!manager || !manager->keeps_desk_layout() || !is_frametop_client(client_name)) return nullptr;
    return manager->hold(refused, client_name);
  }

  void set_host(manager_t::host_t host) {
    std::lock_guard lock {host_mutex};
    host_hooks = std::move(host);
  }

  void stream_ends(manager_t::end_e how, std::optional<std::chrono::steady_clock::time_point> last_activity,
                   const std::shared_ptr<void> &hold) {
    if (auto *manager = instance()->manager.get()) manager->stream_ends(how, last_activity, hold);
  }

  bool disconnected_monitor(const std::string &client_name) {
    auto *manager = instance()->manager.get();
    return manager && is_frametop_client(client_name) && manager->let_go(client_name);
  }

  manager_t::display_use_e display_use(const std::string &id) {
    auto *manager = instance()->manager.get();
    return manager ? manager->display_use(id) : manager_t::display_use_e::hold_after;
  }

  nlohmann::json state() {
    auto *manager = instance()->manager.get();
    if (!manager) return {{"status", false}, {"error", "This host can't turn its monitors on or off."}};
    auto out = manager->state();
    out["status"] = true;
    // Frametop's virtual monitors (KDE): which output each client keeps and the scale it takes,
    // so Frametop works out their logical sizes for its VR layout.
    if (const auto hooks = current_host(); hooks.frametop_clients && manager->keeps_desk_layout()) {
      out["frametop_clients"] = hooks.frametop_clients();
    }
    return out;
  }

  std::string set_plan(const nlohmann::json &body) {
    auto *manager = instance()->manager.get();
    if (!manager) return "This host can't turn its monitors on or off.";
    return manager->set_plan(body);
  }

  std::string set_vr_layout(const nlohmann::json &body, std::string *taken) {
    auto *manager = instance()->manager.get();
    if (!manager) return "This host can't turn its monitors on or off.";
    std::string error;
    auto layout = vr_layout_from_json(body, &error);
    if (!layout) return error;
    // Each virtual monitor's paired client, without the manager's lock (the pairing list's own);
    // the connector it has is looked up at each write.
    if (const auto hooks = current_host(); hooks.frametop_clients && (!layout->virtual_monitors.empty() || !layout->virtual_off.empty())) {
      const auto clients = hooks.frametop_clients().value("clients", nlohmann::json::object());
      const auto look_up = [&](const std::string &name) {
        if (clients.contains(name) && clients[name].value("uuid", nlohmann::json {}).is_string()) {
          layout->clients[name] = clients[name]["uuid"].get<std::string>();
        }
      };
      for (const auto &[name, p] : layout->virtual_monitors) look_up(name);
      for (const auto &name : layout->virtual_off) look_up(name);  // (put away: its output, if it has one, goes off)
    }
    manager_t::vr_taken_e how = manager_t::vr_taken_e::written;
    const auto write = [&] {
      error = manager->set_vr_layout(std::move(*layout), &how);
    };
    // Inside the desktop's one write boundary, taken before the manager's lock: a Remote Monitor's
    // composition writes under it too, so this waits for one under way and is applied after it.
    if (const auto hooks = current_host(); hooks.display_write) {
      if (!hooks.display_write(write)) return std::string {busy_prefix} + "the desktop's layout is being changed; try again";
    } else {
      write();
    }
    if (error.empty() && taken) {
      *taken = how == manager_t::vr_taken_e::written ? "written" : how == manager_t::vr_taken_e::pending ? "pending" : "stale";
    }
    return error;
  }

  std::vector<remote_display_topology::node_t> composed_with_vr_layout(const std::vector<remote_display_topology::node_t> &nodes) {
    auto *manager = instance()->manager.get();
    if (!manager) return nodes;
    // A virtual node's connector as it is now: a client's by its uuid, a stream's own by its device.
    const auto hooks = current_host();
    return with_vr_layout(nodes, manager->vr_layout_in_force(), [hooks](const remote_display_topology::node_t &node) -> std::optional<std::string> {
      if (node.preexisting) return node.device_id.empty() ? std::nullopt : std::optional<std::string> {node.device_id};
      return hooks.client_output ? hooks.client_output(node.id) : std::nullopt;
    });
  }
}  // namespace frametop_monitors::service

#if !defined(_WIN32) && !defined(__linux__)
namespace platf {
  std::unique_ptr<frametop_monitors::platform_t> make_frametop_monitors() {
    return nullptr;
  }
}  // namespace platf
#endif
