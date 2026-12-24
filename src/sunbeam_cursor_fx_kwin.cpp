/**
 * @file src/sunbeam_cursor_fx_kwin.cpp
 * @brief Linux KWin 6 declarative QML script deployment & D-Bus ReportCursor runtime for cursor/window FX.
 */

// standard includes
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#ifdef __linux__
  #include <cerrno>
  #include <signal.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_cursor_fx.h"
#include "sunbeam_cursor_fx_kwin.h"
#include "sunbeam_dbus_host.h"
#include "sunbeam_dual_cursor.h"
#include "sunbeam_kwin_scripting.h"
#include "sunbeam_window_poof_qsb.h"

namespace fs = std::filesystem;

namespace sunbeam::cursor_fx_kwin {
#if defined(__linux__) && defined(SUNBEAM_HAS_GIO) && defined(SUNSHINE_BUILD_KWIN)
  namespace {
    constexpr const char *KWIN_PLUGIN_NAME = "sunbeam_cursor_fx";
    constexpr const char *DBUS_PATH = "/dev/lizardbyte/sunbeam/CursorFx";
    constexpr const char *DBUS_INTROSPECTION_XML = R"XML(
<node>
  <interface name="dev.lizardbyte.sunbeam.CursorFx">
    <method name="ReportCursor">
      <arg type="s" name="screen" direction="in"/>
      <arg type="d" name="x" direction="in"/>
      <arg type="d" name="y" direction="in"/>
      <arg type="b" name="edgeCross" direction="in"/>
      <arg type="d" name="tx" direction="in"/>
      <arg type="d" name="ty" direction="in"/>
      <arg type="d" name="tw" direction="in"/>
      <arg type="d" name="th" direction="in"/>
      <arg type="d" name="dx" direction="in"/>
      <arg type="d" name="dy" direction="in"/>
      <arg type="d" name="dw" direction="in"/>
      <arg type="d" name="dh" direction="in"/>
      <arg type="s" name="replyJson" direction="out"/>
    </method>
  </interface>
</node>
)XML";

    struct runtime_state_t {
      std::mutex mutex;
      std::condition_variable cv;
      std::thread worker;

      bool running = false;
      bool stop_requested = false;
      bool reconcile_dirty = false;
      desired_config_t desired {};

      // Worker-owned KWin/GDBus state (shared session bus & loop hosted by sunbeam::dbus_host)
      GDBusConnection *dbus_conn = nullptr;  // borrowed from sunbeam::dbus_host
      sunbeam::dbus_host::registration_t dbus_reg;
      int loaded_script_id = -1;
      desired_config_t loaded {};
      std::string loaded_script_path;
      std::uint64_t load_seq = 0;
    };

    runtime_state_t &rt() {
      static runtime_state_t instance;
      return instance;
    }

    bool has_graphical_session() {
      const char *wayland = std::getenv("WAYLAND_DISPLAY");
      const char *x11 = std::getenv("DISPLAY");
      return (wayland && wayland[0] != '\0') || (x11 && x11[0] != '\0');
    }

    fs::path runtime_base_dir() {
      const char *runtime_dir = std::getenv("XDG_RUNTIME_DIR");
      return (runtime_dir && runtime_dir[0] != '\0') ? fs::path(runtime_dir) : fs::temp_directory_path();
    }

    fs::path script_root_dir() {
      return runtime_base_dir() / "sunbeam-cursor-fx";
    }

    void remove_script_bundle(const std::string &script_path) {
      if (script_path.empty()) {
        return;
      }
      std::error_code ec;
      const fs::path p(script_path);
      const fs::path parent = p.parent_path();
      const fs::path root_dir = script_root_dir();
      unlink(script_path.c_str());
      if (!parent.empty() && parent.parent_path() == root_dir) {
        fs::remove_all(parent, ec);
      }
    }

    bool parse_run_dir_pid(const std::string &name, pid_t &out_pid) {
      constexpr std::string_view prefix = "run-";
      if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) {
        return false;
      }
      const std::size_t dash = name.find('-', prefix.size());
      if (dash == std::string::npos || dash == prefix.size()) {
        return false;
      }
      const std::string pid_str = name.substr(prefix.size(), dash - prefix.size());
      char *end = nullptr;
      errno = 0;
      const long val = std::strtol(pid_str.c_str(), &end, 10);
      if (errno != 0 || !end || *end != '\0' || val <= 0) {
        return false;
      }
      out_pid = static_cast<pid_t>(val);
      return true;
    }

    void cleanup_stale_runtime_files() {
      std::error_code ec;
      const fs::path base = runtime_base_dir();
      const pid_t self_pid = getpid();

      // Remove legacy flat QML files written by older Sunbeam builds (0.2.0-beta.6).
      for (const auto &entry : fs::directory_iterator(base, ec)) {
        if (ec) {
          break;
        }
        const std::string name = entry.path().filename().string();
        if (entry.is_regular_file(ec) && name.rfind("sunbeam-cursor-fx-", 0) == 0 && name.ends_with(".qml")) {
          unlink(entry.path().c_str());
        }
      }

      // Remove stale per-load subdirectories belonging to this process or exited processes.
      ec.clear();
      const fs::path root_dir = script_root_dir();
      if (!fs::is_directory(root_dir, ec)) {
        return;
      }
      for (const auto &entry : fs::directory_iterator(root_dir, ec)) {
        if (ec) {
          break;
        }
        if (!entry.is_directory(ec)) {
          continue;
        }
        pid_t owner_pid = 0;
        if (!parse_run_dir_pid(entry.path().filename().string(), owner_pid)) {
          continue;
        }
        if (owner_pid == self_pid || (kill(owner_pid, 0) != 0 && errno == ESRCH)) {
          std::error_code rm_ec;
          fs::remove_all(entry.path(), rm_ec);
        }
      }
    }

    std::string write_temp_qml(runtime_state_t &st, const std::string &content) {
      std::error_code ec;
      const fs::path root_dir = script_root_dir();
      fs::create_directories(root_dir, ec);
      if (ec) {
        return {};
      }
      chmod(root_dir.c_str(), 0700);

      // Isolate each load in a fresh timestamped directory so Qt6 QQmlTypeLoader never hits
      // stale cached listings ("File name case mismatch" or reused URLs across execv restarts).
      const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count();
      const fs::path load_dir = root_dir / (
        "run-" + std::to_string(getpid()) + "-" + std::to_string(epoch_ms) + "-" + std::to_string(++st.load_seq)
      );
      fs::create_directory(load_dir, ec);
      if (ec) {
        return {};
      }
      chmod(load_dir.c_str(), 0700);

      const fs::path path = load_dir / "main.qml";
      if (!sunbeam::kwin_scripting::write_secure_file(path.string(), content.data(), content.size())) {
        fs::remove_all(load_dir, ec);
        return {};
      }

      const fs::path qsb_path = load_dir / "window_poof.frag.qsb";
      if (!sunbeam::kwin_scripting::write_secure_file(
            qsb_path.string(),
            sunbeam::cursor_fx::k_window_poof_frag_qsb,
            sunbeam::cursor_fx::k_window_poof_frag_qsb_size
          )) {
        fs::remove_all(load_dir, ec);
        return {};
      }

      return path.string();
    }

    GDBusConnection *ensure_dbus_conn(runtime_state_t &st) {
      if (st.dbus_conn) {
        return st.dbus_conn;
      }
      if (!has_graphical_session()) {
        return nullptr;
      }
      st.dbus_conn = sunbeam::dbus_host::session_connection("Sunbeam cursor FX");
      return st.dbus_conn;
    }

    void unload_current(runtime_state_t &st) {
      if (st.loaded_script_id >= 0 || !st.loaded.target_output.empty()) {
        if (st.dbus_conn) {
          if (st.loaded_script_id >= 0) {
            sunbeam::kwin_scripting::stop_script(st.dbus_conn, st.loaded_script_id);
          }
          sunbeam::kwin_scripting::unload_script(st.dbus_conn, KWIN_PLUGIN_NAME);
        }
        BOOST_LOG(info) << "Sunbeam cursor FX: unloaded KWin declarative script for output ["
                        << st.loaded.target_output << "]";
      }
      if (!st.loaded_script_path.empty()) {
        remove_script_bundle(st.loaded_script_path);
        st.loaded_script_path.clear();
      }
      st.loaded_script_id = -1;
      st.loaded = {};
    }

    void handle_dbus_method_call(
      GDBusConnection * /*conn*/,
      const gchar * /*sender*/,
      const gchar * /*object_path*/,
      const gchar * /*interface_name*/,
      const gchar *method_name,
      GVariant *parameters,
      GDBusMethodInvocation *invocation,
      gpointer /*user_data*/
    ) {
      if (std::string_view(method_name) != "ReportCursor") {
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", "{}"));
        return;
      }
      const gchar *screen = nullptr;
      gdouble x = 0.0, y = 0.0;
      gboolean edge_cross = FALSE;
      gdouble tx = 0.0, ty = 0.0, tw = 0.0, th = 0.0;
      gdouble dx = 0.0, dy = 0.0, dw = 0.0, dh = 0.0;
      g_variant_get(
        parameters,
        "(&sddbdddddddd)",
        &screen,
        &x,
        &y,
        &edge_cross,
        &tx,
        &ty,
        &tw,
        &th,
        &dx,
        &dy,
        &dw,
        &dh
      );

      sunbeam::dual_cursor::host_cursor_report_t report;
      report.screen_name = screen ? std::string_view(screen) : std::string_view {};
      report.pos = {x, y};
      report.was_edge_crossing_to_stream = (edge_cross != FALSE);
      report.target_rect = {tx, ty, tw, th};
      report.desktop_rect = {dx, dy, dw, dh};

      const auto snap = sunbeam::dual_cursor::report_host_cursor(report);

      std::string reply = "{}";
      if (snap.snap_to_desk) {
        reply = nlohmann::json {
          {"snap", "from_stream"},
          {"fromX", snap.from.x},
          {"fromY", snap.from.y},
          {"toX", snap.to.x},
          {"toY", snap.to.y},
        }.dump();
      }
      g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", reply.c_str()));
    }

    const GDBusInterfaceVTable k_dbus_vtable {
      handle_dbus_method_call,
      nullptr,
      nullptr,
      {nullptr},
    };

    void ensure_dbus_service(runtime_state_t &st) {
      if (!st.dbus_conn || st.dbus_reg) {
        return;
      }
      st.dbus_reg = sunbeam::dbus_host::register_object(
        DBUS_PATH,
        DBUS_INTROSPECTION_XML,
        &k_dbus_vtable,
        nullptr,
        nullptr,
        "Sunbeam cursor FX"
      );
    }

    void teardown_dbus_service(runtime_state_t &st) {
      sunbeam::dbus_host::unregister_object(st.dbus_reg);
    }

    void load_for_config(runtime_state_t &st, const desired_config_t &cfg) {
      GDBusConnection *conn = ensure_dbus_conn(st);
      if (!conn) {
        return;
      }
      ensure_dbus_service(st);

      unload_current(st);
      // Clear any stale instance left behind by a previous process.
      sunbeam::kwin_scripting::unload_script(conn, KWIN_PLUGIN_NAME);

      sunbeam::cursor_fx::qml_script_params_t params;
      params.target_output = cfg.target_output;
      params.style = cfg.style;
      params.window_style = cfg.window_style;
      params.window_density = sunbeam::cursor_fx::density_bucket_from_percent(cfg.window_density_percent);
      params.window_density_percent = sunbeam::cursor_fx::clamp_window_density_percent(cfg.window_density_percent);
      params.window_particle_size_percent = sunbeam::cursor_fx::clamp_window_particle_size_percent(cfg.window_particle_size_percent);
      params.cursor_enabled = cfg.cursor_enabled;
      params.window_enabled = cfg.window_enabled;
      params.dual_cursor_enabled = cfg.dual_cursor_enabled;
      params.dbus_service = st.dbus_reg.unique_bus_name;

      const std::string qml = sunbeam::cursor_fx::generate_kwin_qml_script(params);
      const std::string path = write_temp_qml(st, qml);
      if (path.empty()) {
        BOOST_LOG(warning) << "Sunbeam cursor FX: failed to write temporary QML script";
        return;
      }

      const int script_id = sunbeam::kwin_scripting::load_declarative_script(
        conn,
        path,
        KWIN_PLUGIN_NAME,
        "Sunbeam cursor FX"
      );
      if (script_id < 0) {
        remove_script_bundle(path);
        return;
      }

      if (!sunbeam::kwin_scripting::run_script(conn, script_id, "Sunbeam cursor FX")) {
        sunbeam::kwin_scripting::stop_script(conn, script_id);
        sunbeam::kwin_scripting::unload_script(conn, KWIN_PLUGIN_NAME);
        remove_script_bundle(path);
        return;
      }

      st.loaded_script_id = script_id;
      st.loaded_script_path = path;
      st.loaded = cfg;
      st.loaded.window_density_percent = params.window_density_percent;
      st.loaded.window_particle_size_percent = params.window_particle_size_percent;

      BOOST_LOG(info) << "Sunbeam cursor FX: loaded KWin declarative script for output ["
                      << cfg.target_output << "] style [" << sunbeam::cursor_fx::style_to_string(cfg.style)
                      << "] windowStyle [" << sunbeam::cursor_fx::window_style_to_string(cfg.window_style)
                      << "] density [" << params.window_density_percent << "%]"
                      << " size [" << params.window_particle_size_percent << "%]"
                      << " cursor [" << (cfg.cursor_enabled ? "ON" : "OFF")
                      << "] window [" << (cfg.window_enabled ? "ON" : "OFF")
                      << "] dualCursor [" << (cfg.dual_cursor_enabled ? "ON" : "OFF")
                      << "] from [" << path << "]";
    }

    void worker_loop() {
      auto &st = rt();
      cleanup_stale_runtime_files();
      for (;;) {
        bool want_stop = false;
        desired_config_t want {};
        {
          std::unique_lock lk {st.mutex};
          st.cv.wait(lk, [&st]() {
            return st.stop_requested || st.reconcile_dirty;
          });
          want_stop = st.stop_requested;
          st.reconcile_dirty = false;
          want = st.desired;
        }

        if (want_stop) {
          unload_current(st);
          break;
        }

        if (!want.should_be_active()) {
          unload_current(st);
        } else if (st.loaded_script_id < 0 || st.loaded != want) {
          load_for_config(st, want);
        }
      }

      teardown_dbus_service(st);
      sunbeam::dual_cursor::shutdown_transport();
      st.dbus_conn = nullptr;
    }
  }  // namespace

  void start(const desired_config_t &initial_config) {
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    if (st.running) {
      return;
    }
    st.desired = initial_config;
    st.stop_requested = false;
    st.reconcile_dirty = initial_config.should_be_active();
    st.running = true;
    st.worker = std::thread(worker_loop);
  }

  void stop() {
    auto &st = rt();
    std::thread to_join;
    {
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      st.stop_requested = true;
      to_join = std::move(st.worker);
      st.running = false;
    }
    st.cv.notify_all();
    if (to_join.joinable()) {
      to_join.join();
    }
  }

  void reconcile(const desired_config_t &config) {
    auto &st = rt();
    {
      std::lock_guard lg {st.mutex};
      st.desired = config;
      st.reconcile_dirty = true;
    }
    st.cv.notify_one();
  }
#else
  void start(const desired_config_t & /*initial_config*/) {}

  void stop() {}

  void reconcile(const desired_config_t & /*config*/) {}
#endif
}  // namespace sunbeam::cursor_fx_kwin
