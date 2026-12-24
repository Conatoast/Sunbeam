/**
 * @file src/sunbeam_text_input_internal.h
 * @brief Internal shared state, probe contracts, and platform backend hooks for sunbeam_text_input.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <memory>
#include <string_view>

// local includes
#include "sunbeam_text_input.h"

namespace sunbeam::text_input::detail {
  inline constexpr auto DEFAULT_DEBOUNCE = std::chrono::milliseconds(80);

  struct display_click_context_t {
    int display_width = 0;
    int display_height = 0;
    double display_scale = 1.0;
    std::chrono::steady_clock::time_point click_press_at {};
  };

  inline bool is_normal_sized_rect(const rect_t &r) {
    return r.valid() && r.width > 4 && r.height > 4;
  }

  /**
   * @brief Snapshot coordinator display dimensions, scale, and last left-click press timestamp.
   */
  display_click_context_t get_display_click_context();

#ifdef __linux__
  inline constexpr auto ATSPI_FRESH_WINDOW = std::chrono::milliseconds(300);
  inline constexpr auto ATSPI_WAKE_COOLDOWN = std::chrono::milliseconds(5000);
  inline constexpr auto ATSPI_WAKE_WAIT = std::chrono::milliseconds(60);
  inline constexpr std::size_t ATSPI_PID_CACHE_LIMIT = 64;

  struct kwin_probe_result_t {
    bool ok = false;
    bool active = false;
    bool supports_text_input = false;
    bool has_pointer = false;
    int pointer_pid = 0;
    int pointer_x = 0;
    int pointer_y = 0;
  };

  // AT-SPI2 focus/caret monitor backend (src/sunbeam_text_input_atspi.cpp)
  void atspi_start();
  void atspi_stop();
  void atspi_reset();
  void atspi_snapshot_state(linux_probe_input_t &in);
  void atspi_resolve_pid_fallback(linux_probe_input_t &in, bool &has_fresh_for_pointer);

  // KWin Wayland D-Bus backend (src/sunbeam_text_input_kwin.cpp)
  kwin_probe_result_t kwin_probe();
  void kwin_cleanup();

  // X11 persistent-Display pointer backend (src/sunbeam_text_input_x11.cpp)
  bool x11_query_pointer(int &out_x, int &out_y);
  void x11_cleanup();
#elif defined(_WIN32)
  // Windows GetGUIThreadInfo / UIA probe backend (src/sunbeam_text_input_win32.cpp)
  class win32_prober_t {
  public:
    win32_prober_t();
    ~win32_prober_t();

    win32_prober_t(const win32_prober_t &) = delete;
    win32_prober_t &operator=(const win32_prober_t &) = delete;

    detection_result_t probe(int display_height) const;

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;
  };
#endif
}  // namespace sunbeam::text_input::detail
