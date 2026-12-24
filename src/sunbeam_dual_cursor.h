/**
 * @file src/sunbeam_dual_cursor.h
 * @brief Dual Cursor Memory state machine, geometry helpers, and lock-free pointer hot-path runtime.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace sunbeam::dual_cursor {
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

  /**
   * @brief Return true when a rectangle has strictly positive width and height.
   */
  bool is_valid_rect(const rect_t &r);

  /**
   * @brief Return the geometric center of rectangle r.
   */
  point_t rect_center(const rect_t &r);

  /**
   * @brief Clamp point p into the closed bounds of rectangle r (no-op if r is invalid).
   */
  point_t clamp_point_to_rect(point_t p, const rect_t &r);

  /**
   * @brief Pure testable Dual Cursor Memory state machine for normal shared-desktop mode.
   */
  struct state_t {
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

  struct host_cursor_report_t {
    std::string_view screen_name;
    point_t pos {};
    bool was_edge_crossing_to_stream = false;
    rect_t target_rect {};
    rect_t desktop_rect {};
  };

  /**
   * @brief Mark a stream session active for target_output and reset per-session dual-cursor memory.
   */
  void set_session_active(std::string_view target_output);

  /**
   * @brief Clear the active stream session so hot-path pointer notifications exit lock-free.
   */
  void clear_session();

  /**
   * @brief Return whether a stream session is currently active (lock-free atomic read).
   */
  bool is_session_active();

  /**
   * @brief Enable or disable Dual Cursor Memory snapping.
   */
  void set_enabled(bool enabled);

  /**
   * @brief Return whether Dual Cursor Memory is currently enabled (lock-free atomic read).
   */
  bool is_enabled();

  /**
   * @brief Register fallback callback used to warp the desk cursor when KWin fake_input is unavailable.
   */
  void set_desk_warp_callback(desk_warp_callback_t cb);

  /**
   * @brief Record absolute Moonbeam pointer motion in global desktop coordinates (lock-free when idle).
   */
  void notify_stream_pointer_abs(double global_x, double global_y);

  /**
   * @brief Record non-absolute Moonbeam pointer activity (relative move, click, scroll).
   *        Returns a saved stream coordinate to warp back to when the cursor was left on a desk monitor.
   */
  std::optional<point_t> notify_stream_pointer_activity();

  /**
   * @brief Process a host cursor report from KWin and execute a desk warp if a snap-back triggers.
   */
  state_t::snap_event_t report_host_cursor(const host_cursor_report_t &report);

  /**
   * @brief Tear down any persistent desk-warp Wayland transport connection.
   */
  void shutdown_transport();
}  // namespace sunbeam::dual_cursor
