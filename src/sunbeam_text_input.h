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
  };

  using sender_fn = std::function<void(const state_t &)>;
  using probe_fn = std::function<detection_result_t()>;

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
