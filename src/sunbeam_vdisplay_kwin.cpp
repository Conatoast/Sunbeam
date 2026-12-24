/**
 * @file src/sunbeam_vdisplay_kwin.cpp
 * @brief Linux KDE/KWin Wayland virtual output backend for sunbeam_virtual_display.
 */

// local includes
#include "sunbeam_vdisplay_backend.h"

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)

  // local includes
  #include "logging.h"
  #include "sunbeam_kscreen.h"

  // standard includes
  #include <algorithm>
  #include <atomic>
  #include <cerrno>
  #include <chrono>
  #include <csignal>
  #include <cstdlib>
  #include <cstring>
  #include <filesystem>
  #include <fstream>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <thread>

  // system includes
  #include <fcntl.h>
  #include <poll.h>
  #include <sys/types.h>
  #include <unistd.h>
  #include <wayland-client.h>

  // generated protocol header
  #include <zkde-screencast-unstable-v1.h>

namespace sunbeam::virtual_display::detail {
  namespace {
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

    class kwin_backend_t final: public IVirtualDisplayBackend {
    public:
      ~kwin_backend_t() override {
        remove_output();
      }

      backend_t detect_backend() override {
        const char *wl = std::getenv("WAYLAND_DISPLAY");
        if (!wl || wl[0] == '\0') {
          return backend_t::none;
        }
        const char *desktop = std::getenv("XDG_CURRENT_DESKTOP");
        if (desktop && equals_case_insensitive_contains(desktop, "KDE")) {
          return backend_t::kwin;
        }
        const char *kde_full = std::getenv("KDE_FULL_SESSION");
        if (kde_full && kde_full[0] != '\0') {
          return backend_t::kwin;
        }
        return backend_t::none;
      }

      ensure_status_t ensure_output(const ensure_request_t &req, output_geometry_t &out_geometry) override {
        const std::string out_name = virtual_output_name(req.name);
        stop_legacy_stream_screen_helper();

        const auto existing = sunbeam::kscreen::query_outputs();
        bool reusing = false;
        {
          std::lock_guard wlg {wayland_mutex_};
          if (holder_running_.load(std::memory_order_acquire) &&
              holder_state_.load(std::memory_order_acquire) >= 0 &&
              output_exists_in_kscreen(existing.output, out_name)) {
            reusing = true;
          }
        }

        if (reusing) {
          BOOST_LOG(info) << "Sunbeam virtual display: reusing [" << out_name << "] for "
                          << req.width << "x" << req.height;
        } else {
          if (!start_holder(req.name, req.width, req.height, req.on_unexpected_close)) {
            BOOST_LOG(warning) << "Sunbeam virtual display: failed to start Wayland virtual output holder";
            return ensure_status_t::failed;
          }
          bool appeared = false;
          for (int i = 0; i < 50; ++i) {
            if (holder_state_.load(std::memory_order_acquire) < 0) {
              BOOST_LOG(warning) << "Sunbeam virtual display: holder exited before [" << out_name << "] appeared";
              break;
            }
            const auto poll_out = sunbeam::kscreen::query_outputs();
            if (output_exists_in_kscreen(poll_out.output, out_name)) {
              appeared = true;
              break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
          if (!appeared) {
            BOOST_LOG(warning) << "Sunbeam virtual display: timed out waiting for [" << out_name << "] in kscreen-doctor";
            return ensure_status_t::failed;
          }
        }

        sunbeam::kscreen::configure_mode_and_scale(
          out_name,
          req.width,
          req.height,
          req.scale,
          {},
          "Sunbeam virtual display"
        );

        out_geometry = output_geometry_t {
          out_name,
          req.width,
          req.height,
          req.refresh_rate,
          req.scale,
        };
        {
          std::lock_guard glg {geometry_mutex_};
          geometry_ = out_geometry;
        }
        return ensure_status_t::activated;
      }

      void remove_output() override {
        stop_holder_blocking();
        std::lock_guard glg {geometry_mutex_};
        geometry_.reset();
      }

      bool apply_scale(const std::string &output_name, double scale) override {
        const bool ok = sunbeam::kscreen::apply_scale(output_name, scale, {}, "Sunbeam virtual display");
        if (ok) {
          std::lock_guard glg {geometry_mutex_};
          if (geometry_.has_value()) {
            geometry_->scale = scale;
          }
        }
        return ok;
      }

      std::optional<output_geometry_t> query_output_geometry() const override {
        if (!holder_running_.load(std::memory_order_acquire)) {
          return std::nullopt;
        }
        std::lock_guard glg {geometry_mutex_};
        return geometry_;
      }

    private:
      void wake_holder_locked() {
        holder_stop_.store(true, std::memory_order_release);
        if (wakeup_pipe_[1] >= 0) {
          const char byte = 1;
          const auto written = write(wakeup_pipe_[1], &byte, 1);
          (void) written;
        }
      }

      void close_wakeup_pipe_locked() {
        if (wakeup_pipe_[0] >= 0) {
          close(wakeup_pipe_[0]);
          wakeup_pipe_[0] = -1;
        }
        if (wakeup_pipe_[1] >= 0) {
          close(wakeup_pipe_[1]);
          wakeup_pipe_[1] = -1;
        }
      }

      void stop_holder_blocking() {
        std::thread to_join;
        {
          std::lock_guard wlg {wayland_mutex_};
          if (holder_thread_.joinable()) {
            wake_holder_locked();
            to_join = std::move(holder_thread_);
          }
        }
        if (to_join.joinable()) {
          to_join.join();
        }
        {
          std::lock_guard wlg {wayland_mutex_};
          close_wakeup_pipe_locked();
          holder_running_.store(false, std::memory_order_release);
        }
      }

      bool start_holder(
        const std::string &name,
        int width,
        int height,
        std::function<void()> on_unexpected_close
      ) {
        std::lock_guard wlg {wayland_mutex_};
        if (holder_thread_.joinable() && holder_running_.load(std::memory_order_acquire) &&
            holder_state_.load(std::memory_order_acquire) >= 0) {
          return true;
        }
        if (holder_thread_.joinable()) {
          wake_holder_locked();
          holder_thread_.join();
          close_wakeup_pipe_locked();
        }

        if (pipe2(wakeup_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
          BOOST_LOG(warning) << "Sunbeam virtual display: failed to create wakeup pipe";
          return false;
        }
        const int wake_rd = wakeup_pipe_[0];
        holder_stop_.store(false, std::memory_order_release);
        holder_state_.store(0, std::memory_order_release);
        holder_running_.store(true, std::memory_order_release);

        holder_thread_ = std::thread([this, name, width, height, wake_rd, on_close = std::move(on_unexpected_close)]() {
          struct wl_display *dpy = wl_display_connect(nullptr);
          if (!dpy) {
            BOOST_LOG(warning) << "Sunbeam virtual display: could not connect to Wayland display";
            holder_state_.store(-1, std::memory_order_release);
            holder_running_.store(false, std::memory_order_release);
            return;
          }

          wayland_ctx_t ctx;
          ctx.holder_state = &holder_state_;

          struct wl_registry *reg = wl_display_get_registry(dpy);
          wl_registry_add_listener(reg, &k_registry_listener, &ctx);
          wl_display_roundtrip(dpy);

          if (!ctx.screencast) {
            BOOST_LOG(warning) << "Sunbeam virtual display: KWin did not offer zkde_screencast_unstable_v1 "
                                  "(check .desktop permission file)";
            holder_state_.store(-1, std::memory_order_release);
            wl_registry_destroy(reg);
            wl_display_disconnect(dpy);
            holder_running_.store(false, std::memory_order_release);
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

          while (!holder_stop_.load(std::memory_order_acquire) &&
                 holder_state_.load(std::memory_order_acquire) >= 0) {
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

          holder_running_.store(false, std::memory_order_release);
          if (!holder_stop_.load(std::memory_order_acquire)) {
            {
              std::lock_guard glg {geometry_mutex_};
              geometry_.reset();
            }
            if (on_close) {
              on_close();
            }
          }
        });

        return true;
      }

      std::mutex wayland_mutex_;
      std::thread holder_thread_;
      int wakeup_pipe_[2] {-1, -1};
      std::atomic<bool> holder_stop_ {false};
      std::atomic<int> holder_state_ {0};  // 0 = waiting, 1 = created, -1 = failed/closed
      std::atomic<bool> holder_running_ {false};

      mutable std::mutex geometry_mutex_;
      std::optional<output_geometry_t> geometry_;
    };
  }  // namespace

  std::unique_ptr<IVirtualDisplayBackend> create_kwin_backend() {
    return std::make_unique<kwin_backend_t>();
  }
}  // namespace sunbeam::virtual_display::detail

#endif  // defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
