/**
 * @file src/sunbeam_isolated_session.h
 * @brief Headless KDE/KWin isolated co-op desktop session with direct Wayland screencast,
 *        org_kde_kwin_fake_input injection, clipboard bridge, and optional separate browser profiles.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include "platform/common.h"
#include "sunbeam_virtual_display.h"

namespace sunbeam::isolated_session {
  constexpr int GRACE_KEEP_FOREVER = -1;
  constexpr int MIN_GRACE_SECONDS = 0;
  constexpr int MAX_GRACE_SECONDS = 3600;
  constexpr int DEFAULT_GRACE_SECONDS = GRACE_KEEP_FOREVER;
  constexpr const char *DEFAULT_SOCKET_NAME = "wayland-sunbeam-isolated";

  struct config_t {
    int grace_seconds = DEFAULT_GRACE_SECONDS;  ///< -1 = keep alive, 0 = stop immediately on stream end, 1..3600 = delay seconds
    bool clipboard_sync = true;
    bool separate_browser_profile = true;
    sunbeam::virtual_display::scale_mode_t scale_mode = sunbeam::virtual_display::scale_mode_t::auto_scale;
  };

  struct status_t {
    bool supported = false;
    bool running = false;  ///< Headless KWin session is currently alive (possibly in background)
    bool active_stream = false;  ///< Active stream is currently targeting this isolated session
    std::string socket_name = DEFAULT_SOCKET_NAME;
    int grace_seconds = DEFAULT_GRACE_SECONDS;
    bool clipboard_sync = true;
    bool separate_browser_profile = true;
    sunbeam::virtual_display::scale_mode_t scale_mode = sunbeam::virtual_display::scale_mode_t::auto_scale;
    double effective_scale = 1.0;
  };

  // --- Pure testable helpers ---

  int clamp_grace_seconds(int seconds);
  std::uint32_t map_vk_to_linux_key(std::uint16_t vk_code, bool extended = false);
  std::optional<std::uint32_t> map_mouse_button_to_linux(int button);
  std::vector<std::uint32_t> utf8_to_xkb_keysyms(std::string_view utf8);
  std::uint64_t fnv1a_64(std::string_view data);
  std::string build_browser_wrapper_script(
    std::string_view browser_name,
    std::string_view real_binary,
    bool is_firefox,
    std::string_view profile_dir,
    std::string_view flag_file
  );
  std::string build_isolated_dbus_session_config(
    std::string_view base_session_conf,
    std::string_view override_service_dir
  );
  std::pair<double, double> map_abs_to_logical(
    const platf::touch_port_t &tp,
    float x,
    float y,
    int logical_w,
    int logical_h
  );

  // --- Runtime lifecycle & control ---

  void start();
  void stop();

  bool is_supported();
  bool is_running();
  bool is_active_stream();
  std::string active_wayland_display();

  config_t get_config();
  void set_config(const config_t &cfg);
  status_t get_status();

  void set_state_change_callback(std::function<void()> cb);

  void on_session_start(int width, int height);
  void on_stream_detached();
  void on_session_stop(bool force_close = false);
  void stop_session_now();

  // --- Isolated Wayland input injection (org_kde_kwin_fake_input) ---

  void move_mouse(int dx, int dy);
  void abs_mouse(const platf::touch_port_t &tp, float x, float y);
  void button_mouse(int button, bool release);
  void scroll(int high_res_distance);
  void hscroll(int high_res_distance);
  void keyboard_update(std::uint16_t modcode, bool release, std::uint8_t flags, bool extended = false);
  void unicode(const char *utf8, int size);
  void touch_update(const platf::touch_port_t &tp, const platf::touch_input_t &touch);

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_supported_override(std::optional<bool> supported);
    void set_running_override(std::optional<bool> running);
    void set_active_stream_override(std::optional<bool> active_stream);
    void reset();
  }  // namespace testing
#endif
}  // namespace sunbeam::isolated_session
