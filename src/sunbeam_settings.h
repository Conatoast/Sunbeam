/**
 * @file src/sunbeam_settings.h
 * @brief Runtime Sunbeam host settings API (/sunbeam-settings) and auto-expiring diagnostics state.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

// local includes
#include "sunbeam_cursor_fx.h"
#include "sunbeam_isolated_session.h"
#include "sunbeam_virtual_display.h"
#include "sunbeam_webcam.h"

namespace sunbeam::settings {
  constexpr int DEFAULT_DIAGNOSTICS_TIMEOUT_MINUTES = 15;
  constexpr int MAX_DIAGNOSTICS_TIMEOUT_MINUTES = 120;

  struct diagnostics_state_t {
    bool text_input_logging = false;
    int remaining_seconds = 0;  ///< 0 when disabled or when set with timeout=0 (until restart)
  };

  /**
   * @brief Fast lock-free/low-overhead check for whether host text-input diagnostics should log at info level.
   *        Automatically expires and resets to false once the configured timeout elapses.
   */
  bool text_input_diagnostics_enabled();

  /**
   * @brief Return the current diagnostics snapshot (with auto-expiry applied).
   */
  diagnostics_state_t get_diagnostics_state();

  /**
   * @brief Enable or disable runtime text-input diagnostics.
   *        timeout_minutes < 0 uses DEFAULT_DIAGNOSTICS_TIMEOUT_MINUTES; 0 disables auto-timeout (until restart).
   */
  void set_text_input_diagnostics(bool enabled, int timeout_minutes = DEFAULT_DIAGNOSTICS_TIMEOUT_MINUTES);

  /**
   * @brief Load persisted Sunbeam host settings from disk and sync runtime subsystems.
   */
  void init();

  /**
   * @brief Return whether the cursor-teleport smoke dissolve/coalescence effect is enabled.
   */
  bool cursor_teleport_fx_enabled();

  /**
   * @brief Enable or disable the cursor-teleport smoke dissolve/coalescence effect.
   */
  void set_cursor_teleport_fx(bool enabled);

  /**
   * @brief Return whether the window-teleport smoke dissolve/coalescence effect is enabled.
   */
  bool window_teleport_fx_enabled();

  /**
   * @brief Enable or disable the window-teleport smoke dissolve/coalescence effect.
   */
  void set_window_teleport_fx(bool enabled);

  /**
   * @brief Return whether Dual Cursor Memory (instant Desk <-> Stream snapback) is enabled.
   */
  bool dual_cursor_memory_enabled();

  /**
   * @brief Enable or disable Dual Cursor Memory (persisted).
   */
  void set_dual_cursor_memory(bool enabled);

  /**
   * @brief Return the active cursor-teleport visual style.
   */
  sunbeam::cursor_fx::style_t cursor_teleport_style();

  /**
   * @brief Set and persist the active cursor-teleport visual style.
   */
  void set_cursor_teleport_style(sunbeam::cursor_fx::style_t style);

  /**
   * @brief Return the active window-teleport particle FX style.
   */
  sunbeam::cursor_fx::window_style_t window_teleport_style();

  /**
   * @brief Set and persist the active window-teleport particle FX style.
   */
  void set_window_teleport_style(sunbeam::cursor_fx::window_style_t style);

  /**
   * @brief Return the active window-teleport particle density level.
   */
  sunbeam::cursor_fx::particle_density_t window_particle_density();

  /**
   * @brief Set and persist the active window-teleport particle density level.
   */
  void set_window_particle_density(sunbeam::cursor_fx::particle_density_t density);

  /**
   * @brief Return the active window-teleport particle density percentage [25..300].
   */
  int window_particle_density_percent();

  /**
   * @brief Set and persist the active window-teleport particle density percentage [25..300].
   */
  void set_window_particle_density_percent(int percent);

  /**
   * @brief Return the active window-teleport particle size percentage [35..200].
   */
  int window_particle_size_percent();

  /**
   * @brief Set and persist the active window-teleport particle size percentage [35..200].
   */
  void set_window_particle_size_percent(int percent);

  /**
   * @brief Return whether built-in virtual display creation is enabled.
   */
  bool virtual_display_enabled();

  /**
   * @brief Enable or disable built-in virtual display creation (persisted).
   */
  void set_virtual_display_enabled(bool enabled);

  /**
   * @brief Return the configured virtual display scale mode.
   */
  sunbeam::virtual_display::scale_mode_t virtual_display_scale_mode();

  /**
   * @brief Set and persist the virtual display scale mode (applied live if active).
   */
  void set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t mode);

  /**
   * @brief Return the virtual display keep-alive grace period in seconds (-1 = keep).
   */
  int virtual_display_grace_seconds();

  /**
   * @brief Set and persist the virtual display keep-alive grace period in seconds (-1 = keep).
   */
  void set_virtual_display_grace_seconds(int seconds);

  /**
   * @brief Return the configured Isolated Desktop session config.
   */
  sunbeam::isolated_session::config_t isolated_desktop_config();

  /**
   * @brief Persist and apply updated Isolated Desktop session config.
   */
  void set_isolated_desktop_config(const sunbeam::isolated_session::config_t &cfg);

  /**
   * @brief Return whether Windows Monitor Mover hotkeys & tray actions are enabled.
   */
  bool monitor_mover_enabled();

  /**
   * @brief Enable or disable Windows Monitor Mover hotkeys & tray actions (persisted).
   */
  void set_monitor_mover_enabled(bool enabled);

  /**
   * @brief Return whether the non-injecting System Menu companion pill is enabled.
   */
  bool monitor_mover_system_menu_companion();

  /**
   * @brief Enable or disable the non-injecting System Menu companion pill (persisted).
   */
  void set_monitor_mover_system_menu_companion(bool enabled);

  /**
   * @brief Return the configured host webcam streaming config.
   */
  sunbeam::webcam::config_t webcam_config();

  /**
   * @brief Persist and apply updated host webcam streaming config.
   */
  void set_webcam_config(const sunbeam::webcam::config_t &cfg);

  /**
   * @brief Register a callback invoked (outside internal locks) when any setting changes.
   */
  void set_on_change_callback(std::function<void()> cb);

  /**
   * @brief Serialize current Sunbeam host settings as JSON for GET /sunbeam-settings.
   */
  std::string status_json();

  /**
   * @brief Apply a partial JSON patch (POST /sunbeam-settings) and return updated status_json in out_json.
   *        Returns false with a human-readable error in out_error on malformed JSON or invalid field types.
   */
  bool apply_patch_json(std::string_view body, std::string &out_json, std::string &out_error);

#ifdef SUNSHINE_TESTS
  namespace testing {
    using clock_fn = std::chrono::steady_clock::time_point (*)();
    void set_clock(clock_fn fn);
    void set_settings_path_override(const std::filesystem::path &path);
    void reset();
  }  // namespace testing
#endif
}  // namespace sunbeam::settings
