/**
 * @file src/sunbeam_isolated_sandbox.cpp
 * @brief Isolated nested KWin compositor spawning, XDG/browser profile/D-Bus setup,
 *        Wayland socket readiness probing, kscreen sizing, and clipboard bridge lifecycle.
 */

// local includes
#include "sunbeam_isolated_sandbox.h"

#include "logging.h"
#include "sunbeam_kscreen.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  #include <cerrno>
  #include <csignal>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <sys/wait.h>
  #include <unistd.h>
  #include <wayland-client.h>

  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif

  // generated protocol headers
  #include <fake-input.h>
  #include <zkde-screencast-unstable-v1.h>
#endif

namespace fs = std::filesystem;

namespace sunbeam::isolated_session::sandbox {
  namespace {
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

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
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

    std::string desk_wayland_display(std::string_view isolated_socket_name) {
      const char *wl = std::getenv("WAYLAND_DISPLAY");
      if (wl && wl[0] != '\0' && std::string_view(wl) != isolated_socket_name) {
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

    bool probe_isolated_wayland_ready(std::string_view socket_name) {
      const std::string sock_str(socket_name);
      struct wl_display *dpy = wl_display_connect(sock_str.c_str());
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
#endif
  }  // namespace

  // --- Pure testable configuration builders ---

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

  // --- Sandbox runtime controller ---

  bool controller_t::is_supported() const {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    const char *wl = std::getenv("WAYLAND_DISPLAY");
    const char *x11 = std::getenv("DISPLAY");
    const bool has_session = (wl && wl[0] != '\0') || (x11 && x11[0] != '\0');
    return has_session && find_in_path("kwin_wayland").has_value() && find_in_path("dbus-run-session").has_value();
#else
    return false;
#endif
  }

  bool controller_t::is_compositor_alive() const {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    pid_t pgid = -1;
    {
      std::lock_guard lg {mutex_};
      pgid = session_pgid_;
    }
    return is_session_pid_alive(pgid);
#else
    return false;
#endif
  }

  void controller_t::sync_browser_profile_flag_file(bool enabled) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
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
#else
    (void) enabled;
#endif
  }

  void controller_t::ensure_env_files(bool separate_browser_profile) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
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
#else
    (void) separate_browser_profile;
#endif
  }

  void controller_t::configure_output(std::string_view socket_name, int width, int height, double scale) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    const auto out_info = sunbeam::kscreen::query_outputs(socket_name);
    const std::string out_name = sunbeam::kscreen::find_first_virtual_output(out_info.output);
    sunbeam::kscreen::configure_mode_and_scale(
      out_name,
      width,
      height,
      scale,
      socket_name,
      nullptr,
      out_info.output
    );
#else
    (void) socket_name;
    (void) width;
    (void) height;
    (void) scale;
#endif
  }

  bool controller_t::spawn_compositor(std::string_view socket_name, int width, int height, double scale) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    std::error_code ec;
    const std::string sock_str(socket_name);
    const fs::path sock = runtime_dir() / sock_str;
    fs::remove(sock, ec);
    fs::remove(sock.string() + ".lock", ec);

    const std::string w_str = std::to_string(width);
    const std::string h_str = std::to_string(height);
    const std::string s_str = sunbeam::kscreen::format_scale_arg(scale);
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
    argv.push_back(sock_str.c_str());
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
      return false;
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
      std::lock_guard lg {mutex_};
      session_pgid_ = pid;
    }

    bool ready = false;
    for (int i = 0; i < 60; ++i) {
      if (!is_session_pid_alive(pid)) {
        BOOST_LOG(error) << "Sunbeam isolated session: kwin_wayland exited before becoming ready";
        break;
      }
      if (probe_isolated_wayland_ready(socket_name)) {
        ready = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!ready) {
      BOOST_LOG(error) << "Sunbeam isolated session: timed out waiting for " << socket_name;
      return false;
    }

    BOOST_LOG(info) << "Sunbeam isolated session: headless KWin ready on " << socket_name
                    << " (" << width << "x" << height << " scale=" << s_str << ")";
    return true;
#else
    (void) socket_name;
    (void) width;
    (void) height;
    (void) scale;
    return false;
#endif
  }

  void controller_t::stop_clipboard_bridge() {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    pid_t pgid = -1;
    {
      std::lock_guard lg {mutex_};
      pgid = clipboard_pgid_;
      clipboard_pgid_ = -1;
    }
    if (pgid > 1) {
      terminate_pgid(pgid);
    }
#endif
  }

  void controller_t::start_clipboard_bridge_if_enabled(
    std::string_view socket_name,
    bool clipboard_sync_enabled,
    bool running
  ) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    pid_t existing = -1;
    {
      std::lock_guard lg {mutex_};
      existing = clipboard_pgid_;
    }
    if (!clipboard_sync_enabled || !running) {
      stop_clipboard_bridge();
      return;
    }
    if (existing > 1 && kill(-existing, 0) == 0) {
      return;
    }
    if (!find_in_path("wl-paste") || !find_in_path("wl-copy")) {
      return;
    }
    const std::string desk = desk_wayland_display(socket_name);
    if (desk.empty()) {
      return;
    }
    const fs::path script = isolated_clip_script_path();
    if (access(script.c_str(), X_OK) != 0) {
      return;
    }
    const std::string sock_str(socket_name);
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
      execl(script.c_str(), script.c_str(), desk.c_str(), sock_str.c_str(), nullptr);
      _exit(127);
    }
    {
      std::lock_guard lg {mutex_};
      clipboard_pgid_ = pid;
    }
    BOOST_LOG(info) << "Sunbeam isolated session: clipboard bridge started (pgid=" << pid << ")";
#else
    (void) socket_name;
    (void) clipboard_sync_enabled;
    (void) running;
#endif
  }

  void controller_t::teardown_compositor(std::string_view socket_name) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    stop_clipboard_bridge();
    pid_t pgid = -1;
    {
      std::lock_guard lg {mutex_};
      pgid = session_pgid_;
      session_pgid_ = -1;
    }
    if (pgid > 1) {
      BOOST_LOG(info) << "Sunbeam isolated session: stopping headless KWin (pgid=" << pgid << ")";
      terminate_pgid(pgid);
    }
    std::error_code ec;
    const fs::path sock = runtime_dir() / std::string(socket_name);
    fs::remove(sock, ec);
    fs::remove(sock.string() + ".lock", ec);
#else
    (void) socket_name;
#endif
  }
}  // namespace sunbeam::isolated_session::sandbox
