/**
 * @file src/sunbeam_cursor_fx.h
 * @brief Bundled KWin 6 declarative QML cursor-teleport smoke dissolve & coalescence effect.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <optional>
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

  enum class window_style_t {
    curl_dust,    ///< Curl-Turbulence Micro-Dust particle simulation (default)
    wind_powder,  ///< Wind-Swept Powder & Ash directional strip simulation
  };

  /**
   * @brief Return the canonical string identifier for a window teleport FX style.
   */
  std::string_view window_style_to_string(window_style_t style);

  /**
   * @brief Parse a canonical window style string ("curl_dust" or "wind_powder").
   */
  bool parse_window_style(std::string_view value, window_style_t &out_style);

  enum class particle_density_t {
    low,     ///< 0.55x particle count
    medium,  ///< 1.00x particle count (default)
    high,    ///< 1.55x particle count
  };

  /**
   * @brief Return the canonical string identifier for a window particle density level.
   */
  std::string_view particle_density_to_string(particle_density_t density);

  /**
   * @brief Parse a canonical particle density string ("low", "medium", or "high").
   */
  bool parse_particle_density(std::string_view value, particle_density_t &out_density);

  /**
   * @brief Return the multiplicative particle-count scale factor for a density level.
   */
  double particle_density_scale(particle_density_t density);

  constexpr int MIN_WINDOW_DENSITY_PERCENT = 25;
  constexpr int MAX_WINDOW_DENSITY_PERCENT = 300;
  constexpr int DEFAULT_WINDOW_DENSITY_PERCENT = 150;
  constexpr int MIN_WINDOW_PARTICLE_SIZE_PERCENT = 35;
  constexpr int MAX_WINDOW_PARTICLE_SIZE_PERCENT = 200;
  constexpr int DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT = 70;

  /**
   * @brief Clamp a window teleport particle density percentage to [25, 300].
   */
  int clamp_window_density_percent(int percent);

  /**
   * @brief Clamp a window teleport particle size percentage to [35, 200].
   */
  int clamp_window_particle_size_percent(int percent);

  /**
   * @brief Convert a legacy discrete density bucket to its representative percentage.
   */
  int density_percent_from_bucket(particle_density_t density);

  /**
   * @brief Convert a density percentage into the nearest legacy discrete density bucket.
   */
  particle_density_t density_bucket_from_percent(int percent);

  /**
   * @brief Return the multiplicative particle-count scale factor for a density percentage.
   */
  double window_density_scale_from_percent(int percent);

  /**
   * @brief Return the multiplicative grain/trail size scale factor for a size percentage.
   */
  double window_particle_size_scale_from_percent(int percent);

  enum class cursor_direction_t {
    none,
    to_stream,    ///< Cursor moved from a PC monitor onto target_output
    from_stream,  ///< Cursor moved from target_output onto a PC monitor
  };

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
    window_style_t window_style = window_style_t::curl_dust;
    particle_density_t window_density = particle_density_t::medium;
    int window_density_percent = DEFAULT_WINDOW_DENSITY_PERCENT;
    int window_particle_size_percent = DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT;
    bool cursor_enabled = true;
    bool window_enabled = true;
    bool dual_cursor_enabled = true;
    std::string dbus_service;
    int window_departure_duration_ms = 2050;
    int window_arrival_delay_ms = 45;
    int window_arrival_duration_ms = 1950;
    int window_cooldown_ms = 320;
  };

  /**
   * @brief Return true when the given side (stream vs PC) should render with the Sunbeam gold palette.
   */
  bool use_sun_palette(style_t style, bool is_stream_side);

  /**
   * @brief Classify a cursor's screen transition relative to target_output.
   */
  cursor_direction_t classify_cursor_direction(
    std::string_view prev_screen,
    std::string_view curr_screen,
    std::string_view target_output
  );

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
   * @brief Evaluate a cursor transition for bidirectional teleport poof VFX.
   */
  cursor_direction_t evaluate_cursor_teleport_fx(const transition_sample_t &sample);

  /**
   * @brief Return true when a cursor transition represents a teleport between a PC monitor
   *        and target_output (either direction) rather than a continuous physical drag across
   *        the shared monitor border.
   */
  bool should_trigger_teleport_fx(const transition_sample_t &sample);

  /**
   * @brief Pure testable Dual Cursor Memory state machine for normal shared-desktop mode.
   */
  struct dual_cursor_state_t {
    static constexpr std::int64_t STREAM_INPUT_HOLD_MS = 150;
    static constexpr std::int64_t WARP_SUPPRESS_MS = 180;
    static constexpr double DESK_SNAP_THRESHOLD_PX = 12.0;

    enum class owner_t {
      unknown,
      desk,
      stream,
      desk_on_stream,
    };

    struct snap_event_t {
      bool snap_to_desk = false;
      point_t from {};
      point_t to {};
    };

    bool enabled = true;
    std::string target_output;
    rect_t target_rect {};
    rect_t desktop_rect {};
    std::optional<point_t> last_desk_pos;
    std::optional<point_t> last_stream_pos;
    std::optional<point_t> stream_anchor_pos;
    std::optional<point_t> last_stream_seen_pos;
    owner_t owner = owner_t::unknown;
    std::int64_t last_stream_input_ms = 0;
    std::int64_t suppress_until_ms = 0;
    double desk_accum_dist = 0.0;

    void reset_session(std::string_view output_name);
    std::optional<point_t> on_stream_input(std::int64_t now_ms, std::optional<point_t> abs_pos);
    snap_event_t on_kwin_cursor_moved(
      std::int64_t now_ms,
      std::string_view screen_name,
      point_t pos,
      bool was_edge_crossing_to_stream,
      const rect_t &target_r,
      const rect_t &desktop_r
    );
  };

  using desk_warp_callback_t = std::function<void(point_t to, rect_t desktop_rect)>;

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
   * @brief Enable or disable Dual Cursor Memory (instant Desk <-> Stream snapback with poof FX).
   */
  void set_dual_cursor_enabled(bool enabled);

  /**
   * @brief Return whether Dual Cursor Memory is currently enabled.
   */
  bool is_dual_cursor_enabled();

  /**
   * @brief Register fallback callback used to warp the desk cursor when desk fake_input is unavailable.
   */
  void set_desk_warp_callback(desk_warp_callback_t cb);

  /**
   * @brief Record absolute Moonbeam pointer motion in global desktop coordinates (normal Desktop mode).
   */
  void notify_stream_pointer_abs(double global_x, double global_y);

  /**
   * @brief Record non-absolute Moonbeam pointer activity (relative move, click, scroll).
   *        Returns a saved stream coordinate to warp back to when the cursor was left on a desk monitor.
   */
  std::optional<point_t> notify_stream_pointer_activity();

  /**
   * @brief Set the active cursor teleport visual style (non-blocking; reloads KWin script if active).
   */
  void set_style(style_t style);

  /**
   * @brief Return the active cursor teleport visual style.
   */
  style_t get_style();

  /**
   * @brief Set the active window teleport particle FX style (non-blocking; reloads KWin script if active).
   */
  void set_window_style(window_style_t style);

  /**
   * @brief Return the active window teleport particle FX style.
   */
  window_style_t get_window_style();

  /**
   * @brief Set the active window teleport particle density level (non-blocking; reloads KWin script if active).
   */
  void set_window_density(particle_density_t density);

  /**
   * @brief Return the active window teleport particle density level.
   */
  particle_density_t get_window_density();

  /**
   * @brief Set the active window teleport particle density percentage [25..300] (non-blocking).
   */
  void set_window_density_percent(int percent);

  /**
   * @brief Return the active window teleport particle density percentage [25..300].
   */
  int get_window_density_percent();

  /**
   * @brief Set the active window teleport particle size percentage [35..200] (non-blocking).
   */
  void set_window_particle_size_percent(int percent);

  /**
   * @brief Return the active window teleport particle size percentage [35..200].
   */
  int get_window_particle_size_percent();
}  // namespace sunbeam::cursor_fx
