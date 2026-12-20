/**
 * @file src/sunbeam_text_input.h
 * @brief Host-side text-field detection and Sunbeam 0x5510 control-channel notifications.
 */
#pragma once

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>

namespace sunbeam::text_input {
  constexpr std::uint16_t PACKET_TYPE = 0x5510;

  constexpr std::uint8_t FLAG_ACTIVE = 0x01;
  constexpr std::uint8_t FLAG_HAS_CARET_Y = 0x02;
  constexpr std::uint8_t FLAG_FROM_CLICK = 0x04;
  constexpr std::uint8_t FLAG_INDIRECT_FOCUS = 0x08;
  constexpr std::uint8_t FLAG_DOCUMENT_EDITOR = 0x10;

  struct rect_t {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool valid() const {
      return width > 0 && height > 0;
    }
  };

  struct state_t {
    std::uint8_t flags = 0;
    std::uint16_t caret_y_norm = 0;
    std::uint16_t seq = 0;
  };

  struct detection_result_t {
    bool active = false;
    bool has_caret_y = false;
    int caret_y = 0;
    int display_top_override = 0;
    int display_height_override = 0;
    bool has_display_override = false;
    bool indirect_focus = false;
    bool document_editor = false;
  };

  struct linux_probe_input_t {
    bool atspi_valid = false;
    bool atspi_fresh = false;
    bool atspi_editable = false;
    bool atspi_document_editor = false;
    bool atspi_focus_hop = false;
    bool atspi_woke_sleeping_pid = false;
    bool atspi_pid_no_editable_focus = false;
    bool atspi_has_y = false;
    int atspi_y = 0;
    int atspi_pid = 0;
    rect_t elem_rect {};
    rect_t caret_rect {};
    rect_t local_elem_rect {};
    rect_t local_caret_rect {};
    bool coords_screen_space = false;
    bool window_local_y = false;

    bool kwin_text_input = false;
    bool has_kwin_pointer = false;
    int kwin_pointer_pid = 0;
    int kwin_pointer_x = 0;
    int kwin_pointer_y = 0;

    bool has_abs_pointer = false;
    int abs_pointer_x = 0;
    int abs_pointer_y = 0;
    int display_height = 0;
  };

  using sender_fn = std::function<void(const state_t &)>;
  using probe_fn = std::function<detection_result_t()>;

  /**
   * @brief Return true when (px, py) lies inside rect expanded by pad (or >= 48px around tiny <= 4px rects).
   */
  bool is_point_near_rect(int px, int py, const rect_t &rect, int pad = 32);

  /**
   * @brief Normalize an AT-SPI2 element or caret rectangle to window-local logical pixels.
   */
  rect_t normalize_window_local_rect(const rect_t &elem_rect, const rect_t &frame_rect, const rect_t &doc_rect, double display_scale);

  /**
   * @brief Return true when a window-local rectangle intersects the frame bounds [0, frame_width) x [0, frame_height).
   *        Returns true if frame bounds are unavailable (non-positive width or height).
   */
  bool is_rect_within_frame(const rect_t &local_rect, int frame_width, int frame_height);

  /**
   * @brief Evaluate Linux AT-SPI2 + KWin pointer/text-input state into a detection result.
   */
  detection_result_t evaluate_linux_probe(const linux_probe_input_t &in);

  /**
   * @brief Classify whether a focused editable element is a code/document editor rather than a compact input.
   */
  bool classify_document_editor(
    bool is_document_role,
    bool is_single_line,
    bool is_password,
    bool is_terminal,
    bool is_multi_line,
    bool has_editor_attr,
    const rect_t &elem_rect,
    int display_height
  );

  /**
   * @brief Encode a 6-byte little-endian payload: [flags, 0, caret_y_norm LE16, seq LE16].
   */
  std::array<std::uint8_t, 6> encode_packet(std::uint8_t flags, std::uint16_t caret_y_norm, std::uint16_t seq);

  /**
   * @brief Normalize a screen-space caret Y coordinate against [display_top, display_top + display_height).
   */
  std::uint16_t normalize_caret_y(int caret_y, int display_top, int display_height);

  /**
   * @brief Update the active streamed display vertical bounds for caret normalization.
   */
  void set_display_bounds(int top, int height);

  /**
   * @brief Update the active streamed display rectangle for caret normalization and hit-testing.
   */
  void set_display_rect(int left, int top, int width, int height, double scale = 1.0);

  /**
   * @brief Record the latest absolute pointer coordinate in host desktop space.
   */
  void notify_pointer_abs(int x, int y);

  /**
   * @brief Mark the latest pointer movement as relative so stale absolute coordinates are not hit-tested.
   */
  void notify_pointer_rel();

  /**
   * @brief Notify the worker that a left mouse button press occurred. Never blocks the input thread.
   */
  void notify_left_click_press();

  /**
   * @brief Register or clear the callback invoked when a text-input state should be sent to active sessions.
   */
  void set_sender(sender_fn sender);

  /**
   * @brief Start the background worker and platform focus listeners.
   */
  void start();

  /**
   * @brief Stop the background worker and clean up platform listeners.
   */
  void stop();

  /**
   * @brief Notify the worker that a left mouse button click was released. Never blocks the input thread.
   */
  void notify_left_click_release();

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_probe(probe_fn probe);
    void set_debounce_delay(std::chrono::milliseconds delay);
    void reset();
  }  // namespace testing
#endif
}  // namespace sunbeam::text_input
