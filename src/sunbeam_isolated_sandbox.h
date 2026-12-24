/**
 * @file src/sunbeam_isolated_sandbox.h
 * @brief Isolated nested KWin compositor spawning, XDG/browser profile/D-Bus setup,
 *        Wayland socket readiness probing, kscreen sizing, and clipboard bridge lifecycle.
 */
#pragma once

// standard includes
#include <mutex>
#include <string>
#include <string_view>

#ifdef __linux__
  #include <sys/types.h>
#endif

namespace sunbeam::isolated_session::sandbox {
  // --- Pure testable configuration builders ---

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

  /**
   * @brief Manages the isolated nested kwin_wayland compositor, XDG sandbox files,
   *        output sizing via kscreen-doctor, and bidirectional clipboard bridge process.
   */
  class controller_t {
  public:
    controller_t() = default;
    ~controller_t() = default;

    controller_t(const controller_t &) = delete;
    controller_t &operator=(const controller_t &) = delete;
    controller_t(controller_t &&) = delete;
    controller_t &operator=(controller_t &&) = delete;

    bool is_supported() const;
    bool is_compositor_alive() const;

    void ensure_env_files(bool separate_browser_profile);
    void sync_browser_profile_flag_file(bool enabled);

    bool spawn_compositor(std::string_view socket_name, int width, int height, double scale);
    void configure_output(std::string_view socket_name, int width, int height, double scale);

    void start_clipboard_bridge_if_enabled(std::string_view socket_name, bool clipboard_sync_enabled, bool running);
    void stop_clipboard_bridge();
    void teardown_compositor(std::string_view socket_name);

  private:
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    mutable std::mutex mutex_;
    pid_t session_pgid_ = -1;
    pid_t clipboard_pgid_ = -1;
#endif
  };
}  // namespace sunbeam::isolated_session::sandbox
