/** @file Display capability boundary selected by the trusted machine session. */
#pragma once

#include <cstdlib>
#include <cstring>

namespace platf::linux_display {
  inline bool hyprland_kms_session() {
    const auto *machine = std::getenv("VIBEPOLLO_MACHINE_HOST");
    const auto *backend = std::getenv("VIBEPOLLO_SESSION_BACKEND");
    return machine && !std::strcmp(machine, "1") && backend && !std::strcmp(backend, "hyprland-kms");
  }

  // The machine host has no Wayland connection, and a KMS CRTC's position says nothing about where
  // a Wayland compositor lays its output out. On these sessions the broker reports the layout.
  inline bool machine_layout_session() {
    const auto *machine = std::getenv("VIBEPOLLO_MACHINE_HOST");
    const auto *backend = std::getenv("VIBEPOLLO_SESSION_BACKEND");
    return hyprland_kms_session() ||
           (machine && !std::strcmp(machine, "1") && backend && !std::strcmp(backend, "kwin"));
  }

  // Frametop windows: a Vibepollo in the user's Hyprland session itself, capturing
  // with wlr-screencopy, whose displays are Hyprland's outputs (headless ones too).
  inline bool hyprland_wlr_session() {
    // Never the machine service: it runs outside the session, without its Wayland display.
    const auto *machine = std::getenv("VIBEPOLLO_MACHINE_HOST");
    const auto *backend = std::getenv("VIBEPOLLO_SESSION_BACKEND");
    return !(machine && !std::strcmp(machine, "1")) && backend && !std::strcmp(backend, "hyprland-wlr");
  }
}  // namespace platf::linux_display
