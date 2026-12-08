/**
 * @file src/frametop_client_heard.h
 * @brief When a stream's client was last heard from: the time its last control packet arrived, for
 *        Frametop's grace (frametop_monitors.h, stream_ends).
 *
 * A Moonlight client sends a control packet at least every 100 ms while it streams (its periodic
 * ping, IDX_PERIODIC_PING), so the last one received is within that of when it vanished. The ENet
 * disconnect event isn't the client: ENet raises it on its own peer timeout, seconds after the last
 * packet (6.5 s on the PC test), so it never counts. Neither does an empty service.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <optional>

namespace frametop_monitors {
  /// A control stream event, as the stream's ENet loop has it.
  enum class control_event_e {
    connected,  ///< the client's connect
    received,  ///< a packet from the client
    disconnected,  ///< ENet's disconnect (a goodbye, or its own timeout long after the last packet)
    none,
  };

  class client_heard_t {
  public:
    using clock_t = std::chrono::steady_clock;

    /// The stream starts: heard from as of `now` (its launch).
    void start(clock_t::time_point now) {
      at_.store(now.time_since_epoch().count(), std::memory_order_release);
    }

    /// An event on its control stream at `now`: a connect or a packet is the client heard.
    void event(control_event_e what, clock_t::time_point now) {
      if (what == control_event_e::connected || what == control_event_e::received) start(now);
    }

    /// When it was last heard from (none: never started).
    std::optional<clock_t::time_point> last() const {
      const auto at = at_.load(std::memory_order_acquire);
      if (!at) return std::nullopt;
      return clock_t::time_point {clock_t::duration {at}};
    }

  private:
    std::atomic<clock_t::rep> at_ {0};
  };
}  // namespace frametop_monitors
