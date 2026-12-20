/**
 * @file src/sunbeam_isolated_session.cpp
 * @brief Headless KDE/KWin isolated co-op desktop session with direct Wayland screencast,
 *        org_kde_kwin_fake_input injection, clipboard bridge, and optional separate browser profiles.
 */

// local includes
#include "sunbeam_isolated_session.h"

#include "logging.h"

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef __linux__
  #include <cerrno>
  #include <fcntl.h>
  #include <linux/input-event-codes.h>
  #include <poll.h>
  #include <sys/stat.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
#endif

#ifdef SUNSHINE_BUILD_KWIN
  #include <wayland-client.h>

  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif

  // generated protocol headers
  #include <fake-input.h>
  #include <zkde-screencast-unstable-v1.h>
#endif

namespace fs = std::filesystem;

namespace sunbeam::isolated_session {
  namespace {
    // Fallback constants when compiling pure unit tests on non-Linux hosts.
#ifndef BTN_LEFT
    constexpr std::uint32_t BTN_LEFT = 0x110;
    constexpr std::uint32_t BTN_RIGHT = 0x111;
    constexpr std::uint32_t BTN_MIDDLE = 0x112;
    constexpr std::uint32_t BTN_SIDE = 0x113;
    constexpr std::uint32_t BTN_EXTRA = 0x114;
#endif

    // Sunshine button identifiers (match input.cpp / virtualhid_input.cpp).
    constexpr int SB_BUTTON_LEFT = 1;
    constexpr int SB_BUTTON_MIDDLE = 2;
    constexpr int SB_BUTTON_RIGHT = 3;
    constexpr int SB_BUTTON_X1 = 4;
    constexpr int SB_BUTTON_X2 = 5;

    // Sunshine touch event types (Limelight.h).
    constexpr std::uint8_t SB_TOUCH_DOWN = 0x07;
    constexpr std::uint8_t SB_TOUCH_UP = 0x08;
    constexpr std::uint8_t SB_TOUCH_MOVE = 0x09;
    constexpr std::uint8_t SB_TOUCH_CANCEL = 0x0A;
    constexpr std::uint8_t SB_TOUCH_CANCEL_ALL = 0x0B;

    // Wayland pointer axis constants.
    constexpr std::uint32_t WL_AXIS_VERTICAL = 0;
    constexpr std::uint32_t WL_AXIS_HORIZONTAL = 1;

    // XKB keysym constants.
    constexpr std::uint32_t XKB_KEY_TAB = 0xFF09;
    constexpr std::uint32_t XKB_KEY_RETURN = 0xFF0D;

    // Extended keyboard codes from libvirtualhid.
    constexpr std::uint16_t VK_EXT_UNDO = 0x0101;
    constexpr std::uint16_t VK_EXT_CUT = 0x0102;
    constexpr std::uint16_t VK_EXT_COPY = 0x0103;
    constexpr std::uint16_t VK_EXT_PASTE = 0x0104;

    struct runtime_state_t {
      std::mutex mutex;
      config_t config {};
      bool started = false;
      bool running = false;
      std::atomic<bool> fast_active_stream {false};
      int last_width = 1920;
      int last_height = 1080;
      double effective_scale = 1.0;
      std::atomic<int> logical_width {1920};
      std::atomic<int> logical_height {1080};
      std::function<void()> on_state_change;

      // Grace timer coordination
      std::condition_variable timer_cv;
      bool timer_armed = false;
      uint64_t timer_generation = 0;
      std::chrono::steady_clock::time_point timer_deadline {};
      bool timer_stop = false;
      std::thread timer_thread;

#ifdef SUNSHINE_BUILD_KWIN
      pid_t session_pgid = -1;
      pid_t clipboard_pgid = -1;

      std::mutex input_mutex;
      struct wl_display *input_dpy = nullptr;
      struct wl_registry *input_reg = nullptr;
      struct org_kde_kwin_fake_input *fake_input = nullptr;
      uint32_t fake_input_ver = 0;
      std::vector<uint32_t> active_touches;
#endif

#ifdef SUNSHINE_TESTS
      std::optional<bool> supported_override;
      std::optional<bool> running_override;
      std::optional<bool> active_stream_override;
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

    std::string shell_single_quote(std::string_view s) {
      std::string out;
      out.reserve(s.size() + 2);
      out.push_back('\'');
      for (char c : s) {
        if (c == '\'') {
          out.append("'\\''");
        } else {
          out.push_back(c);
        }
      }
      out.push_back('\'');
      return out;
    }

    std::string xml_escape(std::string_view s) {
      std::string out;
      out.reserve(s.size());
      for (char c : s) {
        switch (c) {
          case '&':
            out.append("&amp;");
            break;
          case '<':
            out.append("&lt;");
            break;
          case '>':
            out.append("&gt;");
            break;
          case '"':
            out.append("&quot;");
            break;
          case '\'':
            out.append("&apos;");
            break;
          default:
            out.push_back(c);
            break;
        }
      }
      return out;
    }

#ifdef SUNSHINE_BUILD_KWIN
    fs::path home_dir() {
      const char *h = std::getenv("HOME");
      return (h && h[0] != '\0') ? fs::path(h) : fs::temp_directory_path();
    }

    fs::path runtime_dir() {
      const char *r = std::getenv("XDG_RUNTIME_DIR");
      return (r && r[0] != '\0') ? fs::path(r) : fs::temp_directory_path();
    }

    fs::path isolated_config_root() {
      return home_dir() / ".config" / "sunbeam-isolated";
    }

    fs::path isolated_xdg_config_dir() {
      return isolated_config_root() / "xdg-config";
    }

    fs::path browser_profile_flag_file() {
      return isolated_config_root() / "separate-browser-profile.enabled";
    }

    fs::path isolated_data_root() {
      return home_dir() / ".local" / "share" / "sunbeam";
    }

    fs::path isolated_bin_dir() {
      return isolated_data_root() / "isolated-bin";
    }

    fs::path isolated_init_script_path() {
      return isolated_data_root() / "isolated-session-init.sh";
    }

    fs::path isolated_clip_script_path() {
      return isolated_data_root() / "isolated-clipboard-sync.sh";
    }

    fs::path isolated_dbus_config_path() {
      return isolated_data_root() / "isolated-dbus-session.conf";
    }

    fs::path isolated_dbus_services_dir() {
      return isolated_data_root() / "isolated-dbus-services";
    }

    std::string resolve_host_atspi_bus_address() {
      const char *env_addr = std::getenv("AT_SPI_BUS_ADDRESS");
      if (env_addr && env_addr[0] != '\0') {
        return std::string(env_addr);
      }
#ifdef SUNBEAM_HAS_GIO
      GError *err = nullptr;
      GDBusConnection *conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
      if (!conn) {
        if (err) {
          g_error_free(err);
        }
        return {};
      }
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.a11y.Bus",
        "/org/a11y/bus",
        "org.a11y.Bus",
        "GetAddress",
        nullptr,
        G_VARIANT_TYPE("(s)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START,
        150,
        nullptr,
        &err
      );
      std::string addr;
      if (reply) {
        const char *str = nullptr;
        g_variant_get(reply, "(&s)", &str);
        if (str && str[0] != '\0') {
          addr = str;
        }
        g_variant_unref(reply);
      }
      if (err) {
        g_error_free(err);
      }
      g_object_unref(conn);
      return addr;
#else
      return {};
#endif
    }

    std::string desk_wayland_display() {
      const char *wl = std::getenv("WAYLAND_DISPLAY");
      if (wl && wl[0] != '\0' && std::string_view(wl) != DEFAULT_SOCKET_NAME) {
        return std::string(wl);
      }
      return {};
    }

    std::optional<std::string> find_in_path(std::string_view name) {
      const char *path_env = std::getenv("PATH");
      if (!path_env || path_env[0] == '\0') {
        return std::nullopt;
      }
      std::stringstream ss(path_env);
      std::string dir;
      while (std::getline(ss, dir, ':')) {
        if (dir.empty()) {
          continue;
        }
        const fs::path candidate = fs::path(dir) / name;
        if (access(candidate.c_str(), X_OK) == 0) {
          return candidate.string();
        }
      }
      return std::nullopt;
    }

    bool write_file_with_mode(const fs::path &path, const std::string &content, mode_t mode) {
      std::error_code ec;
      fs::create_directories(path.parent_path(), ec);
      if (ec) {
        return false;
      }
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      if (!out) {
        return false;
      }
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
      out.close();
      if (!out) {
        return false;
      }
      chmod(path.c_str(), mode);
      return true;
    }

    bool write_executable_file(const fs::path &path, const std::string &content) {
      return write_file_with_mode(path, content, 0755);
    }

    bool write_text_file(const fs::path &path, const std::string &content) {
      return write_file_with_mode(path, content, 0644);
    }

    void sync_browser_profile_flag_file(bool enabled) {
      std::error_code ec;
      const fs::path flag = browser_profile_flag_file();
      fs::create_directories(flag.parent_path(), ec);
      if (enabled) {
        std::ofstream out(flag, std::ios::trunc);
        if (out) {
          out << "1\n";
        }
      } else {
        fs::remove(flag, ec);
      }
    }

    void ensure_isolated_env_files(bool separate_browser_profile) {
      std::error_code ec;
      const fs::path xdg_cfg = isolated_xdg_config_dir();
      fs::create_directories(xdg_cfg, ec);
      const fs::path real_cfg = home_dir() / ".config";

      // Seed theme/font/input appearance symlinks, deliberately EXCLUDING Plasma panel/desktop configs
      // (plasma-org.kde.plasma.desktop-appletsrc, plasmashellrc) so desk panels are never modified.
      static constexpr std::array<std::string_view, 7> shared_cfg_entries {{
        "kdeglobals",
        "kwinrc",
        "kscreenlockerrc",
        "gtk-3.0",
        "gtk-4.0",
        "fontconfig",
        "Trolltech.conf",
      }};
      for (const auto entry : shared_cfg_entries) {
        const fs::path src = real_cfg / entry;
        const fs::path dst = xdg_cfg / entry;
        if (fs::exists(src, ec) && !fs::exists(dst, ec) && !fs::is_symlink(dst, ec)) {
          fs::create_symlink(src, dst, ec);
          ec.clear();
        }
      }

      // Generate browser wrapper scripts in ~/.local/share/sunbeam/isolated-bin/
      struct browser_spec_t {
        std::string_view name;
        std::string_view binary;
        bool is_firefox;
      };
      static constexpr std::array<browser_spec_t, 5> browsers {{
        {"google-chrome-stable", "/usr/bin/google-chrome-stable", false},
        {"google-chrome", "/usr/bin/google-chrome", false},
        {"chromium", "/usr/bin/chromium", false},
        {"firefox", "/usr/bin/firefox", true},
        {"brave", "/usr/bin/brave", false},
      }};
      const fs::path bin_dir = isolated_bin_dir();
      const fs::path flag = browser_profile_flag_file();
      fs::create_directories(bin_dir, ec);
      for (const auto &b : browsers) {
        if (access(std::string(b.binary).c_str(), X_OK) != 0) {
          continue;
        }
        const fs::path profile_dir = isolated_config_root() / (std::string(b.name) + "-profile");
        const std::string script = build_browser_wrapper_script(
          b.name,
          b.binary,
          b.is_firefox,
          profile_dir.string(),
          flag.string()
        );
        write_executable_file(bin_dir / b.name, script);
      }
      sync_browser_profile_flag_file(separate_browser_profile);

      // Session init script launched inside the isolated kwin_wayland session.
      std::ostringstream init;
      init << "#!/bin/sh\n";
      init << "export PATH=" << shell_single_quote(bin_dir.string()) << ":\"$PATH\"\n";
      init << "export MOZ_ENABLE_WAYLAND=1\n";
      init << "export QT_QPA_PLATFORM='wayland;xcb'\n";
      init << "export ELECTRON_OZONE_PLATFORM_HINT=auto\n";
      init << "XDG_CONFIG_HOME=" << shell_single_quote(xdg_cfg.string())
           << " plasmashell --no-respawn >/dev/null 2>&1 &\n";
      init << "PLASMA_PID=$!\n";
      init << "trap 'kill $PLASMA_PID 2>/dev/null; wait $PLASMA_PID 2>/dev/null; exit 0' TERM INT\n";
      init << "wait $PLASMA_PID\n";
      write_executable_file(isolated_init_script_path(), init.str());

      // Bidirectional clipboard bridge script using wl-paste --watch and wl-copy with hash loop suppression.
      const fs::path hash_file = runtime_dir() / "sunbeam-isolated-clip.hash";
      const fs::path lock_file = runtime_dir() / "sunbeam-isolated-clip.lock";
      std::ostringstream clip;
      clip << "#!/bin/sh\n";
      clip << "DESK=\"$1\"\n";
      clip << "ISO=\"$2\"\n";
      clip << "HASH_FILE=" << shell_single_quote(hash_file.string()) << "\n";
      clip << "LOCK_FILE=" << shell_single_quote(lock_file.string()) << "\n";
      clip << "sync_one() {\n";
      clip << "  SRC=\"$1\"; DST=\"$2\"\n";
      clip << "  DATA=$(WAYLAND_DISPLAY=\"$SRC\" timeout 2 wl-paste --no-newline --type 'text/plain;charset=utf-8' 2>/dev/null || "
              "WAYLAND_DISPLAY=\"$SRC\" timeout 2 wl-paste --no-newline --type text/plain 2>/dev/null || true)\n";
      clip << "  [ -z \"$DATA\" ] && return 0\n";
      clip << "  LEN=$(printf '%s' \"$DATA\" | wc -c)\n";
      clip << "  [ \"$LEN\" -gt 4194304 ] && return 0\n";
      clip << "  HASH=$(printf '%s' \"$DATA\" | sha256sum | cut -d' ' -f1)\n";
      clip << "  (\n";
      clip << "    flock -x 9 || exit 0\n";
      clip << "    PREV=$(cat \"$HASH_FILE\" 2>/dev/null || true)\n";
      clip << "    [ \"$HASH\" = \"$PREV\" ] && exit 0\n";
      clip << "    printf '%s' \"$HASH\" > \"$HASH_FILE\"\n";
      clip << "    printf '%s' \"$DATA\" | WAYLAND_DISPLAY=\"$DST\" timeout 2 wl-copy --type 'text/plain;charset=utf-8' 2>/dev/null || true\n";
      clip << "  ) 9>\"$LOCK_FILE\"\n";
      clip << "}\n";
      clip << "if [ \"$3\" = \"--once\" ]; then\n";
      clip << "  sync_one \"$DESK\" \"$ISO\"\n";
      clip << "  exit 0\n";
      clip << "fi\n";
      clip << "rm -f \"$HASH_FILE\"\n";
      clip << "SCRIPT=\"$0\"\n";
      clip << "WAYLAND_DISPLAY=\"$DESK\" wl-paste --watch \"$SCRIPT\" \"$DESK\" \"$ISO\" --once >/dev/null 2>&1 &\n";
      clip << "P1=$!\n";
      clip << "WAYLAND_DISPLAY=\"$ISO\" wl-paste --watch \"$SCRIPT\" \"$ISO\" \"$DESK\" --once >/dev/null 2>&1 &\n";
      clip << "P2=$!\n";
      clip << "trap 'kill $P1 $P2 2>/dev/null; rm -f \"$HASH_FILE\" \"$LOCK_FILE\"; exit 0' TERM INT\n";
      clip << "wait $P1 $P2\n";
      write_executable_file(isolated_clip_script_path(), clip.str());

      // Generate isolated D-Bus session config that shadows and blocks org.a11y.Bus
      // so at-spi-bus-launcher inside the isolated session cannot clobber the host AT-SPI socket.
      const char *base_conf = nullptr;
      if (access("/usr/share/dbus-1/session.conf", R_OK) == 0) {
        base_conf = "/usr/share/dbus-1/session.conf";
      } else if (access("/etc/dbus-1/session.conf", R_OK) == 0) {
        base_conf = "/etc/dbus-1/session.conf";
      }
      if (base_conf) {
        const fs::path svc_dir = isolated_dbus_services_dir();
        write_text_file(
          svc_dir / "org.a11y.Bus.service",
          "[D-BUS Service]\nName=org.a11y.Bus\nExec=/bin/false\n"
        );
        write_text_file(
          isolated_dbus_config_path(),
          build_isolated_dbus_session_config(base_conf, svc_dir.string())
        );
      }
    }

    struct cmd_result_t {
      int exit_code = -1;
      std::string output;
    };

    cmd_result_t run_exec_capture_on_display(const std::string &wl_display, const std::vector<std::string> &args) {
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
        if (!wl_display.empty()) {
          setenv("WAYLAND_DISPLAY", wl_display.c_str(), 1);
        }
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

    std::string find_first_kscreen_output(std::string_view kscreen_output) {
      const std::string clean = sunbeam::virtual_display::strip_ansi_escapes(kscreen_output);
      std::size_t pos = 0;
      while (pos < clean.size()) {
        std::size_t nl = clean.find('\n', pos);
        if (nl == std::string::npos) {
          nl = clean.size();
        }
        const std::string_view line(clean.data() + pos, nl - pos);
        pos = nl + 1;
        if (line.rfind("Output:", 0) == 0) {
          std::stringstream ss {std::string(line)};
          std::string tok;
          while (ss >> tok) {
            if (tok.rfind("Virtual-", 0) == 0) {
              return tok;
            }
          }
        }
      }
      return "Virtual-1";
    }

    void configure_isolated_output(int width, int height, double scale) {
      const auto out_info = run_exec_capture_on_display(DEFAULT_SOCKET_NAME, {"kscreen-doctor", "-o"});
      const std::string out_name = find_first_kscreen_output(out_info.output);
      std::string mode_id = sunbeam::virtual_display::parse_kscreen_mode_id(out_info.output, out_name, width, height);
      if (mode_id.empty()) {
        const std::string add_cmd = std::format("output.{}.addCustomMode.{}.{}.60000.full", out_name, width, height);
        (void) run_exec_capture_on_display(DEFAULT_SOCKET_NAME, {"kscreen-doctor", add_cmd});
        const auto updated = run_exec_capture_on_display(DEFAULT_SOCKET_NAME, {"kscreen-doctor", "-o"});
        mode_id = sunbeam::virtual_display::parse_kscreen_mode_id(updated.output, out_name, width, height);
      }
      if (!mode_id.empty()) {
        const std::string mode_cmd = std::format("output.{}.mode.{}", out_name, mode_id);
        (void) run_exec_capture_on_display(DEFAULT_SOCKET_NAME, {"kscreen-doctor", mode_cmd});
      }
      const std::string scale_cmd = std::format(
        "output.{}.scale.{}",
        out_name,
        sunbeam::virtual_display::format_scale_arg(scale)
      );
      (void) run_exec_capture_on_display(DEFAULT_SOCKET_NAME, {"kscreen-doctor", scale_cmd});
    }

    struct probe_ctx_t {
      bool has_screencast = false;
      bool has_fake_input = false;
    };

    void on_probe_global(void *data, struct wl_registry * /*reg*/, uint32_t /*name*/, const char *iface, uint32_t /*ver*/) {
      auto *ctx = static_cast<probe_ctx_t *>(data);
      if (std::strcmp(iface, zkde_screencast_unstable_v1_interface.name) == 0) {
        ctx->has_screencast = true;
      } else if (std::strcmp(iface, org_kde_kwin_fake_input_interface.name) == 0) {
        ctx->has_fake_input = true;
      }
    }

    void on_probe_remove(void * /*data*/, struct wl_registry * /*reg*/, uint32_t /*name*/) {}

    constexpr struct wl_registry_listener k_probe_listener {
      on_probe_global,
      on_probe_remove,
    };

    bool probe_isolated_wayland_ready() {
      struct wl_display *dpy = wl_display_connect(DEFAULT_SOCKET_NAME);
      if (!dpy) {
        return false;
      }
      probe_ctx_t ctx;
      struct wl_registry *reg = wl_display_get_registry(dpy);
      wl_registry_add_listener(reg, &k_probe_listener, &ctx);
      wl_display_roundtrip(dpy);
      wl_registry_destroy(reg);
      wl_display_disconnect(dpy);
      return ctx.has_screencast && ctx.has_fake_input;
    }

    void on_input_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
      auto *st = static_cast<runtime_state_t *>(data);
      if (std::strcmp(iface, org_kde_kwin_fake_input_interface.name) == 0) {
        st->fake_input_ver = std::min<uint32_t>(ver, 6);
        st->fake_input = static_cast<struct org_kde_kwin_fake_input *>(
          wl_registry_bind(reg, name, &org_kde_kwin_fake_input_interface, st->fake_input_ver)
        );
      }
    }

    void on_input_remove(void * /*data*/, struct wl_registry * /*reg*/, uint32_t /*name*/) {}

    constexpr struct wl_registry_listener k_input_listener {
      on_input_global,
      on_input_remove,
    };

    void close_fake_input_client() {
      auto &st = state();
      std::lock_guard ilg {st.input_mutex};
      if (st.fake_input) {
        if (st.fake_input_ver >= 5) {
          org_kde_kwin_fake_input_destroy(st.fake_input);
        }
        st.fake_input = nullptr;
      }
      st.fake_input_ver = 0;
      if (st.input_reg) {
        wl_registry_destroy(st.input_reg);
        st.input_reg = nullptr;
      }
      if (st.input_dpy) {
        wl_display_disconnect(st.input_dpy);
        st.input_dpy = nullptr;
      }
      st.active_touches.clear();
    }

    bool connect_fake_input_client() {
      auto &st = state();
      std::lock_guard ilg {st.input_mutex};
      if (st.input_dpy && st.fake_input) {
        if (wl_display_flush(st.input_dpy) >= 0) {
          return true;
        }
      }
      if (st.fake_input) {
        if (st.fake_input_ver >= 5) {
          org_kde_kwin_fake_input_destroy(st.fake_input);
        }
        st.fake_input = nullptr;
      }
      if (st.input_reg) {
        wl_registry_destroy(st.input_reg);
        st.input_reg = nullptr;
      }
      if (st.input_dpy) {
        wl_display_disconnect(st.input_dpy);
        st.input_dpy = nullptr;
      }

      st.input_dpy = wl_display_connect(DEFAULT_SOCKET_NAME);
      if (!st.input_dpy) {
        BOOST_LOG(warning) << "Sunbeam isolated session: failed to connect fake_input client";
        return false;
      }
      st.input_reg = wl_display_get_registry(st.input_dpy);
      wl_registry_add_listener(st.input_reg, &k_input_listener, &st);
      wl_display_roundtrip(st.input_dpy);
      if (!st.fake_input) {
        BOOST_LOG(warning) << "Sunbeam isolated session: org_kde_kwin_fake_input not exposed";
        wl_registry_destroy(st.input_reg);
        st.input_reg = nullptr;
        wl_display_disconnect(st.input_dpy);
        st.input_dpy = nullptr;
        return false;
      }
      org_kde_kwin_fake_input_authenticate(st.fake_input, "Sunbeam", "Isolated Desktop Input");
      wl_display_flush(st.input_dpy);
      return true;
    }

    void terminate_pgid(pid_t pgid) {
      if (pgid <= 1) {
        return;
      }
      kill(-pgid, SIGTERM);
      for (int i = 0; i < 20; ++i) {
        int status = 0;
        const pid_t r = waitpid(pgid, &status, WNOHANG);
        if (r == pgid || (r < 0 && errno == ECHILD)) {
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      kill(-pgid, SIGKILL);
      int status = 0;
      (void) waitpid(pgid, &status, WNOHANG);
    }

    void stop_clipboard_bridge() {
      pid_t pgid = -1;
      {
        std::lock_guard lg {state().mutex};
        pgid = state().clipboard_pgid;
        state().clipboard_pgid = -1;
      }
      if (pgid > 1) {
        terminate_pgid(pgid);
      }
    }

    void start_clipboard_bridge_if_enabled() {
      bool enabled = false;
      bool is_run = false;
      pid_t existing = -1;
      {
        std::lock_guard lg {state().mutex};
        enabled = state().config.clipboard_sync;
        is_run = state().running;
        existing = state().clipboard_pgid;
      }
      if (!enabled || !is_run) {
        stop_clipboard_bridge();
        return;
      }
      if (existing > 1 && kill(-existing, 0) == 0) {
        return;
      }
      if (!find_in_path("wl-paste") || !find_in_path("wl-copy")) {
        return;
      }
      const std::string desk = desk_wayland_display();
      if (desk.empty()) {
        return;
      }
      const fs::path script = isolated_clip_script_path();
      if (access(script.c_str(), X_OK) != 0) {
        return;
      }
      const pid_t pid = fork();
      if (pid < 0) {
        return;
      }
      if (pid == 0) {
        setsid();
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
          dup2(devnull, STDIN_FILENO);
          dup2(devnull, STDOUT_FILENO);
          dup2(devnull, STDERR_FILENO);
          if (devnull > 2) {
            close(devnull);
          }
        }
        execl(script.c_str(), script.c_str(), desk.c_str(), DEFAULT_SOCKET_NAME, nullptr);
        _exit(127);
      }
      std::lock_guard lg {state().mutex};
      state().clipboard_pgid = pid;
      BOOST_LOG(info) << "Sunbeam isolated session: clipboard bridge started (pgid=" << pid << ")";
    }

    bool is_session_pid_alive(pid_t pid) {
      if (pid <= 1) {
        return false;
      }
      int status = 0;
      const pid_t r = waitpid(pid, &status, WNOHANG);
      if (r == pid || (r < 0 && errno == ECHILD)) {
        return false;
      }
      return kill(pid, 0) == 0;
    }

    void teardown_session_now() {
      stop_clipboard_bridge();
      close_fake_input_client();
      pid_t pgid = -1;
      {
        auto &st = state();
        std::lock_guard lg {st.mutex};
        pgid = st.session_pgid;
        st.session_pgid = -1;
        st.running = false;
        st.fast_active_stream.store(false, std::memory_order_release);
      }
      if (pgid > 1) {
        BOOST_LOG(info) << "Sunbeam isolated session: stopping headless KWin (pgid=" << pgid << ")";
        terminate_pgid(pgid);
      }
      std::error_code ec;
      const fs::path sock = runtime_dir() / DEFAULT_SOCKET_NAME;
      fs::remove(sock, ec);
      fs::remove(sock.string() + ".lock", ec);
      notify_state_changed();
    }

    void timer_loop() {
      auto &st = state();
      while (true) {
        bool do_teardown = false;
        {
          std::unique_lock lk {st.mutex};
          st.timer_cv.wait(lk, [&st]() {
            return st.timer_stop || st.timer_armed;
          });
          if (st.timer_stop) {
            return;
          }
          const auto gen = st.timer_generation;
          const auto deadline = st.timer_deadline;
          st.timer_cv.wait_until(lk, deadline, [&st, gen]() {
            return st.timer_stop || !st.timer_armed || st.timer_generation != gen;
          });
          if (st.timer_stop) {
            return;
          }
          if (st.timer_armed && st.timer_generation == gen && !st.fast_active_stream.load(std::memory_order_acquire)) {
            st.timer_armed = false;
            do_teardown = true;
          }
        }
        if (do_teardown) {
          teardown_session_now();
        }
      }
    }

    void flush_input_locked(runtime_state_t &st) {
      if (st.input_dpy) {
        wl_display_flush(st.input_dpy);
      }
    }
#endif
  }  // namespace

  // --- Pure testable helpers ---

  int clamp_grace_seconds(int seconds) {
    if (seconds < 0) {
      return GRACE_KEEP_FOREVER;
    }
    return std::clamp(seconds, MIN_GRACE_SECONDS, MAX_GRACE_SECONDS);
  }

  std::uint32_t map_vk_to_linux_key(std::uint16_t vk_code, bool /*extended*/) {
#ifdef __linux__
    static constexpr std::array<std::pair<std::uint16_t, std::uint32_t>, 53> special_keys {{
      {0x08, KEY_BACKSPACE},
      {0x09, KEY_TAB},
      {0x0D, KEY_ENTER},
      {0x10, KEY_LEFTSHIFT},
      {0xA0, KEY_LEFTSHIFT},
      {0x11, KEY_LEFTCTRL},
      {0xA2, KEY_LEFTCTRL},
      {0x12, KEY_LEFTALT},
      {0xA4, KEY_LEFTALT},
      {0x14, KEY_CAPSLOCK},
      {0x1B, KEY_ESC},
      {0x20, KEY_SPACE},
      {0x21, KEY_PAGEUP},
      {0x22, KEY_PAGEDOWN},
      {0x23, KEY_END},
      {0x24, KEY_HOME},
      {0x25, KEY_LEFT},
      {0x26, KEY_UP},
      {0x27, KEY_RIGHT},
      {0x28, KEY_DOWN},
      {0x2C, KEY_SYSRQ},
      {0x2D, KEY_INSERT},
      {0x2E, KEY_DELETE},
      {0x5B, KEY_LEFTMETA},
      {0x5C, KEY_RIGHTMETA},
      {0x5D, KEY_COMPOSE},
      {0x6A, KEY_KPASTERISK},
      {0x6B, KEY_KPPLUS},
      {0x6D, KEY_KPMINUS},
      {0x6E, KEY_KPDOT},
      {0x6F, KEY_KPSLASH},
      {0x90, KEY_NUMLOCK},
      {0x91, KEY_SCROLLLOCK},
      {0xA1, KEY_RIGHTSHIFT},
      {0xA3, KEY_RIGHTCTRL},
      {0xA5, KEY_RIGHTALT},
      {0xBA, KEY_SEMICOLON},
      {0xBB, KEY_EQUAL},
      {0xBC, KEY_COMMA},
      {0xBD, KEY_MINUS},
      {0xBE, KEY_DOT},
      {0xBF, KEY_SLASH},
      {0xC0, KEY_GRAVE},
      {0xC1, KEY_RO},
      {0xDB, KEY_LEFTBRACE},
      {0xDC, KEY_BACKSLASH},
      {0xDD, KEY_RIGHTBRACE},
      {0xDE, KEY_APOSTROPHE},
      {0xE2, KEY_102ND},
      {VK_EXT_UNDO, KEY_UNDO},
      {VK_EXT_CUT, KEY_CUT},
      {VK_EXT_COPY, KEY_COPY},
      {VK_EXT_PASTE, KEY_PASTE},
    }};
    for (const auto &[vk, linux_key] : special_keys) {
      if (vk == vk_code) {
        return linux_key;
      }
    }
    if (vk_code >= 0x30 && vk_code <= 0x39) {
      static constexpr std::array<std::uint32_t, 10> digits {
        KEY_0,
        KEY_1,
        KEY_2,
        KEY_3,
        KEY_4,
        KEY_5,
        KEY_6,
        KEY_7,
        KEY_8,
        KEY_9,
      };
      return digits[vk_code - 0x30];
    }
    if (vk_code >= 0x41 && vk_code <= 0x5A) {
      static constexpr std::array<std::uint32_t, 26> letters {
        KEY_A,
        KEY_B,
        KEY_C,
        KEY_D,
        KEY_E,
        KEY_F,
        KEY_G,
        KEY_H,
        KEY_I,
        KEY_J,
        KEY_K,
        KEY_L,
        KEY_M,
        KEY_N,
        KEY_O,
        KEY_P,
        KEY_Q,
        KEY_R,
        KEY_S,
        KEY_T,
        KEY_U,
        KEY_V,
        KEY_W,
        KEY_X,
        KEY_Y,
        KEY_Z,
      };
      return letters[vk_code - 0x41];
    }
    if (vk_code >= 0x60 && vk_code <= 0x69) {
      static constexpr std::array<std::uint32_t, 10> kp_digits {
        KEY_KP0,
        KEY_KP1,
        KEY_KP2,
        KEY_KP3,
        KEY_KP4,
        KEY_KP5,
        KEY_KP6,
        KEY_KP7,
        KEY_KP8,
        KEY_KP9,
      };
      return kp_digits[vk_code - 0x60];
    }
    if (vk_code >= 0x70 && vk_code <= 0x87) {
      static constexpr std::array<std::uint32_t, 24> fkeys {
        KEY_F1,
        KEY_F2,
        KEY_F3,
        KEY_F4,
        KEY_F5,
        KEY_F6,
        KEY_F7,
        KEY_F8,
        KEY_F9,
        KEY_F10,
        KEY_F11,
        KEY_F12,
        KEY_F13,
        KEY_F14,
        KEY_F15,
        KEY_F16,
        KEY_F17,
        KEY_F18,
        KEY_F19,
        KEY_F20,
        KEY_F21,
        KEY_F22,
        KEY_F23,
        KEY_F24,
      };
      return fkeys[vk_code - 0x70];
    }
#else
    (void) vk_code;
#endif
    return 0;
  }

  std::optional<std::uint32_t> map_mouse_button_to_linux(int button) {
    switch (button) {
      case SB_BUTTON_LEFT:
        return BTN_LEFT;
      case SB_BUTTON_MIDDLE:
        return BTN_MIDDLE;
      case SB_BUTTON_RIGHT:
        return BTN_RIGHT;
      case SB_BUTTON_X1:
        return BTN_SIDE;
      case SB_BUTTON_X2:
        return BTN_EXTRA;
      default:
        return std::nullopt;
    }
  }

  std::vector<std::uint32_t> utf8_to_xkb_keysyms(std::string_view utf8) {
    std::vector<std::uint32_t> out;
    std::size_t i = 0;
    while (i < utf8.size()) {
      const auto b0 = static_cast<unsigned char>(utf8[i]);
      std::uint32_t cp = 0;
      std::size_t len = 1;
      if (b0 < 0x80) {
        cp = b0;
        len = 1;
      } else if ((b0 & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
        const auto b1 = static_cast<unsigned char>(utf8[i + 1]);
        if ((b1 & 0xC0) != 0x80) {
          ++i;
          continue;
        }
        cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F);
        if (cp < 0x80) {
          i += 2;
          continue;
        }
        len = 2;
      } else if ((b0 & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
        const auto b1 = static_cast<unsigned char>(utf8[i + 1]);
        const auto b2 = static_cast<unsigned char>(utf8[i + 2]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) {
          ++i;
          continue;
        }
        cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
        if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) {
          i += 3;
          continue;
        }
        len = 3;
      } else if ((b0 & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
        const auto b1 = static_cast<unsigned char>(utf8[i + 1]);
        const auto b2 = static_cast<unsigned char>(utf8[i + 2]);
        const auto b3 = static_cast<unsigned char>(utf8[i + 3]);
        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) {
          ++i;
          continue;
        }
        cp = ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F);
        if (cp < 0x10000 || cp > 0x10FFFF) {
          i += 4;
          continue;
        }
        len = 4;
      } else {
        ++i;
        continue;
      }
      i += len;

      if (cp == '\n' || cp == '\r') {
        out.push_back(XKB_KEY_RETURN);
      } else if (cp == '\t') {
        out.push_back(XKB_KEY_TAB);
      } else if (cp >= 0x20 && cp <= 0xFF) {
        out.push_back(cp);
      } else if (cp > 0xFF) {
        out.push_back(0x01000000u | cp);
      }
    }
    return out;
  }

  std::uint64_t fnv1a_64(std::string_view data) {
    constexpr std::uint64_t offset_basis = 14695981039346656037ULL;
    constexpr std::uint64_t prime = 1099511628211ULL;
    std::uint64_t h = offset_basis;
    for (unsigned char c : data) {
      h ^= static_cast<std::uint64_t>(c);
      h *= prime;
    }
    return h;
  }

  std::string build_browser_wrapper_script(
    std::string_view /*browser_name*/,
    std::string_view real_binary,
    bool is_firefox,
    std::string_view profile_dir,
    std::string_view flag_file
  ) {
    std::ostringstream ss;
    ss << "#!/bin/sh\n";
    ss << "if [ -f " << shell_single_quote(flag_file) << " ]; then\n";
    ss << "  mkdir -p " << shell_single_quote(profile_dir) << "\n";
    if (is_firefox) {
      ss << "  exec " << shell_single_quote(real_binary)
         << " --no-remote --profile " << shell_single_quote(profile_dir) << " \"$@\"\n";
    } else {
      ss << "  exec " << shell_single_quote(real_binary)
         << " --user-data-dir=" << shell_single_quote(profile_dir)
         << " --no-first-run \"$@\"\n";
    }
    ss << "fi\n";
    ss << "exec " << shell_single_quote(real_binary) << " \"$@\"\n";
    return ss.str();
  }

  std::string build_isolated_dbus_session_config(
    std::string_view base_session_conf,
    std::string_view override_service_dir
  ) {
    std::ostringstream ss;
    ss << "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\"\n";
    ss << " \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n";
    ss << "<busconfig>\n";
    ss << "  <servicedir>" << xml_escape(override_service_dir) << "</servicedir>\n";
    ss << "  <include>" << xml_escape(base_session_conf) << "</include>\n";
    ss << "  <policy context=\"default\">\n";
    ss << "    <deny send_destination=\"org.a11y.Bus\"/>\n";
    ss << "    <deny own=\"org.a11y.Bus\"/>\n";
    ss << "  </policy>\n";
    ss << "</busconfig>\n";
    return ss.str();
  }

  std::pair<double, double> map_abs_to_logical(
    const platf::touch_port_t &tp,
    float x,
    float y,
    int logical_w,
    int logical_h
  ) {
    const double src_w = tp.logical_width > 0 ? tp.logical_width : (tp.width > 0 ? tp.width : logical_w);
    const double src_h = tp.logical_height > 0 ? tp.logical_height : (tp.height > 0 ? tp.height : logical_h);
    const double dst_w = logical_w > 0 ? logical_w : src_w;
    const double dst_h = logical_h > 0 ? logical_h : src_h;
    if (src_w <= 0.0 || src_h <= 0.0) {
      return {0.0, 0.0};
    }
    const double rel_x = static_cast<double>(x) - static_cast<double>(tp.offset_x);
    const double rel_y = static_cast<double>(y) - static_cast<double>(tp.offset_y);
    const double nx = std::clamp(rel_x / src_w, 0.0, 1.0);
    const double ny = std::clamp(rel_y / src_h, 0.0, 1.0);
    return {nx * dst_w, ny * dst_h};
  }

  // --- Runtime lifecycle ---

  void start() {
    auto &st = state();
    bool need_env = false;
    bool sep_profile = true;
    {
      std::lock_guard lg {st.mutex};
      if (st.started) {
        return;
      }
      st.started = true;
      sep_profile = st.config.separate_browser_profile;
#ifdef SUNSHINE_BUILD_KWIN
      st.timer_stop = false;
      st.timer_armed = false;
      st.timer_thread = std::thread(timer_loop);
      need_env = true;
#endif
    }
#ifdef SUNSHINE_BUILD_KWIN
    if (need_env) {
      ensure_isolated_env_files(sep_profile);
    }
#else
    (void) need_env;
    (void) sep_profile;
#endif
    BOOST_LOG(info) << "Sunbeam isolated session: initialized (supported=" << (is_supported() ? "yes" : "no") << ")";
  }

  void stop() {
#ifdef SUNSHINE_BUILD_KWIN
    std::thread timer_to_join;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (!st.started) {
        return;
      }
      st.started = false;
      st.fast_active_stream.store(false, std::memory_order_release);
      st.timer_stop = true;
      st.timer_armed = false;
      ++st.timer_generation;
      st.timer_cv.notify_all();
      timer_to_join = std::move(st.timer_thread);
    }
    if (timer_to_join.joinable()) {
      timer_to_join.join();
    }
    teardown_session_now();
#else
    std::lock_guard lg {state().mutex};
    state().started = false;
#endif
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
    const char *x11 = std::getenv("DISPLAY");
    const bool has_session = (wl && wl[0] != '\0') || (x11 && x11[0] != '\0');
    return has_session && find_in_path("kwin_wayland").has_value() && find_in_path("dbus-run-session").has_value();
#else
    return false;
#endif
  }

  bool is_running() {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().running_override.has_value()) {
        return *state().running_override;
      }
    }
#endif
#ifdef SUNSHINE_BUILD_KWIN
    std::lock_guard lg {state().mutex};
    return state().running && is_session_pid_alive(state().session_pgid);
#else
    return false;
#endif
  }

  bool is_active_stream() {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().active_stream_override.has_value()) {
        return *state().active_stream_override;
      }
    }
#endif
    return state().fast_active_stream.load(std::memory_order_acquire);
  }

  std::string active_wayland_display() {
    if (!is_active_stream()) {
      return {};
    }
    return DEFAULT_SOCKET_NAME;
  }

  config_t get_config() {
    std::lock_guard lg {state().mutex};
    return state().config;
  }

  void set_config(const config_t &cfg) {
    config_t normalized = cfg;
    normalized.grace_seconds = clamp_grace_seconds(cfg.grace_seconds);

    bool running_now = false;
    int last_w = 1920;
    int last_h = 1080;
    double eff_scale = 1.0;
    bool scale_changed = false;
    bool clip_changed = false;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      scale_changed = (st.config.scale_mode != normalized.scale_mode);
      clip_changed = (st.config.clipboard_sync != normalized.clipboard_sync);
      st.config = normalized;
      running_now = st.running;
      last_w = st.last_width > 0 ? st.last_width : 1920;
      last_h = st.last_height > 0 ? st.last_height : 1080;
      eff_scale = sunbeam::virtual_display::resolve_scale_factor(normalized.scale_mode, last_w, last_h);
      st.effective_scale = eff_scale;
      st.logical_width.store(std::max(1, static_cast<int>(std::lround(last_w / eff_scale))), std::memory_order_release);
      st.logical_height.store(std::max(1, static_cast<int>(std::lround(last_h / eff_scale))), std::memory_order_release);
    }

#ifdef SUNSHINE_BUILD_KWIN
    sync_browser_profile_flag_file(normalized.separate_browser_profile);
    if (running_now) {
      if (scale_changed) {
        configure_isolated_output(last_w, last_h, eff_scale);
      }
      if (clip_changed) {
        if (normalized.clipboard_sync) {
          start_clipboard_bridge_if_enabled();
        } else {
          stop_clipboard_bridge();
        }
      }
    }
#else
    (void) running_now;
    (void) scale_changed;
    (void) clip_changed;
#endif
    notify_state_changed();
  }

  status_t get_status() {
    auto &st = state();
    status_t out;
    out.supported = is_supported();
    out.active_stream = is_active_stream();
    out.running = is_running();
    std::lock_guard lg {st.mutex};
    out.socket_name = DEFAULT_SOCKET_NAME;
    out.grace_seconds = st.config.grace_seconds;
    out.clipboard_sync = st.config.clipboard_sync;
    out.separate_browser_profile = st.config.separate_browser_profile;
    out.scale_mode = st.config.scale_mode;
    out.effective_scale = st.effective_scale;
    return out;
  }

  void set_state_change_callback(std::function<void()> cb) {
    std::lock_guard lg {state().mutex};
    state().on_state_change = std::move(cb);
  }

  void on_session_start(int width, int height) {
    if (!is_supported()) {
      BOOST_LOG(warning) << "Sunbeam isolated session: requested but not supported on this host";
      return;
    }

#ifdef SUNSHINE_BUILD_KWIN
    const int eff_w = width > 0 ? width : 1920;
    const int eff_h = height > 0 ? height : 1080;
    config_t cfg;
    bool reusing = false;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      cfg = st.config;
      st.timer_armed = false;
      ++st.timer_generation;
      st.timer_cv.notify_all();
      st.last_width = eff_w;
      st.last_height = eff_h;
      const double eff_scale = sunbeam::virtual_display::resolve_scale_factor(cfg.scale_mode, eff_w, eff_h);
      st.effective_scale = eff_scale;
      st.logical_width.store(std::max(1, static_cast<int>(std::lround(eff_w / eff_scale))), std::memory_order_release);
      st.logical_height.store(std::max(1, static_cast<int>(std::lround(eff_h / eff_scale))), std::memory_order_release);
      if (st.running && is_session_pid_alive(st.session_pgid)) {
        reusing = true;
      } else {
        st.running = false;
        st.session_pgid = -1;
      }
    }

    ensure_isolated_env_files(cfg.separate_browser_profile);
    const double eff_scale = sunbeam::virtual_display::resolve_scale_factor(cfg.scale_mode, eff_w, eff_h);

    if (reusing) {
      BOOST_LOG(info) << "Sunbeam isolated session: reusing headless KWin session for " << eff_w << "x" << eff_h;
      configure_isolated_output(eff_w, eff_h, eff_scale);
    } else {
      std::error_code ec;
      const fs::path sock = runtime_dir() / DEFAULT_SOCKET_NAME;
      fs::remove(sock, ec);
      fs::remove(sock.string() + ".lock", ec);

      const std::string w_str = std::to_string(eff_w);
      const std::string h_str = std::to_string(eff_h);
      const std::string s_str = sunbeam::virtual_display::format_scale_arg(eff_scale);
      const std::string bin_path = isolated_bin_dir().string() + ":" + (std::getenv("PATH") ? std::getenv("PATH") : "/usr/bin:/bin");
      const std::string init_script = isolated_init_script_path().string();
      const std::string host_atspi_addr = resolve_host_atspi_bus_address();
      const fs::path dbus_cfg = isolated_dbus_config_path();
      const bool has_dbus_cfg = (access(dbus_cfg.c_str(), R_OK) == 0);
      const std::string dbus_cfg_arg = has_dbus_cfg ? ("--config-file=" + dbus_cfg.string()) : std::string();

      std::vector<const char *> argv;
      argv.reserve(16);
      argv.push_back("dbus-run-session");
      if (has_dbus_cfg) {
        argv.push_back(dbus_cfg_arg.c_str());
      }
      argv.push_back("--");
      argv.push_back("kwin_wayland");
      argv.push_back("--virtual");
      argv.push_back("--socket");
      argv.push_back(DEFAULT_SOCKET_NAME);
      argv.push_back("--xwayland");
      argv.push_back("--width");
      argv.push_back(w_str.c_str());
      argv.push_back("--height");
      argv.push_back(h_str.c_str());
      argv.push_back("--scale");
      argv.push_back(s_str.c_str());
      argv.push_back("--");
      argv.push_back(init_script.c_str());
      argv.push_back(nullptr);

      const pid_t pid = fork();
      if (pid < 0) {
        BOOST_LOG(error) << "Sunbeam isolated session: fork() failed";
        return;
      }
      if (pid == 0) {
        setsid();
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
          dup2(devnull, STDIN_FILENO);
          dup2(devnull, STDOUT_FILENO);
          dup2(devnull, STDERR_FILENO);
          if (devnull > 2) {
            close(devnull);
          }
        }
        unsetenv("DISPLAY");
        unsetenv("WAYLAND_DISPLAY");
        setenv("KWIN_WAYLAND_NO_PERMISSION_CHECKS", "1", 1);
        setenv("PATH", bin_path.c_str(), 1);
        if (!host_atspi_addr.empty()) {
          setenv("AT_SPI_BUS_ADDRESS", host_atspi_addr.c_str(), 1);
        } else {
          setenv("NO_AT_BRIDGE", "1", 1);
        }
        execvp("dbus-run-session", const_cast<char *const *>(argv.data()));
        _exit(127);
      }

      {
        std::lock_guard lg {state().mutex};
        state().session_pgid = pid;
      }

      bool ready = false;
      for (int i = 0; i < 60; ++i) {
        if (!is_session_pid_alive(pid)) {
          BOOST_LOG(error) << "Sunbeam isolated session: kwin_wayland exited before becoming ready";
          break;
        }
        if (probe_isolated_wayland_ready()) {
          ready = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (!ready) {
        BOOST_LOG(error) << "Sunbeam isolated session: timed out waiting for " << DEFAULT_SOCKET_NAME;
        teardown_session_now();
        return;
      }
      {
        std::lock_guard lg {state().mutex};
        state().running = true;
      }
      BOOST_LOG(info) << "Sunbeam isolated session: headless KWin ready on " << DEFAULT_SOCKET_NAME
                      << " (" << eff_w << "x" << eff_h << " scale=" << s_str << ")";
    }

    if (!connect_fake_input_client()) {
      BOOST_LOG(warning) << "Sunbeam isolated session: continuing without fake_input client";
    }
    start_clipboard_bridge_if_enabled();
    state().fast_active_stream.store(true, std::memory_order_release);
    notify_state_changed();
#else
    (void) width;
    (void) height;
#endif
  }

  void on_stream_detached() {
    if (state().fast_active_stream.exchange(false, std::memory_order_acq_rel)) {
      BOOST_LOG(info) << "Sunbeam isolated session: stream detached (keeping session state)";
      notify_state_changed();
    }
  }

  void on_session_stop(bool force_close) {
    state().fast_active_stream.store(false, std::memory_order_release);
#ifdef SUNSHINE_BUILD_KWIN
    bool teardown_now = false;
    int grace = DEFAULT_GRACE_SECONDS;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      grace = st.config.grace_seconds;
      if (force_close || grace == 0) {
        st.timer_armed = false;
        ++st.timer_generation;
        teardown_now = true;
      } else if (grace < 0) {
        BOOST_LOG(info) << "Sunbeam isolated session: keeping headless session alive in background";
      } else {
        st.timer_armed = true;
        ++st.timer_generation;
        st.timer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(grace);
        st.timer_cv.notify_all();
        BOOST_LOG(info) << "Sunbeam isolated session: stopping headless session in " << grace << "s unless resumed";
      }
    }
    if (teardown_now) {
      teardown_session_now();
    } else {
      notify_state_changed();
    }
#else
    (void) force_close;
#endif
  }

  void stop_session_now() {
#ifdef SUNSHINE_BUILD_KWIN
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.timer_armed = false;
      ++st.timer_generation;
      st.fast_active_stream.store(false, std::memory_order_release);
    }
    teardown_session_now();
#endif
  }

  // --- Isolated Wayland input injection ---

  void move_mouse(int dx, int dy) {
#ifdef SUNSHINE_BUILD_KWIN
    auto &st = state();
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input) {
      return;
    }
    org_kde_kwin_fake_input_pointer_motion(
      st.fake_input,
      wl_fixed_from_int(dx),
      wl_fixed_from_int(dy)
    );
    flush_input_locked(st);
#else
    (void) dx;
    (void) dy;
#endif
  }

  void abs_mouse(const platf::touch_port_t &tp, float x, float y) {
#ifdef SUNSHINE_BUILD_KWIN
    auto &st = state();
    const auto [lx, ly] = map_abs_to_logical(
      tp,
      x,
      y,
      st.logical_width.load(std::memory_order_acquire),
      st.logical_height.load(std::memory_order_acquire)
    );
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input || st.fake_input_ver < 3) {
      return;
    }
    org_kde_kwin_fake_input_pointer_motion_absolute(
      st.fake_input,
      wl_fixed_from_double(lx),
      wl_fixed_from_double(ly)
    );
    flush_input_locked(st);
#else
    (void) tp;
    (void) x;
    (void) y;
#endif
  }

  void button_mouse(int button, bool release) {
#ifdef SUNSHINE_BUILD_KWIN
    const auto linux_btn = map_mouse_button_to_linux(button);
    if (!linux_btn) {
      return;
    }
    auto &st = state();
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input) {
      return;
    }
    org_kde_kwin_fake_input_button(st.fake_input, *linux_btn, release ? 0u : 1u);
    flush_input_locked(st);
#else
    (void) button;
    (void) release;
#endif
  }

  void scroll(int high_res_distance) {
#ifdef SUNSHINE_BUILD_KWIN
    auto &st = state();
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input) {
      return;
    }
    const double value = -static_cast<double>(high_res_distance) / 120.0 * 15.0;
    org_kde_kwin_fake_input_axis(st.fake_input, WL_AXIS_VERTICAL, wl_fixed_from_double(value));
    flush_input_locked(st);
#else
    (void) high_res_distance;
#endif
  }

  void hscroll(int high_res_distance) {
#ifdef SUNSHINE_BUILD_KWIN
    auto &st = state();
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input) {
      return;
    }
    const double value = static_cast<double>(high_res_distance) / 120.0 * 15.0;
    org_kde_kwin_fake_input_axis(st.fake_input, WL_AXIS_HORIZONTAL, wl_fixed_from_double(value));
    flush_input_locked(st);
#else
    (void) high_res_distance;
#endif
  }

  void keyboard_update(std::uint16_t modcode, bool release, std::uint8_t /*flags*/, bool extended) {
#ifdef SUNSHINE_BUILD_KWIN
    const std::uint32_t linux_key = map_vk_to_linux_key(modcode, extended);
    if (linux_key == 0) {
      return;
    }
    auto &st = state();
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input || st.fake_input_ver < 4) {
      return;
    }
    org_kde_kwin_fake_input_keyboard_key(st.fake_input, linux_key, release ? 0u : 1u);
    flush_input_locked(st);
#else
    (void) modcode;
    (void) release;
    (void) extended;
#endif
  }

  void unicode(const char *utf8, int size) {
#ifdef SUNSHINE_BUILD_KWIN
    if (!utf8 || size <= 0) {
      return;
    }
    const auto syms = utf8_to_xkb_keysyms(std::string_view(utf8, static_cast<std::size_t>(size)));
    if (syms.empty()) {
      return;
    }
    auto &st = state();
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input || st.fake_input_ver < 6) {
      return;
    }
    for (std::uint32_t sym : syms) {
      org_kde_kwin_fake_input_keyboard_keysym(st.fake_input, sym, 1u);
      org_kde_kwin_fake_input_keyboard_keysym(st.fake_input, sym, 0u);
    }
    flush_input_locked(st);
#else
    (void) utf8;
    (void) size;
#endif
  }

  void touch_update(const platf::touch_port_t & /*tp*/, const platf::touch_input_t &touch) {
#ifdef SUNSHINE_BUILD_KWIN
    auto &st = state();
    std::lock_guard ilg {st.input_mutex};
    if (!st.fake_input || st.fake_input_ver < 2) {
      return;
    }
    const double lx = std::clamp<double>(touch.x, 0.0, 1.0) * st.logical_width.load(std::memory_order_acquire);
    const double ly = std::clamp<double>(touch.y, 0.0, 1.0) * st.logical_height.load(std::memory_order_acquire);
    switch (touch.eventType) {
      case SB_TOUCH_CANCEL_ALL:
        org_kde_kwin_fake_input_touch_cancel(st.fake_input);
        st.active_touches.clear();
        break;
      case SB_TOUCH_CANCEL:
        org_kde_kwin_fake_input_touch_up(st.fake_input, touch.pointerId);
        org_kde_kwin_fake_input_touch_frame(st.fake_input);
        std::erase(st.active_touches, touch.pointerId);
        break;
      case SB_TOUCH_UP:
        org_kde_kwin_fake_input_touch_up(st.fake_input, touch.pointerId);
        org_kde_kwin_fake_input_touch_frame(st.fake_input);
        std::erase(st.active_touches, touch.pointerId);
        break;
      case SB_TOUCH_DOWN:
        org_kde_kwin_fake_input_touch_down(st.fake_input, touch.pointerId, wl_fixed_from_double(lx), wl_fixed_from_double(ly));
        org_kde_kwin_fake_input_touch_frame(st.fake_input);
        if (std::find(st.active_touches.begin(), st.active_touches.end(), touch.pointerId) == st.active_touches.end()) {
          st.active_touches.push_back(touch.pointerId);
        }
        break;
      case SB_TOUCH_MOVE:
        org_kde_kwin_fake_input_touch_motion(st.fake_input, touch.pointerId, wl_fixed_from_double(lx), wl_fixed_from_double(ly));
        org_kde_kwin_fake_input_touch_frame(st.fake_input);
        break;
      default:
        return;
    }
    flush_input_locked(st);
#else
    (void) touch;
#endif
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_supported_override(std::optional<bool> supported) {
      std::lock_guard lg {state().mutex};
      state().supported_override = supported;
    }

    void set_running_override(std::optional<bool> running) {
      std::lock_guard lg {state().mutex};
      state().running_override = running;
    }

    void set_active_stream_override(std::optional<bool> active_stream) {
      std::lock_guard lg {state().mutex};
      state().active_stream_override = active_stream;
    }

    void reset() {
      std::lock_guard lg {state().mutex};
      state().config = config_t {};
      state().running = false;
      state().fast_active_stream.store(false, std::memory_order_release);
      state().last_width = 1920;
      state().last_height = 1080;
      state().effective_scale = 1.0;
      state().logical_width.store(1920, std::memory_order_release);
      state().logical_height.store(1080, std::memory_order_release);
      state().timer_armed = false;
      ++state().timer_generation;
      state().supported_override.reset();
      state().running_override.reset();
      state().active_stream_override.reset();
      state().on_state_change = nullptr;
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::isolated_session
