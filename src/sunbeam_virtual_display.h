/**
 * @file src/sunbeam_virtual_display.h
 * @brief Built-in virtual display management (KDE/KWin on Linux; SudoVDA / MTT VDD on Windows).
 */
#pragma once

// standard includes
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace sunbeam::virtual_display {
  enum class backend_t {
    none,
    kwin,
    sudovda,
    mtt_vdd,
  };

  enum class scale_mode_t {
    auto_scale,
    s100,
    s125,
    s150,
    s175,
    s200,
  };

  struct config_t {
    bool enabled = true;
    scale_mode_t scale_mode = scale_mode_t::auto_scale;
    int grace_seconds = 20;  ///< -1 = keep until Sunbeam exits, 0 = immediate removal, 1..300 = delay seconds
    std::string name = "Stream";  ///< Output name becomes "Virtual-" + name on Linux (default: "Virtual-Stream")
  };

  struct status_t {
    bool supported = false;
    backend_t backend = backend_t::none;
    bool enabled = true;
    bool active = false;
    std::string output_name = "Virtual-Stream";
    scale_mode_t scale_mode = scale_mode_t::auto_scale;
    double effective_scale = 1.0;
    int grace_seconds = 20;
  };

  constexpr int MIN_GRACE_SECONDS = 0;
  constexpr int MAX_GRACE_SECONDS = 300;
  constexpr int DEFAULT_GRACE_SECONDS = 20;
  constexpr int GRACE_KEEP_FOREVER = -1;

  // --- Pure testable helpers ---

  std::string_view backend_to_string(backend_t backend);
  std::string_view scale_mode_to_string(scale_mode_t mode);
  bool parse_scale_mode(std::string_view raw, scale_mode_t &out);

  double resolve_scale_factor(scale_mode_t mode, int width, int height);
  std::string format_scale_arg(double scale);
  int dpi_scale_percent_from_factor(double scale);
  int compute_windows_dpi_relative_step(int min_relative, int max_relative, int target_percent);
  bool is_mtt_vdd_display_name(std::string_view friendly_name, std::string_view device_string);
  int clamp_grace_seconds(int seconds);

  std::string virtual_output_name(std::string_view name = "Stream");
  std::string effective_output_name(const std::string &configured_output_name);

  bool is_legacy_stream_screen_cmd(std::string_view cmd);

  std::string strip_ansi_escapes(std::string_view input);
  bool output_exists_in_kscreen(std::string_view kscreen_output, std::string_view output_name);
  std::string parse_kscreen_mode_id(std::string_view kscreen_output, std::string_view output_name, int width, int height);

  // --- Runtime lifecycle & control ---

  void start();
  void stop();

  bool is_supported();
  backend_t active_backend();
  std::string active_device_name();
  config_t get_config();
  void set_config(const config_t &cfg);
  status_t get_status();

  void set_state_change_callback(std::function<void()> cb);

  void on_session_start(int width, int height, int refresh_rate = 60);
  void on_session_stop();

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_supported_override(std::optional<bool> supported);
    void set_active_override(std::optional<bool> active);
    void reset();
  }  // namespace testing
#endif
}  // namespace sunbeam::virtual_display
