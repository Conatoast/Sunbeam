/**
 * @file src/sunbeam_cursor_fx_kwin.h
 * @brief Linux KWin 6 declarative QML script deployment & D-Bus ReportCursor runtime for cursor/window FX.
 */
#pragma once

// standard includes
#include <string>

// local includes
#include "sunbeam_cursor_fx.h"

namespace sunbeam::cursor_fx_kwin {
  struct desired_config_t {
    bool session_active = false;
    std::string target_output;
    sunbeam::cursor_fx::style_t style = sunbeam::cursor_fx::style_t::sun_to_moon;
    sunbeam::cursor_fx::window_style_t window_style = sunbeam::cursor_fx::window_style_t::curl_dust;
    int window_density_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT;
    int window_particle_size_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT;
    bool cursor_enabled = true;
    bool window_enabled = true;
    bool dual_cursor_enabled = true;

    bool should_be_active() const {
      return session_active && !target_output.empty() &&
             (cursor_enabled || window_enabled || dual_cursor_enabled);
    }

    bool operator==(const desired_config_t &) const = default;
  };

  /**
   * @brief Start the KWin declarative script lifecycle worker with an initial desired config.
   */
  void start(const desired_config_t &initial_config);

  /**
   * @brief Unload any active KWin declarative script, clean up temp files, and stop the worker.
   */
  void stop();

  /**
   * @brief Publish a new desired configuration for asynchronous KWin script reconciliation.
   */
  void reconcile(const desired_config_t &config);
}  // namespace sunbeam::cursor_fx_kwin
