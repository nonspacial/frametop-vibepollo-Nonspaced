/**
 * @file src/frametop_write_boundary.h
 * @brief One write boundary for the desktop's layout: Frametop's VR layout write waits its turn
 *        behind a Remote Monitor activation's composition, instead of being refused.
 *
 * The composition writes under the display mutation lease (display_target::registry_t), taken
 * before the coordinator's lock, and reads Frametop's VR layout from the manager under it: lease,
 * then coordinator, then manager, then KScreen. A VR layout POST takes the same lease first, then
 * the manager, then KScreen, so the two never write at once, and never in the other order (the
 * manager never waits on the lease while it holds its own lock). The lease is not a waiting lock
 * (begin_mutation refuses while another thread holds it), so run_queued asks again until it gets
 * it: a POST during an activation is applied once the activation's write is done, not lost.
 */
#pragma once

#include <chrono>
#include <functional>
#include <thread>

namespace frametop_monitors {
  /// Runs `fn` while holding what `acquire()` gives (a lease, true when held), asking again every
  /// `step` until it gets one or `wait` has passed. True when `fn` ran; false: still busy then.
  template <class Acquire>
  bool run_queued(Acquire acquire, const std::function<void()> &fn, std::chrono::milliseconds wait, std::chrono::milliseconds step) {
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (true) {
      {
        auto lease = acquire();
        if (lease) {
          fn();
          return true;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(step);
    }
  }
}  // namespace frametop_monitors
