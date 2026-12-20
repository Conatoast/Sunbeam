/**
 * @file src/sunbeam_cursor_fx.h
 * @brief Bundled KWin 6 declarative QML cursor-teleport smoke dissolve & coalescence effect.
 */
#pragma once

// standard includes
#include <string>
#include <string_view>

namespace sunbeam::cursor_fx {
  enum class style_t {
    sun_to_moon,  ///< Sunbeam golden sunlight departure on PC -> Moonbeam dark purple coalescence on Fold (default)
    moon_to_sun,  ///< Moonbeam dark purple departure on PC -> Sunbeam golden sunlight coalescence on Fold
  };

  /**
   * @brief Return the canonical string identifier for a cursor teleport style.
   */
  std::string_view style_to_string(style_t style);

  /**
   * @brief Parse a canonical style string ("sun_to_moon" or "moon_to_sun").
   */
  bool parse_style(std::string_view value, style_t &out_style);

  enum class window_direction_t {
    none,
    to_stream,    ///< Window moved from a PC monitor onto target_output
    from_stream,  ///< Window moved from target_output onto a PC monitor
  };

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

  struct window_transition_sample_t {
    std::string prev_screen;
    std::string curr_screen;
    std::string target_output;
    rect_t prev_rect {};
    rect_t curr_rect {};
    bool normal_or_dialog = true;
    bool excluded_window = false;
    bool interactive_move = false;
    bool interactive_resize = false;
    bool minimized = false;
    double ms_since_interactive_move = 10000.0;
    double ms_since_last_trigger = 1000.0;
  };

  struct qml_script_params_t {
    std::string target_output;
    int overlay_size_px = 260;
    int departure_duration_ms = 620;
    int arrival_delay_ms = 35;
    int arrival_duration_ms = 580;
    int cooldown_ms = 240;
    style_t style = style_t::sun_to_moon;
    bool cursor_enabled = true;
    bool window_enabled = true;
    int window_departure_duration_ms = 680;
    int window_arrival_delay_ms = 35;
    int window_arrival_duration_ms = 640;
    int window_cooldown_ms = 320;
  };

  /**
   * @brief Return true when the given side (stream vs PC) should render with the Sunbeam gold palette.
   */
  bool use_sun_palette(style_t style, bool is_stream_side);

  /**
   * @brief Classify a window's screen transition relative to target_output.
   */
  window_direction_t classify_window_direction(
    std::string_view prev_screen,
    std::string_view curr_screen,
    std::string_view target_output
  );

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
   * @brief Return true when a window transition represents a non-drag jump between target_output
   *        and another monitor.
   */
  bool should_trigger_window_teleport_fx(const window_transition_sample_t &sample);

  /**
   * @brief Generate the self-contained KWin 6 Declarative QML script that watches
   *        Workspace.cursorPosChanged and window output changes to play teleport VFX.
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

  /**
   * @brief Enable or disable the window teleport VFX during active streams (non-blocking).
   */
  void set_window_enabled(bool enabled);

  /**
   * @brief Return whether window teleport VFX is currently enabled.
   */
  bool is_window_enabled();

  /**
   * @brief Set the active cursor teleport visual style (non-blocking; reloads KWin script if active).
   */
  void set_style(style_t style);

  /**
   * @brief Return the active cursor teleport visual style.
   */
  style_t get_style();
}  // namespace sunbeam::cursor_fx
