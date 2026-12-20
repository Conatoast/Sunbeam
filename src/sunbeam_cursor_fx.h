/**
 * @file src/sunbeam_cursor_fx.h
 * @brief Bundled KWin 6 declarative QML cursor-teleport smoke dissolve & coalescence effect.
 */
#pragma once

// standard includes
#include <string>
#include <string_view>

namespace sunbeam::cursor_fx {
  struct rect_t {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
  };

  struct point_t {
    double x = 0.0;
    double y = 0.0;
  };

  struct transition_sample_t {
    std::string prev_screen;
    std::string curr_screen;
    std::string target_output;
    point_t prev_pos {};
    point_t curr_pos {};
    rect_t target_rect {};
    double dt_since_prev_move_ms = 0.0;
    double ms_since_last_trigger = 1000.0;
  };

  struct qml_script_params_t {
    std::string target_output;
    int overlay_size_px = 260;
    int departure_duration_ms = 620;
    int arrival_delay_ms = 35;
    int arrival_duration_ms = 580;
    int cooldown_ms = 240;
  };

  /**
   * @brief Shortest Euclidean distance from point p to the outer boundary of rect r (0 if inside).
   */
  double distance_point_to_rect(const point_t &p, const rect_t &r);

  /**
   * @brief Shortest distance from point p (inside r) to the nearest edge of rect r (0 if outside).
   */
  double distance_inside_rect_edge(const point_t &p, const rect_t &r);

  /**
   * @brief Return true when a cursor transition represents a teleport onto target_output
   *        rather than a continuous physical drag across the shared monitor border.
   */
  bool should_trigger_teleport_fx(const transition_sample_t &sample);

  /**
   * @brief Generate the self-contained KWin 6 Declarative QML script that watches
   *        Workspace.cursorPosChanged and plays departure dissolve + arrival coalescence.
   */
  std::string generate_kwin_qml_script(const qml_script_params_t &params);

  /**
   * @brief Start the background worker that manages the KWin declarative script lifecycle.
   */
  void start();

  /**
   * @brief Unload any active KWin declarative script, remove the temp QML file, and stop the worker.
   */
  void stop();

  /**
   * @brief Set the active stream target output name (non-blocking; safe from capture/input threads).
   */
  void set_target_output(std::string_view output_name);

  /**
   * @brief Mark the active stream session ended so the KWin script is unloaded cleanly (non-blocking).
   */
  void clear_session();

  /**
   * @brief Enable or disable the cursor teleport VFX during active streams (non-blocking).
   */
  void set_enabled(bool enabled);

  /**
   * @brief Return whether cursor teleport VFX is currently enabled.
   */
  bool is_enabled();
}  // namespace sunbeam::cursor_fx
