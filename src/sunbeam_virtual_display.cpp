/**
 * @file src/sunbeam_virtual_display.cpp
 * @brief Built-in KDE/KWin virtual display management (replaces external StreamScreen helper).
 */

// local includes
#include "sunbeam_virtual_display.h"

#include "logging.h"

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef SUNSHINE_BUILD_KWIN
  #include <fcntl.h>
  #include <poll.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
  #include <wayland-client.h>

  // generated protocol header
  #include <zkde-screencast-unstable-v1.h>
#elif defined(_WIN32)
  // clang-format off
  #include <windows.h>
  #include <setupapi.h>
  // clang-format on
  #include "platform/windows/sudovda_ioctl.h"
  #include "platform/windows/utf_utils.h"
#endif

namespace sunbeam::virtual_display {
  namespace {
    struct runtime_state_t {
      std::mutex mutex;
      config_t config {};
      bool started = false;
      bool active = false;
      bool session_active = false;
      int last_width = 0;
      int last_height = 0;
      int last_refresh_rate = 60;
      double effective_scale = 1.0;
      std::string active_device_name;
      std::function<void()> on_state_change;

      // Grace timer coordination
      std::condition_variable timer_cv;
      bool timer_armed = false;
      uint64_t timer_generation = 0;
      std::chrono::steady_clock::time_point timer_deadline {};
      bool timer_stop = false;
      std::thread timer_thread;

#ifdef SUNSHINE_BUILD_KWIN
      std::mutex wayland_mutex;
      std::thread holder_thread;
      int wakeup_pipe[2] {-1, -1};
      std::atomic<bool> holder_stop {false};
      std::atomic<int> holder_state {0};  // 0 = waiting, 1 = created, -1 = failed/closed
      std::atomic<bool> holder_running {false};
#elif defined(_WIN32)
      std::mutex win_mutex;
      backend_t win_backend = backend_t::none;
      HANDLE sudovda_handle = INVALID_HANDLE_VALUE;
      bool sudovda_monitor_added = false;
      LUID active_adapter_luid {};
      UINT active_source_id = 0;
      bool has_active_source = false;
      std::condition_variable ping_cv;
      std::mutex ping_mutex;
      bool ping_stop = false;
      std::thread ping_thread;
#endif

#ifdef SUNSHINE_TESTS
      std::optional<bool> supported_override;
      std::optional<bool> active_override;
#endif
    };

    runtime_state_t &state() {
      static runtime_state_t instance;
      return instance;
    }

    void notify_state_changed() {
      std::function<void()> cb;
      {
        std::lock_guard lg {state().mutex};
        cb = state().on_state_change;
      }
      if (cb) {
        cb();
      }
    }

    bool equals_case_insensitive_contains(std::string_view haystack, std::string_view needle) {
      if (needle.empty() || haystack.size() < needle.size()) {
        return false;
      }
      auto it = std::search(
        haystack.begin(),
        haystack.end(),
        needle.begin(),
        needle.end(),
        [](char a, char b) {
          return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        }
      );
      return it != haystack.end();
    }

    bool token_matches_output_name(std::string_view line, std::string_view output_name) {
      if (output_name.empty()) {
        return false;
      }
      std::size_t pos = 0;
      while (pos < line.size()) {
        while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) {
          ++pos;
        }
        std::size_t end = pos;
        while (end < line.size() && !std::isspace(static_cast<unsigned char>(line[end]))) {
          ++end;
        }
        if (line.substr(pos, end - pos) == output_name) {
          return true;
        }
        pos = end;
      }
      return false;
    }

#ifdef SUNSHINE_BUILD_KWIN
    struct cmd_result_t {
      int exit_code = -1;
      std::string output;
    };

    cmd_result_t run_exec_capture(const std::vector<std::string> &args) {
      cmd_result_t result;
      if (args.empty()) {
        return result;
      }
      int pipefd[2] {-1, -1};
      if (pipe2(pipefd, O_CLOEXEC) != 0) {
        return result;
      }
      const pid_t pid = fork();
      if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return result;
      }
      if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (const auto &a : args) {
          argv.push_back(const_cast<char *>(a.c_str()));
        }
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
      }

      close(pipefd[1]);
      std::array<char, 4096> buf {};
      ssize_t n = 0;
      while ((n = read(pipefd[0], buf.data(), buf.size())) > 0) {
        result.output.append(buf.data(), static_cast<std::size_t>(n));
      }
      close(pipefd[0]);

      int status = 0;
      while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
          return result;
        }
      }
      if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
      }
      return result;
    }

    bool read_file_trimmed(const std::filesystem::path &p, std::string &out) {
      std::ifstream in(p);
      if (!in) {
        return false;
      }
      std::getline(in, out);
      while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
      }
      return !out.empty();
    }

    void stop_legacy_stream_screen_helper() {
      const char *run_dir = std::getenv("XDG_RUNTIME_DIR");
      const std::filesystem::path run = (run_dir && run_dir[0] != '\0') ? run_dir : "/tmp";
      const char *home_dir = std::getenv("HOME");
      if (!home_dir || home_dir[0] == '\0') {
        return;
      }
      const std::filesystem::path helper_bin = std::filesystem::path(home_dir) / ".local" / "bin" / "stream-screen";
      const std::filesystem::path pend_file = run / "stream-screen.pending";
      const std::filesystem::path pid_file = run / "stream-screen.pid";

      std::error_code ec;
      std::string pend_str;
      if (read_file_trimmed(pend_file, pend_str)) {
        std::filesystem::remove(pend_file, ec);
        char *endp = nullptr;
        const long pend_pid = std::strtol(pend_str.c_str(), &endp, 10);
        if (endp != pend_str.c_str() && pend_pid > 1) {
          kill(static_cast<pid_t>(pend_pid), SIGTERM);
        }
      }

      std::string pid_str;
      if (!read_file_trimmed(pid_file, pid_str)) {
        return;
      }
      char *endp = nullptr;
      const long pid_val = std::strtol(pid_str.c_str(), &endp, 10);
      if (endp == pid_str.c_str() || pid_val <= 1) {
        std::filesystem::remove(pid_file, ec);
        return;
      }

      const std::filesystem::path exe_link = std::filesystem::path("/proc") / std::to_string(pid_val) / "exe";
      const auto exe_target = std::filesystem::read_symlink(exe_link, ec);
      if (!ec && exe_target == helper_bin) {
        BOOST_LOG(info) << "Sunbeam virtual display: stopping legacy stream-screen helper (pid=" << pid_val << ")";
        kill(static_cast<pid_t>(pid_val), SIGTERM);
        for (int i = 0; i < 20; ++i) {
          if (!std::filesystem::exists(std::filesystem::path("/proc") / std::to_string(pid_val), ec)) {
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
      }
      std::filesystem::remove(pid_file, ec);
    }

    struct wayland_ctx_t {
      struct zkde_screencast_unstable_v1 *screencast = nullptr;
      uint32_t screencast_ver = 0;
      std::atomic<int> *holder_state = nullptr;
    };

    void on_registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
      auto *ctx = static_cast<wayland_ctx_t *>(data);
      if (std::strcmp(iface, zkde_screencast_unstable_v1_interface.name) == 0) {
        ctx->screencast_ver = std::min<uint32_t>(ver, 4);
        ctx->screencast = static_cast<struct zkde_screencast_unstable_v1 *>(
          wl_registry_bind(reg, name, &zkde_screencast_unstable_v1_interface, ctx->screencast_ver)
        );
      }
    }

    void on_registry_remove(void * /*data*/, struct wl_registry * /*reg*/, uint32_t /*name*/) {}

    constexpr struct wl_registry_listener k_registry_listener {
      on_registry_global,
      on_registry_remove,
    };

    void on_stream_closed(void *data, struct zkde_screencast_stream_unstable_v1 * /*s*/) {
      auto *ctx = static_cast<wayland_ctx_t *>(data);
      BOOST_LOG(info) << "Sunbeam virtual display: KWin closed virtual output stream";
      if (ctx->holder_state) {
        ctx->holder_state->store(-1, std::memory_order_release);
      }
    }

    void on_stream_created(void *data, struct zkde_screencast_stream_unstable_v1 * /*s*/, uint32_t node) {
      auto *ctx = static_cast<wayland_ctx_t *>(data);
      BOOST_LOG(info) << "Sunbeam virtual display: KWin created virtual output (node=" << node << ")";
      if (ctx->holder_state) {
        ctx->holder_state->store(1, std::memory_order_release);
      }
    }

    void on_stream_failed(void *data, struct zkde_screencast_stream_unstable_v1 * /*s*/, const char *error) {
      auto *ctx = static_cast<wayland_ctx_t *>(data);
      BOOST_LOG(warning) << "Sunbeam virtual display: KWin failed to create virtual output: "
                         << (error ? error : "unknown error");
      if (ctx->holder_state) {
        ctx->holder_state->store(-1, std::memory_order_release);
      }
    }

    void on_stream_serial(
      void * /*data*/,
      struct zkde_screencast_stream_unstable_v1 * /*s*/,
      uint32_t /*object_serial_hi*/,
      uint32_t /*object_serial_low*/
    ) {}

    constexpr struct zkde_screencast_stream_unstable_v1_listener k_stream_listener {
      on_stream_closed,
      on_stream_created,
      on_stream_failed,
      on_stream_serial,
    };

    void wake_holder_locked(runtime_state_t &st) {
      st.holder_stop.store(true, std::memory_order_release);
      if (st.wakeup_pipe[1] >= 0) {
        const char byte = 1;
        const auto written = write(st.wakeup_pipe[1], &byte, 1);
        (void) written;
      }
    }

    void close_wakeup_pipe_locked(runtime_state_t &st) {
      if (st.wakeup_pipe[0] >= 0) {
        close(st.wakeup_pipe[0]);
        st.wakeup_pipe[0] = -1;
      }
      if (st.wakeup_pipe[1] >= 0) {
        close(st.wakeup_pipe[1]);
        st.wakeup_pipe[1] = -1;
      }
    }

    void stop_holder_blocking() {
      auto &st = state();
      std::thread to_join;
      {
        std::lock_guard wlg {st.wayland_mutex};
        if (st.holder_thread.joinable()) {
          wake_holder_locked(st);
          to_join = std::move(st.holder_thread);
        }
      }
      if (to_join.joinable()) {
        to_join.join();
      }
      {
        std::lock_guard wlg {st.wayland_mutex};
        close_wakeup_pipe_locked(st);
        st.holder_running.store(false, std::memory_order_release);
      }
    }

    bool start_holder(const std::string &name, int width, int height) {
      auto &st = state();
      std::lock_guard wlg {st.wayland_mutex};
      if (st.holder_thread.joinable() && st.holder_running.load(std::memory_order_acquire) &&
          st.holder_state.load(std::memory_order_acquire) >= 0) {
        return true;
      }
      if (st.holder_thread.joinable()) {
        wake_holder_locked(st);
        st.holder_thread.join();
        close_wakeup_pipe_locked(st);
      }

      if (pipe2(st.wakeup_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        BOOST_LOG(warning) << "Sunbeam virtual display: failed to create wakeup pipe";
        return false;
      }
      const int wake_rd = st.wakeup_pipe[0];
      st.holder_stop.store(false, std::memory_order_release);
      st.holder_state.store(0, std::memory_order_release);
      st.holder_running.store(true, std::memory_order_release);

      st.holder_thread = std::thread([&st, name, width, height, wake_rd]() {
        struct wl_display *dpy = wl_display_connect(nullptr);
        if (!dpy) {
          BOOST_LOG(warning) << "Sunbeam virtual display: could not connect to Wayland display";
          st.holder_state.store(-1, std::memory_order_release);
          st.holder_running.store(false, std::memory_order_release);
          return;
        }

        wayland_ctx_t ctx;
        ctx.holder_state = &st.holder_state;

        struct wl_registry *reg = wl_display_get_registry(dpy);
        wl_registry_add_listener(reg, &k_registry_listener, &ctx);
        wl_display_roundtrip(dpy);

        if (!ctx.screencast) {
          BOOST_LOG(warning) << "Sunbeam virtual display: KWin did not offer zkde_screencast_unstable_v1 "
                                "(check .desktop permission file)";
          st.holder_state.store(-1, std::memory_order_release);
          wl_registry_destroy(reg);
          wl_display_disconnect(dpy);
          st.holder_running.store(false, std::memory_order_release);
          return;
        }

        const wl_fixed_t wl_scale = wl_fixed_from_double(1.0);
        struct zkde_screencast_stream_unstable_v1 *stream = nullptr;
        if (ctx.screencast_ver >= 4) {
          stream = zkde_screencast_unstable_v1_stream_virtual_output_with_description(
            ctx.screencast,
            name.c_str(),
            name.c_str(),
            width,
            height,
            wl_scale,
            ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_EMBEDDED
          );
        } else {
          stream = zkde_screencast_unstable_v1_stream_virtual_output(
            ctx.screencast,
            name.c_str(),
            width,
            height,
            wl_scale,
            ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_EMBEDDED
          );
        }
        zkde_screencast_stream_unstable_v1_add_listener(stream, &k_stream_listener, &ctx);

        struct pollfd fds[2];
        fds[0].fd = wl_display_get_fd(dpy);
        fds[0].events = POLLIN;
        fds[1].fd = wake_rd;
        fds[1].events = POLLIN;

        while (!st.holder_stop.load(std::memory_order_acquire) &&
               st.holder_state.load(std::memory_order_acquire) >= 0) {
          if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
            break;
          }
          const int pr = poll(fds, 2, 50);
          if (pr < 0) {
            if (errno == EINTR) {
              continue;
            }
            break;
          }
          if (fds[1].revents & POLLIN) {
            break;
          }
          if (fds[0].revents & (POLLERR | POLLHUP)) {
            break;
          }
          if (fds[0].revents & POLLIN) {
            if (wl_display_dispatch(dpy) < 0) {
              break;
            }
          }
        }

        if (stream) {
          zkde_screencast_stream_unstable_v1_close(stream);
          wl_display_roundtrip(dpy);
        }
        if (ctx.screencast) {
          zkde_screencast_unstable_v1_destroy(ctx.screencast);
        }
        if (reg) {
          wl_registry_destroy(reg);
        }
        wl_display_disconnect(dpy);

        st.holder_running.store(false, std::memory_order_release);
        bool was_active = false;
        {
          std::lock_guard lg {st.mutex};
          if (st.active) {
            st.active = false;
            was_active = true;
          }
        }
        if (was_active) {
          notify_state_changed();
        }
      });

      return true;
    }

    bool apply_kscreen_scale_only(const std::string &out_name, double scale) {
      const std::string scale_arg = format_scale_arg(scale);
      const auto res = run_exec_capture({"kscreen-doctor", std::format("output.{}.scale.{}", out_name, scale_arg)});
      if (res.exit_code != 0) {
        BOOST_LOG(warning) << "Sunbeam virtual display: failed to set scale " << scale_arg
                           << " on [" << out_name << "]: " << res.output;
        return false;
      }
      BOOST_LOG(info) << "Sunbeam virtual display: applied scale " << scale_arg << " on [" << out_name << "]";
      return true;
    }

    bool configure_kscreen_mode_and_scale(const std::string &out_name, int width, int height, double scale) {
      auto kscreen_info = run_exec_capture({"kscreen-doctor", "-o"});
      std::string mode_id = parse_kscreen_mode_id(kscreen_info.output, out_name, width, height);
      if (mode_id.empty()) {
        const auto add_res = run_exec_capture({
          "kscreen-doctor",
          std::format("output.{}.addCustomMode.{}.{}.60000.full", out_name, width, height),
        });
        if (add_res.exit_code != 0) {
          BOOST_LOG(warning) << "Sunbeam virtual display: addCustomMode failed for "
                             << width << "x" << height << ": " << add_res.output;
        }
        kscreen_info = run_exec_capture({"kscreen-doctor", "-o"});
        mode_id = parse_kscreen_mode_id(kscreen_info.output, out_name, width, height);
      }

      if (!mode_id.empty()) {
        const auto mode_res = run_exec_capture({
          "kscreen-doctor",
          std::format("output.{}.mode.{}", out_name, mode_id),
        });
        if (mode_res.exit_code == 0) {
          BOOST_LOG(info) << "Sunbeam virtual display: set [" << out_name << "] to "
                          << width << "x" << height << " (mode " << mode_id << ")";
        } else {
          BOOST_LOG(warning) << "Sunbeam virtual display: failed to set mode " << mode_id
                             << " on [" << out_name << "]: " << mode_res.output;
        }
      } else {
        BOOST_LOG(warning) << "Sunbeam virtual display: no mode found for " << width << "x" << height
                           << " on [" << out_name << "]";
      }

      return apply_kscreen_scale_only(out_name, scale);
    }

    void teardown_virtual_output_now() {
      stop_holder_blocking();
      bool changed = false;
      {
        std::lock_guard lg {state().mutex};
        if (state().active || !state().active_device_name.empty()) {
          state().active = false;
          state().active_device_name.clear();
          changed = true;
        }
      }
      if (changed) {
        BOOST_LOG(info) << "Sunbeam virtual display: virtual output removed";
        notify_state_changed();
      }
    }
#elif defined(_WIN32)
    // Deterministic GUID identifying Sunbeam's virtual monitor in SudoVDA.
    constexpr GUID SUNBEAM_VIRTUAL_MONITOR_GUID = {
      0x5b8e4f10,
      0x9c2a,
      0x4d3b,
      {0x8e, 0x11, 0x55, 0x73, 0x75, 0x6e, 0x62, 0x6d},
    };

    constexpr auto DISPLAYCONFIG_GET_DPI_SCALE = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3);
    constexpr auto DISPLAYCONFIG_SET_DPI_SCALE = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4);

    struct displayconfig_dpi_scale_get_t {
      DISPLAYCONFIG_DEVICE_INFO_HEADER header;
      std::int32_t min_scale_rel;
      std::int32_t cur_scale_rel;
      std::int32_t max_scale_rel;
    };

    struct displayconfig_dpi_scale_set_t {
      DISPLAYCONFIG_DEVICE_INFO_HEADER header;
      std::int32_t scale_rel;
    };

    HANDLE open_sudovda_device() {
      HDEVINFO dev_info = SetupDiGetClassDevsA(
        &sudovda::INTERFACE_GUID,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
      );
      if (dev_info == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
      }

      HANDLE handle = INVALID_HANDLE_VALUE;
      SP_DEVICE_INTERFACE_DATA iface_data {};
      iface_data.cbSize = sizeof(iface_data);

      for (DWORD i = 0; SetupDiEnumDeviceInterfaces(dev_info, nullptr, &sudovda::INTERFACE_GUID, i, &iface_data); ++i) {
        DWORD detail_size = 0;
        SetupDiGetDeviceInterfaceDetailA(dev_info, &iface_data, nullptr, 0, &detail_size, nullptr);
        if (detail_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A)) {
          continue;
        }
        std::vector<std::uint8_t> buf(detail_size, 0);
        auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_A *>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (SetupDiGetDeviceInterfaceDetailA(dev_info, &iface_data, detail, detail_size, &detail_size, nullptr)) {
          HANDLE candidate = CreateFileA(
            detail->DevicePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
            nullptr
          );
          if (candidate != nullptr && candidate != INVALID_HANDLE_VALUE) {
            handle = candidate;
            break;
          }
        }
      }

      SetupDiDestroyDeviceInfoList(dev_info);
      return handle;
    }

    bool sudovda_check_compatible(HANDLE handle) {
      sudovda::get_protocol_version_out_t out {};
      DWORD bytes_returned = 0;
      if (!DeviceIoControl(
            handle,
            sudovda::IOCTL_GET_PROTOCOL_VERSION,
            nullptr,
            0,
            &out,
            sizeof(out),
            &bytes_returned,
            nullptr
          )) {
        return false;
      }
      return sudovda::is_protocol_compatible(out.version);
    }

    bool sudovda_ping(HANDLE handle) {
      DWORD bytes_returned = 0;
      return DeviceIoControl(
               handle,
               sudovda::IOCTL_DRIVER_PING,
               nullptr,
               0,
               nullptr,
               0,
               &bytes_returned,
               nullptr
             ) != FALSE;
    }

    UINT sudovda_get_watchdog_timeout_seconds(HANDLE handle) {
      sudovda::get_watchdog_out_t out {};
      DWORD bytes_returned = 0;
      if (!DeviceIoControl(
            handle,
            sudovda::IOCTL_GET_WATCHDOG,
            nullptr,
            0,
            &out,
            sizeof(out),
            &bytes_returned,
            nullptr
          )) {
        return 10;
      }
      return out.timeout > 0 ? out.timeout : 10;
    }

    void stop_sudovda_ping_thread() {
      std::thread to_join;
      {
        auto &st = state();
        std::lock_guard pg {st.ping_mutex};
        st.ping_stop = true;
        st.ping_cv.notify_all();
        to_join = std::move(st.ping_thread);
      }
      if (to_join.joinable()) {
        to_join.join();
      }
    }

    void start_sudovda_ping_thread(UINT timeout_seconds) {
      stop_sudovda_ping_thread();
      const auto clamped_sec = (std::max)(UINT {3}, timeout_seconds);
      const auto interval = (std::max)(
        std::chrono::milliseconds(1000),
        std::chrono::milliseconds((static_cast<long long>(clamped_sec) * 1000) / 3)
      );
      auto &st = state();
      std::lock_guard pg {st.ping_mutex};
      st.ping_stop = false;
      st.ping_thread = std::thread([interval]() {
        auto &s = state();
        while (true) {
          {
            std::unique_lock ul {s.ping_mutex};
            if (s.ping_cv.wait_for(ul, interval, [&s]() {
                  return s.ping_stop;
                })) {
              return;
            }
          }
          std::lock_guard wg {s.win_mutex};
          if (s.sudovda_handle != INVALID_HANDLE_VALUE && s.sudovda_monitor_added) {
            sudovda_ping(s.sudovda_handle);
          }
        }
      });
    }

    struct win_display_match_t {
      std::string device_name;
      LUID adapter_luid {};
      UINT source_id = 0;
    };

    bool find_sudovda_display_path(const sudovda::add_out_t &added, win_display_match_t &out_match) {
      UINT path_count = 0;
      UINT mode_count = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return false;
      }
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return false;
      }
      for (const auto &path : paths) {
        if (path.targetInfo.id != added.target_id) {
          continue;
        }
        if (path.targetInfo.adapterId.LowPart != added.adapter_luid.LowPart ||
            path.targetInfo.adapterId.HighPart != added.adapter_luid.HighPart) {
          continue;
        }
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name {};
        source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source_name.header.size = sizeof(source_name);
        source_name.header.adapterId = path.sourceInfo.adapterId;
        source_name.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) {
          return false;
        }
        out_match.device_name = utf_utils::to_utf8(source_name.viewGdiDeviceName);
        out_match.adapter_luid = path.sourceInfo.adapterId;
        out_match.source_id = path.sourceInfo.id;
        return !out_match.device_name.empty();
      }
      return false;
    }

    bool find_mtt_vdd_display(win_display_match_t &out_match) {
      UINT path_count = 0;
      UINT mode_count = 0;
      if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return false;
      }
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return false;
      }
      for (const auto &path : paths) {
        DISPLAYCONFIG_TARGET_DEVICE_NAME target_name {};
        target_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target_name.header.size = sizeof(target_name);
        target_name.header.adapterId = path.targetInfo.adapterId;
        target_name.header.id = path.targetInfo.id;
        std::string friendly;
        if (DisplayConfigGetDeviceInfo(&target_name.header) == ERROR_SUCCESS) {
          friendly = utf_utils::to_utf8(target_name.monitorFriendlyDeviceName);
        }

        DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name {};
        source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source_name.header.size = sizeof(source_name);
        source_name.header.adapterId = path.sourceInfo.adapterId;
        source_name.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) {
          continue;
        }

        DISPLAY_DEVICEW dd {};
        dd.cb = sizeof(dd);
        std::string dev_string;
        if (EnumDisplayDevicesW(source_name.viewGdiDeviceName, 0, &dd, 0)) {
          dev_string = utf_utils::to_utf8(dd.DeviceString);
        }
        if (is_mtt_vdd_display_name(friendly, dev_string)) {
          out_match.device_name = utf_utils::to_utf8(source_name.viewGdiDeviceName);
          out_match.adapter_luid = path.sourceInfo.adapterId;
          out_match.source_id = path.sourceInfo.id;
          return !out_match.device_name.empty();
        }
      }
      return false;
    }

    bool apply_windows_dpi_scale(const LUID &adapter_luid, UINT source_id, double scale) {
      displayconfig_dpi_scale_get_t get_req {};
      get_req.header.type = DISPLAYCONFIG_GET_DPI_SCALE;
      get_req.header.size = sizeof(get_req);
      get_req.header.adapterId = adapter_luid;
      get_req.header.id = source_id;
      if (DisplayConfigGetDeviceInfo(&get_req.header) != ERROR_SUCCESS) {
        BOOST_LOG(debug) << "Sunbeam virtual display: failed to query Windows DPI scale";
        return false;
      }

      const int target_pct = dpi_scale_percent_from_factor(scale);
      const int rel = compute_windows_dpi_relative_step(
        get_req.min_scale_rel,
        get_req.max_scale_rel,
        target_pct
      );

      displayconfig_dpi_scale_set_t set_req {};
      set_req.header.type = DISPLAYCONFIG_SET_DPI_SCALE;
      set_req.header.size = sizeof(set_req);
      set_req.header.adapterId = adapter_luid;
      set_req.header.id = source_id;
      set_req.scale_rel = rel;
      const LONG rc = DisplayConfigSetDeviceInfo(&set_req.header);
      if (rc != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "Sunbeam virtual display: failed to set Windows DPI scale to " << target_pct << "% (err=" << rc << ")";
        return false;
      }
      BOOST_LOG(info) << "Sunbeam virtual display: applied Windows DPI scale " << target_pct << "% (rel=" << rel << ")";
      return true;
    }

    bool apply_mtt_vdd_mode(const std::string &device_name, int width, int height, int refresh_rate) {
      const std::wstring dev_w = utf_utils::from_utf8(device_name);
      DEVMODEW best {};
      bool found_exact = false;
      bool found_dim = false;
      int best_hz_diff = 1000000;

      DEVMODEW dm {};
      dm.dmSize = sizeof(dm);
      for (DWORD i = 0; EnumDisplaySettingsExW(dev_w.c_str(), i, &dm, 0); ++i) {
        if (static_cast<int>(dm.dmPelsWidth) == width && static_cast<int>(dm.dmPelsHeight) == height) {
          const int hz_diff = std::abs(static_cast<int>(dm.dmDisplayFrequency) - refresh_rate);
          if (!found_dim || hz_diff < best_hz_diff) {
            best = dm;
            best_hz_diff = hz_diff;
            found_dim = true;
            if (hz_diff == 0) {
              found_exact = true;
              break;
            }
          }
        }
        dm = {};
        dm.dmSize = sizeof(dm);
      }

      if (!found_dim && !found_exact) {
        BOOST_LOG(warning) << "Sunbeam virtual display (MTT VDD): mode " << width << "x" << height << "@" << refresh_rate
                           << "Hz not found on [" << device_name
                           << "]; add it to C:\\VirtualDisplayDriver\\vdd_settings.xml for exact matching";
        return false;
      }

      best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
      const LONG rc = ChangeDisplaySettingsExW(dev_w.c_str(), &best, nullptr, CDS_UPDATEREGISTRY, nullptr);
      if (rc != DISP_CHANGE_SUCCESSFUL) {
        BOOST_LOG(warning) << "Sunbeam virtual display (MTT VDD): ChangeDisplaySettingsExW failed (rc=" << rc << ")";
        return false;
      }
      BOOST_LOG(info) << "Sunbeam virtual display (MTT VDD): set [" << device_name << "] to "
                      << best.dmPelsWidth << "x" << best.dmPelsHeight << "@" << best.dmDisplayFrequency << "Hz";
      return true;
    }

    backend_t probe_windows_backend() {
      HANDLE h = open_sudovda_device();
      if (h != INVALID_HANDLE_VALUE) {
        const bool ok = sudovda_check_compatible(h);
        CloseHandle(h);
        if (ok) {
          return backend_t::sudovda;
        }
      }
      win_display_match_t match;
      if (find_mtt_vdd_display(match)) {
        return backend_t::mtt_vdd;
      }
      return backend_t::none;
    }

    void teardown_virtual_output_now() {
      stop_sudovda_ping_thread();
      {
        auto &st = state();
        std::lock_guard wg {st.win_mutex};
        if (st.sudovda_handle != INVALID_HANDLE_VALUE) {
          if (st.sudovda_monitor_added) {
            sudovda::remove_params_t params {SUNBEAM_VIRTUAL_MONITOR_GUID};
            DWORD bytes_returned = 0;
            DeviceIoControl(
              st.sudovda_handle,
              sudovda::IOCTL_REMOVE_VIRTUAL_DISPLAY,
              &params,
              sizeof(params),
              nullptr,
              0,
              &bytes_returned,
              nullptr
            );
            st.sudovda_monitor_added = false;
          }
          CloseHandle(st.sudovda_handle);
          st.sudovda_handle = INVALID_HANDLE_VALUE;
        }
        st.has_active_source = false;
        st.active_source_id = 0;
        st.active_adapter_luid = {};
      }
      bool changed = false;
      {
        std::lock_guard lg {state().mutex};
        if (state().active || !state().active_device_name.empty()) {
          state().active = false;
          state().active_device_name.clear();
          changed = true;
        }
      }
      if (changed) {
        BOOST_LOG(info) << "Sunbeam virtual display: virtual output removed";
        notify_state_changed();
      }
    }
#else
    void teardown_virtual_output_now() {
      bool changed = false;
      {
        std::lock_guard lg {state().mutex};
        if (state().active || !state().active_device_name.empty()) {
          state().active = false;
          state().active_device_name.clear();
          changed = true;
        }
      }
      if (changed) {
        notify_state_changed();
      }
    }
#endif

    void timer_loop() {
      auto &st = state();
      while (true) {
        uint64_t fired_gen = 0;
        {
          std::unique_lock ul {st.mutex};
          st.timer_cv.wait(ul, [&st]() {
            return st.timer_stop || st.timer_armed;
          });
          if (st.timer_stop) {
            return;
          }
          const auto deadline = st.timer_deadline;
          const uint64_t gen = st.timer_generation;
          const bool cancelled = st.timer_cv.wait_until(ul, deadline, [&st, gen]() {
            return st.timer_stop || !st.timer_armed || st.timer_generation != gen;
          });
          if (st.timer_stop) {
            return;
          }
          if (cancelled || !st.timer_armed || st.timer_generation != gen) {
            continue;
          }
          st.timer_armed = false;
          fired_gen = gen;
        }
        (void) fired_gen;
        BOOST_LOG(info) << "Sunbeam virtual display: grace period expired; removing virtual output";
        teardown_virtual_output_now();
      }
    }
  }  // namespace

  std::string_view backend_to_string(backend_t backend) {
    switch (backend) {
      case backend_t::none:
        return "none";
      case backend_t::kwin:
        return "kwin";
      case backend_t::sudovda:
        return "sudovda";
      case backend_t::mtt_vdd:
        return "mtt_vdd";
    }
    return "none";
  }

  std::string_view scale_mode_to_string(scale_mode_t mode) {
    switch (mode) {
      case scale_mode_t::auto_scale:
        return "auto";
      case scale_mode_t::s100:
        return "100";
      case scale_mode_t::s125:
        return "125";
      case scale_mode_t::s150:
        return "150";
      case scale_mode_t::s175:
        return "175";
      case scale_mode_t::s200:
        return "200";
    }
    return "auto";
  }

  bool parse_scale_mode(std::string_view raw, scale_mode_t &out) {
    if (raw == "auto") {
      out = scale_mode_t::auto_scale;
      return true;
    }
    if (raw == "100") {
      out = scale_mode_t::s100;
      return true;
    }
    if (raw == "125") {
      out = scale_mode_t::s125;
      return true;
    }
    if (raw == "150") {
      out = scale_mode_t::s150;
      return true;
    }
    if (raw == "175") {
      out = scale_mode_t::s175;
      return true;
    }
    if (raw == "200") {
      out = scale_mode_t::s200;
      return true;
    }
    return false;
  }

  double resolve_scale_factor(scale_mode_t mode, int width, int height) {
    switch (mode) {
      case scale_mode_t::auto_scale: {
        const int short_side = std::min(width, height);
        return short_side >= 1400 ? 1.5 : 1.0;
      }
      case scale_mode_t::s100:
        return 1.0;
      case scale_mode_t::s125:
        return 1.25;
      case scale_mode_t::s150:
        return 1.5;
      case scale_mode_t::s175:
        return 1.75;
      case scale_mode_t::s200:
        return 2.0;
    }
    return 1.0;
  }

  std::string format_scale_arg(double scale) {
    std::string s = std::format("{:.2f}", scale);
    while (!s.empty() && s.back() == '0') {
      s.pop_back();
    }
    if (!s.empty() && s.back() == '.') {
      s.pop_back();
    }
    return s.empty() ? "1" : s;
  }

  int dpi_scale_percent_from_factor(double scale) {
    if (scale >= 1.875) {
      return 200;
    }
    if (scale >= 1.625) {
      return 175;
    }
    if (scale >= 1.375) {
      return 150;
    }
    if (scale >= 1.125) {
      return 125;
    }
    return 100;
  }

  int compute_windows_dpi_relative_step(int min_relative, int max_relative, int target_percent) {
    static constexpr std::array<int, 12> k_steps = {100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500};
    if (min_relative > max_relative) {
      return 0;
    }
    const int recommended_idx = std::clamp(-min_relative, 0, static_cast<int>(k_steps.size()) - 1);
    int target_idx = 0;
    int best_diff = std::abs(k_steps[0] - target_percent);
    for (int i = 1; i < static_cast<int>(k_steps.size()); ++i) {
      const int diff = std::abs(k_steps[i] - target_percent);
      if (diff < best_diff) {
        best_diff = diff;
        target_idx = i;
      }
    }
    return std::clamp(target_idx - recommended_idx, min_relative, max_relative);
  }

  bool is_mtt_vdd_display_name(std::string_view friendly_name, std::string_view device_string) {
    return equals_case_insensitive_contains(friendly_name, "VDD by MTT") ||
           equals_case_insensitive_contains(friendly_name, "Virtual Display Driver") ||
           equals_case_insensitive_contains(friendly_name, "MttVDD") ||
           equals_case_insensitive_contains(friendly_name, "IddSampleDriver") ||
           equals_case_insensitive_contains(device_string, "VDD by MTT") ||
           equals_case_insensitive_contains(device_string, "Virtual Display Driver") ||
           equals_case_insensitive_contains(device_string, "MttVDD") ||
           equals_case_insensitive_contains(device_string, "IddSampleDriver");
  }

  int clamp_grace_seconds(int seconds) {
    if (seconds < 0) {
      return GRACE_KEEP_FOREVER;
    }
    return std::clamp(seconds, MIN_GRACE_SECONDS, MAX_GRACE_SECONDS);
  }

  std::string virtual_output_name(std::string_view name) {
    if (name.empty()) {
      return "Virtual-Stream";
    }
    if (name.starts_with("Virtual-")) {
      return std::string(name);
    }
    return std::string("Virtual-") + std::string(name);
  }

  std::string effective_output_name(const std::string &configured_output_name) {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().supported_override.has_value()) {
        if (!*state().supported_override) {
          return configured_output_name;
        }
        const std::string vname = virtual_output_name(state().config.name);
        if (state().config.enabled) {
          return vname;
        }
        if (configured_output_name == vname) {
          return {};
        }
        return configured_output_name;
      }
    }
#endif
    if (!is_supported()) {
      return configured_output_name;
    }
    config_t cfg;
    std::string active_dev;
    bool is_active = false;
    {
      std::lock_guard lg {state().mutex};
      cfg = state().config;
      is_active = state().active;
      active_dev = state().active_device_name;
    }
#ifdef _WIN32
    // On Windows, only divert capture once the virtual display has been created and enumerated.
    if (cfg.enabled && is_active && !active_dev.empty()) {
      return active_dev;
    }
    return configured_output_name;
#else
    (void) is_active;
    (void) active_dev;
    const std::string vname = virtual_output_name(cfg.name);
    if (cfg.enabled) {
      return vname;
    }
    if (configured_output_name == vname) {
      return {};
    }
    return configured_output_name;
#endif
  }

  bool is_legacy_stream_screen_cmd(std::string_view cmd) {
    return cmd.find("stream-start.sh") != std::string_view::npos ||
           cmd.find("stream-stop.sh") != std::string_view::npos;
  }

  std::string strip_ansi_escapes(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    std::size_t i = 0;
    while (i < input.size()) {
      if (input[i] == '\x1b' && i + 1 < input.size() && input[i + 1] == '[') {
        i += 2;
        while (i < input.size()) {
          const char c = input[i++];
          if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            break;
          }
        }
        continue;
      }
      out.push_back(input[i++]);
    }
    return out;
  }

  bool output_exists_in_kscreen(std::string_view kscreen_output, std::string_view output_name) {
    if (output_name.empty()) {
      return false;
    }
    const std::string clean = strip_ansi_escapes(kscreen_output);
    std::size_t pos = 0;
    while (pos < clean.size()) {
      const std::size_t nl = clean.find('\n', pos);
      const std::string_view line = (nl == std::string::npos)
                                      ? std::string_view(clean).substr(pos)
                                      : std::string_view(clean).substr(pos, nl - pos);
      if (line.starts_with("Output:") && token_matches_output_name(line, output_name)) {
        return true;
      }
      if (nl == std::string::npos) {
        break;
      }
      pos = nl + 1;
    }
    return false;
  }

  std::string parse_kscreen_mode_id(std::string_view kscreen_output, std::string_view output_name, int width, int height) {
    if (output_name.empty() || width <= 0 || height <= 0) {
      return {};
    }
    const std::string clean = strip_ansi_escapes(kscreen_output);
    bool in_target_output = false;
    std::size_t pos = 0;
    while (pos < clean.size()) {
      const std::size_t nl = clean.find('\n', pos);
      const std::string_view line = (nl == std::string::npos)
                                      ? std::string_view(clean).substr(pos)
                                      : std::string_view(clean).substr(pos, nl - pos);
      if (line.starts_with("Output:")) {
        in_target_output = token_matches_output_name(line, output_name);
      } else if (in_target_output) {
        const std::size_t modes_pos = line.find("Modes:");
        if (modes_pos != std::string_view::npos) {
          std::string_view rest = line.substr(modes_pos + 6);
          std::size_t t = 0;
          while (t < rest.size()) {
            while (t < rest.size() && std::isspace(static_cast<unsigned char>(rest[t]))) {
              ++t;
            }
            std::size_t tend = t;
            while (tend < rest.size() && !std::isspace(static_cast<unsigned char>(rest[tend]))) {
              ++tend;
            }
            const std::string_view tok = rest.substr(t, tend - t);
            t = tend;

            const std::size_t colon = tok.find(':');
            const std::size_t x_pos = (colon != std::string_view::npos) ? tok.find('x', colon + 1) : std::string_view::npos;
            const std::size_t at_pos = (x_pos != std::string_view::npos) ? tok.find('@', x_pos + 1) : std::string_view::npos;
            if (colon == std::string_view::npos || x_pos == std::string_view::npos || at_pos == std::string_view::npos) {
              continue;
            }

            const std::string id_str(tok.substr(0, colon));
            const std::string w_str(tok.substr(colon + 1, x_pos - colon - 1));
            const std::string h_str(tok.substr(x_pos + 1, at_pos - x_pos - 1));

            char *w_end = nullptr;
            char *h_end = nullptr;
            const long mw = std::strtol(w_str.c_str(), &w_end, 10);
            const long mh = std::strtol(h_str.c_str(), &h_end, 10);
            if (w_end != w_str.c_str() && *w_end == '\0' && h_end != h_str.c_str() && *h_end == '\0') {
              const long dw = mw - width;
              if (mh == height && dw * dw <= 64) {
                return id_str;
              }
            }
          }
          return {};
        }
      }
      if (nl == std::string::npos) {
        break;
      }
      pos = nl + 1;
    }
    return {};
  }

  backend_t active_backend() {
#ifdef SUNSHINE_BUILD_KWIN
    return is_supported() ? backend_t::kwin : backend_t::none;
#elif defined(_WIN32)
    auto &st = state();
    std::lock_guard wg {st.win_mutex};
    if (st.win_backend != backend_t::none) {
      return st.win_backend;
    }
    st.win_backend = probe_windows_backend();
    return st.win_backend;
#else
    return backend_t::none;
#endif
  }

  std::string active_device_name() {
    std::lock_guard lg {state().mutex};
    if (!state().active) {
      return {};
    }
    if (!state().active_device_name.empty()) {
      return state().active_device_name;
    }
    return virtual_output_name(state().config.name);
  }

  bool is_supported() {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().supported_override.has_value()) {
        return *state().supported_override;
      }
    }
#endif
#ifdef SUNSHINE_BUILD_KWIN
    const char *wl = std::getenv("WAYLAND_DISPLAY");
    if (!wl || wl[0] == '\0') {
      return false;
    }
    const char *desktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (desktop && equals_case_insensitive_contains(desktop, "KDE")) {
      return true;
    }
    const char *kde_full = std::getenv("KDE_FULL_SESSION");
    if (kde_full && kde_full[0] != '\0') {
      return true;
    }
    return false;
#elif defined(_WIN32)
    return active_backend() != backend_t::none;
#else
    return false;
#endif
  }

  config_t get_config() {
    std::lock_guard lg {state().mutex};
    return state().config;
  }

  void set_config(const config_t &cfg) {
    config_t normalized = cfg;
    normalized.grace_seconds = clamp_grace_seconds(normalized.grace_seconds);
    if (normalized.name.empty()) {
      normalized.name = "Stream";
    }

    bool should_apply_scale = false;
    std::string scale_output_name;
    double scale_to_apply = 1.0;
    bool should_teardown_idle = false;

    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      const bool scale_changed = st.config.scale_mode != normalized.scale_mode;
      const bool became_disabled = st.config.enabled && !normalized.enabled;
      st.config = normalized;

      if (st.last_width > 0 && st.last_height > 0) {
        st.effective_scale = resolve_scale_factor(st.config.scale_mode, st.last_width, st.last_height);
      } else {
        st.effective_scale = resolve_scale_factor(st.config.scale_mode, 1920, 1080);
      }

      if (scale_changed && st.active && st.last_width > 0 && st.last_height > 0) {
        should_apply_scale = true;
        scale_output_name = virtual_output_name(st.config.name);
        scale_to_apply = st.effective_scale;
      }

      if (became_disabled && st.active && !st.session_active) {
        st.timer_armed = false;
        ++st.timer_generation;
        should_teardown_idle = true;
      }
    }

    if (should_teardown_idle) {
      teardown_virtual_output_now();
    } else if (should_apply_scale) {
#ifdef SUNSHINE_BUILD_KWIN
      if (is_supported()) {
        std::thread([scale_output_name, scale_to_apply]() {
          apply_kscreen_scale_only(scale_output_name, scale_to_apply);
        }).detach();
      }
#elif defined(_WIN32)
      if (is_supported()) {
        LUID luid {};
        UINT source_id = 0;
        bool has_src = false;
        {
          std::lock_guard wg {state().win_mutex};
          luid = state().active_adapter_luid;
          source_id = state().active_source_id;
          has_src = state().has_active_source;
        }
        if (has_src) {
          std::thread([luid, source_id, scale_to_apply]() {
            apply_windows_dpi_scale(luid, source_id, scale_to_apply);
          }).detach();
        }
      }
#endif
    }

    notify_state_changed();
  }

  status_t get_status() {
    auto &st = state();
    status_t out;
    out.supported = is_supported();
    out.backend = active_backend();
    std::lock_guard lg {st.mutex};
    out.enabled = st.config.enabled;
    out.active = st.active;
#ifdef SUNSHINE_TESTS
    if (st.active_override.has_value()) {
      out.active = *st.active_override;
    }
#endif
    if (!st.active_device_name.empty()) {
      out.output_name = st.active_device_name;
    } else {
      out.output_name = virtual_output_name(st.config.name);
    }
    out.scale_mode = st.config.scale_mode;
    out.effective_scale = st.effective_scale;
    out.grace_seconds = st.config.grace_seconds;
    return out;
  }

  void set_state_change_callback(std::function<void()> cb) {
    std::lock_guard lg {state().mutex};
    state().on_state_change = std::move(cb);
  }

  void start() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    if (st.started) {
      return;
    }
    st.started = true;
    st.timer_stop = false;
    st.timer_armed = false;
    st.timer_thread = std::thread(timer_loop);
    BOOST_LOG(info) << "Sunbeam virtual display: initialized (supported=" << (is_supported() ? "yes" : "no")
                    << " backend=" << backend_to_string(active_backend()) << ")";
  }

  void stop() {
    std::thread timer_to_join;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (!st.started) {
        return;
      }
      st.started = false;
      st.session_active = false;
      st.timer_stop = true;
      st.timer_armed = false;
      ++st.timer_generation;
      st.timer_cv.notify_all();
      timer_to_join = std::move(st.timer_thread);
    }
    if (timer_to_join.joinable()) {
      timer_to_join.join();
    }
    teardown_virtual_output_now();
  }

  void on_session_start(int width, int height, int refresh_rate) {
    if (!is_supported()) {
      return;
    }
    const int eff_hz = refresh_rate > 0 ? refresh_rate : 60;
    config_t cfg;
    bool teardown_disabled = false;
    bool same_geometry = false;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      cfg = st.config;
      // Cancel any pending grace teardown immediately
      st.timer_armed = false;
      ++st.timer_generation;
      st.timer_cv.notify_all();

      if (!cfg.enabled) {
        st.session_active = false;
        teardown_disabled = st.active;
      } else {
        const int eff_w = width > 0 ? width : 1920;
        const int eff_h = height > 0 ? height : 1080;
        same_geometry = st.active && st.last_width == eff_w && st.last_height == eff_h && st.last_refresh_rate == eff_hz;
        st.session_active = true;
        st.last_width = eff_w;
        st.last_height = eff_h;
        st.last_refresh_rate = eff_hz;
        st.effective_scale = resolve_scale_factor(cfg.scale_mode, st.last_width, st.last_height);
      }
    }
    if (!cfg.enabled) {
      if (teardown_disabled) {
        teardown_virtual_output_now();
      }
      return;
    }

#ifdef SUNSHINE_BUILD_KWIN
    (void) same_geometry;
    const int eff_w = width > 0 ? width : 1920;
    const int eff_h = height > 0 ? height : 1080;
    const std::string out_name = virtual_output_name(cfg.name);
    const double eff_scale = resolve_scale_factor(cfg.scale_mode, eff_w, eff_h);

    stop_legacy_stream_screen_helper();

    const auto existing = run_exec_capture({"kscreen-doctor", "-o"});
    bool reusing = false;
    {
      std::lock_guard wlg {state().wayland_mutex};
      if (state().holder_running.load(std::memory_order_acquire) &&
          state().holder_state.load(std::memory_order_acquire) >= 0 &&
          output_exists_in_kscreen(existing.output, out_name)) {
        reusing = true;
      }
    }

    if (reusing) {
      BOOST_LOG(info) << "Sunbeam virtual display: reusing [" << out_name << "] for " << eff_w << "x" << eff_h;
    } else {
      if (!start_holder(cfg.name, eff_w, eff_h)) {
        BOOST_LOG(warning) << "Sunbeam virtual display: failed to start Wayland virtual output holder";
        return;
      }
      bool appeared = false;
      for (int i = 0; i < 50; ++i) {
        if (state().holder_state.load(std::memory_order_acquire) < 0) {
          BOOST_LOG(warning) << "Sunbeam virtual display: holder exited before [" << out_name << "] appeared";
          break;
        }
        const auto poll_out = run_exec_capture({"kscreen-doctor", "-o"});
        if (output_exists_in_kscreen(poll_out.output, out_name)) {
          appeared = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (!appeared) {
        BOOST_LOG(warning) << "Sunbeam virtual display: timed out waiting for [" << out_name << "] in kscreen-doctor";
        return;
      }
    }

    configure_kscreen_mode_and_scale(out_name, eff_w, eff_h, eff_scale);

    {
      std::lock_guard lg {state().mutex};
      state().active = true;
      state().active_device_name = out_name;
      state().effective_scale = eff_scale;
    }
    notify_state_changed();
#elif defined(_WIN32)
    const int eff_w = width > 0 ? width : 1920;
    const int eff_h = height > 0 ? height : 1080;
    const double eff_scale = resolve_scale_factor(cfg.scale_mode, eff_w, eff_h);
    const backend_t backend = active_backend();

    if (backend == backend_t::sudovda) {
      win_display_match_t match;
      UINT watchdog_timeout = 10;
      {
        auto &st = state();
        std::lock_guard wg {st.win_mutex};
        if (same_geometry && st.sudovda_monitor_added && st.sudovda_handle != INVALID_HANDLE_VALUE && st.has_active_source) {
          BOOST_LOG(info) << "Sunbeam virtual display (SudoVDA): reusing active display for " << eff_w << "x" << eff_h << "@" << eff_hz << "Hz";
          return;
        }
        if (st.sudovda_handle == INVALID_HANDLE_VALUE) {
          st.sudovda_handle = open_sudovda_device();
        }
        if (st.sudovda_handle == INVALID_HANDLE_VALUE) {
          BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): failed to open driver handle";
          return;
        }
        if (!sudovda_check_compatible(st.sudovda_handle)) {
          BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): incompatible driver protocol version";
          CloseHandle(st.sudovda_handle);
          st.sudovda_handle = INVALID_HANDLE_VALUE;
          return;
        }
        if (st.sudovda_monitor_added) {
          sudovda::remove_params_t rem {SUNBEAM_VIRTUAL_MONITOR_GUID};
          DWORD br = 0;
          DeviceIoControl(st.sudovda_handle, sudovda::IOCTL_REMOVE_VIRTUAL_DISPLAY, &rem, sizeof(rem), nullptr, 0, &br, nullptr);
          st.sudovda_monitor_added = false;
        }

        sudovda::add_params_t add {};
        add.width = static_cast<UINT>(eff_w);
        add.height = static_cast<UINT>(eff_h);
        add.refresh_rate = static_cast<UINT>(eff_hz);
        add.monitor_guid = SUNBEAM_VIRTUAL_MONITOR_GUID;
        std::strncpy(add.device_name, "Sunbeam", sizeof(add.device_name) - 1);
        std::strncpy(add.serial_number, "SUNBEAM01", sizeof(add.serial_number) - 1);

        sudovda::add_out_t add_out {};
        DWORD bytes_returned = 0;
        if (!DeviceIoControl(
              st.sudovda_handle,
              sudovda::IOCTL_ADD_VIRTUAL_DISPLAY,
              &add,
              sizeof(add),
              &add_out,
              sizeof(add_out),
              &bytes_returned,
              nullptr
            )) {
          BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): IOCTL_ADD_VIRTUAL_DISPLAY failed (err=" << GetLastError() << ")";
          return;
        }
        st.sudovda_monitor_added = true;
        watchdog_timeout = sudovda_get_watchdog_timeout_seconds(st.sudovda_handle);
        sudovda_ping(st.sudovda_handle);

        bool found = false;
        for (int i = 0; i < 50; ++i) {
          if (find_sudovda_display_path(add_out, match)) {
            found = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!found) {
          BOOST_LOG(warning) << "Sunbeam virtual display (SudoVDA): timed out waiting for Windows display path";
          return;
        }
        st.active_adapter_luid = match.adapter_luid;
        st.active_source_id = match.source_id;
        st.has_active_source = true;
      }

      start_sudovda_ping_thread(watchdog_timeout);
      apply_windows_dpi_scale(match.adapter_luid, match.source_id, eff_scale);
      {
        std::lock_guard lg {state().mutex};
        state().active = true;
        state().active_device_name = match.device_name;
        state().effective_scale = eff_scale;
      }
      BOOST_LOG(info) << "Sunbeam virtual display (SudoVDA): active on [" << match.device_name << "] "
                      << eff_w << "x" << eff_h << "@" << eff_hz << "Hz";
      notify_state_changed();
    } else if (backend == backend_t::mtt_vdd) {
      win_display_match_t match;
      if (!find_mtt_vdd_display(match)) {
        BOOST_LOG(warning) << "Sunbeam virtual display (MTT VDD): virtual display not currently active";
        return;
      }
      apply_mtt_vdd_mode(match.device_name, eff_w, eff_h, eff_hz);
      apply_windows_dpi_scale(match.adapter_luid, match.source_id, eff_scale);
      {
        std::lock_guard wg {state().win_mutex};
        state().active_adapter_luid = match.adapter_luid;
        state().active_source_id = match.source_id;
        state().has_active_source = true;
      }
      {
        std::lock_guard lg {state().mutex};
        state().active = true;
        state().active_device_name = match.device_name;
        state().effective_scale = eff_scale;
      }
      BOOST_LOG(info) << "Sunbeam virtual display (MTT VDD): active on [" << match.device_name << "]";
      notify_state_changed();
    }
#else
    (void) same_geometry;
#endif
  }

  void on_session_stop() {
    bool teardown_now = false;
    int grace = DEFAULT_GRACE_SECONDS;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.session_active = false;
      if (!st.active) {
        return;
      }
      grace = st.config.grace_seconds;
      if (grace < 0) {
        BOOST_LOG(info) << "Sunbeam virtual display: keeping virtual output alive (grace=keep)";
        return;
      }
      if (grace == 0) {
        st.timer_armed = false;
        ++st.timer_generation;
        teardown_now = true;
      } else {
        st.timer_armed = true;
        ++st.timer_generation;
        st.timer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(grace);
        st.timer_cv.notify_all();
        BOOST_LOG(info) << "Sunbeam virtual display: session stopped; removing virtual output in " << grace << "s unless a stream starts";
      }
    }
    if (teardown_now) {
      teardown_virtual_output_now();
    }
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_supported_override(std::optional<bool> supported) {
      std::lock_guard lg {state().mutex};
      state().supported_override = supported;
    }

    void set_active_override(std::optional<bool> active) {
      std::lock_guard lg {state().mutex};
      state().active_override = active;
    }

    void reset() {
      std::lock_guard lg {state().mutex};
      state().config = config_t {};
      state().active = false;
      state().session_active = false;
      state().last_width = 0;
      state().last_height = 0;
      state().last_refresh_rate = 60;
      state().effective_scale = 1.0;
      state().active_device_name.clear();
      state().timer_armed = false;
      ++state().timer_generation;
      state().supported_override.reset();
      state().active_override.reset();
      state().on_state_change = nullptr;
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::virtual_display
