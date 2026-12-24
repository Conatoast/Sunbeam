/**
 * @file src/sunbeam_tray_extensions.h
 * @brief Default Sunbeam tray submenu extensions (Virtual Display, Isolated Desktop, Monitor Mover, Teleport FX).
 */
#pragma once

// standard includes
#include <functional>

namespace sunbeam::tray {
  /**
   * @brief Register Sunbeam's default tray menu extensions and settings/state refresh observers once.
   *
   * @param refresh_cb Callback invoked when host settings or subsystem state changes require a tray rebuild.
   */
  void register_default_extensions(std::function<void()> refresh_cb);
}  // namespace sunbeam::tray
