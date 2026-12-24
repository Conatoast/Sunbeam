/**
 * @file src/sunbeam_window_placement.cpp
 * @brief Coordinator and KWin D-Bus runtime for routing launched non-Desktop app windows onto the stream monitor.
 */

// standard includes
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO) && defined(SUNSHINE_BUILD_KWIN)
  #include <gio/gio.h>
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_app_closer.h"
#include "sunbeam_dbus_host.h"
#include "sunbeam_kwin_scripting.h"
#include "sunbeam_proc_tree.h"
#include "sunbeam_window_kwin_scripts.h"
#include "sunbeam_window_matcher.h"
#include "sunbeam_window_placement.h"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace sunbeam::window_placement {
#if defined(__linux__) && defined(SUNBEAM_HAS_GIO) && defined(SUNSHINE_BUILD_KWIN)
  namespace {
    constexpr const char *KWIN_PLUGIN_NAME = "sunbeam_window_placement";

    constexpr const char *DBUS_INTROSPECTION_XML = R"XML(
<node>
  <interface name="dev.lizardbyte.sunbeam.WindowPlacement">
    <method name="EvaluateExisting">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="responseJson" direction="out"/>
    </method>
    <method name="ReportExistingResult">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="ack" direction="out"/>
    </method>
    <method name="EvaluateWindow">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="responseJson" direction="out"/>
    </method>
    <method name="EvaluateClose">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="responseJson" direction="out"/>
    </method>
    <method name="ReportCloseResult">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="ack" direction="out"/>
    </method>
  </interface>
</node>
)XML";

    struct runtime_state_t {
      std::mutex mutex;
      std::condition_variable scan_cv;

      sunbeam::dbus_host::registration_t dbus_reg;

      std::string active_scan_id;
      launch_spec_t active_spec;
      bool has_active_spec = false;

      bool scan_reported = false;
      int scan_moved_count = 0;
      int scan_already_count = 0;
      int scan_minimized_count = 0;

      int active_script_id = -1;
      std::string active_script_path;
      std::uint64_t scan_counter = 0;
    };

    runtime_state_t &rt() {
      static runtime_state_t state;
      return state;
    }

    std::string handle_evaluate_existing(const std::string &payload_json) {
      auto &st = rt();
      nlohmann::json out = {
        {"move", nlohmann::json::array()},
        {"alreadyOnTarget", nlohmann::json::array()},
        {"minimize", nlohmann::json::array()},
      };

      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (payload.is_discarded() || !payload.is_object()) {
        return out.dump();
      }
      const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
        ? payload["scanId"].get<std::string>()
        : "";

      launch_spec_t spec_copy;
      {
        std::lock_guard lg {st.mutex};
        if (!st.has_active_spec || scan_id != st.active_scan_id) {
          return out.dump();
        }
        spec_copy = st.active_spec;
      }

      if (!payload.contains("windows") || !payload["windows"].is_array()) {
        return out.dump();
      }

      std::vector<window_info_t> windows;
      std::vector<int> window_pids;
      windows.reserve(payload["windows"].size());
      for (const auto &wj : payload["windows"]) {
        window_info_t win = matcher::parse_window_info(wj);
        if (win.internal_id.empty()) {
          continue;
        }
        if (win.pid > 0) {
          window_pids.push_back(win.pid);
        }
        windows.push_back(std::move(win));
      }

      const proc_snapshot_t procs = sunbeam::proc_tree::shared_cache().snapshot_ancestors(window_pids);
      std::optional<proc_snapshot_t> full_procs;

      for (const auto &win : windows) {
        auto m = match_window(spec_copy, win, procs);
        if (!m.matched && matcher::may_match_steam_caption_fallback(spec_copy, win)) {
          if (!full_procs) {
            full_procs = sunbeam::proc_tree::capture_full_snapshot();
          }
          m = match_window(spec_copy, win, *full_procs);
        }
        if (!m.matched) {
          if (should_minimize_on_target(spec_copy, win, procs)) {
            BOOST_LOG(info) << "Sunbeam window placement: minimizing other window [" << win.caption
                            << "] class=[" << win.resource_class << "] pid=" << win.pid
                            << " on [" << win.output_name << "] before launch";
            out["minimize"].push_back(win.internal_id);
          }
          continue;
        }
        BOOST_LOG(info) << "Sunbeam window placement: matched existing window [" << win.caption
                        << "] class=[" << win.resource_class << "] pid=" << win.pid
                        << " on [" << win.output_name << "] (" << m.reason << ")";
        if (win.output_name == spec_copy.target_output) {
          out["alreadyOnTarget"].push_back(win.internal_id);
        } else {
          out["move"].push_back(win.internal_id);
        }
      }
      return out.dump();
    }

    std::string handle_report_existing(const std::string &payload_json) {
      auto &st = rt();
      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (!payload.is_discarded() && payload.is_object()) {
        const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
          ? payload["scanId"].get<std::string>()
          : "";
        const int moved = payload.contains("movedCount") && payload["movedCount"].is_number_integer()
          ? payload["movedCount"].get<int>()
          : 0;
        const int already = payload.contains("alreadyOnTargetCount") && payload["alreadyOnTargetCount"].is_number_integer()
          ? payload["alreadyOnTargetCount"].get<int>()
          : 0;
        const int minimized = payload.contains("minimizedCount") && payload["minimizedCount"].is_number_integer()
          ? payload["minimizedCount"].get<int>()
          : 0;
        {
          std::lock_guard lg {st.mutex};
          if (scan_id == st.active_scan_id) {
            st.scan_moved_count = moved;
            st.scan_already_count = already;
            st.scan_minimized_count = minimized;
            st.scan_reported = true;
          }
        }
        st.scan_cv.notify_all();
      }
      return "ok";
    }

    std::string handle_evaluate_window(const std::string &payload_json) {
      auto &st = rt();
      nlohmann::json out = {{"move", false}};

      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (payload.is_discarded() || !payload.is_object()) {
        return out.dump();
      }
      const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
        ? payload["scanId"].get<std::string>()
        : "";

      launch_spec_t spec_copy;
      {
        std::lock_guard lg {st.mutex};
        if (!st.has_active_spec || scan_id != st.active_scan_id) {
          return out.dump();
        }
        spec_copy = st.active_spec;
      }

      if (!payload.contains("window") || !payload["window"].is_object()) {
        return out.dump();
      }

      const window_info_t win = matcher::parse_window_info(payload["window"]);
      proc_snapshot_t procs;
      if (win.pid > 0) {
        sunbeam::proc_tree::shared_cache().collect_ancestors(win.pid, procs);
      }
      auto m = match_window(spec_copy, win, procs);
      if (!m.matched && matcher::may_match_steam_caption_fallback(spec_copy, win)) {
        m = match_window(spec_copy, win, sunbeam::proc_tree::capture_full_snapshot());
      }
      if (m.matched) {
        BOOST_LOG(info) << "Sunbeam window placement: matched new window [" << win.caption
                        << "] class=[" << win.resource_class << "] pid=" << win.pid
                        << " -> [" << spec_copy.target_output << "] (" << m.reason << ")";
        out["move"] = true;
      }
      return out.dump();
    }

    void on_dbus_method_call(
      GDBusConnection * /*conn*/,
      const gchar * /*sender*/,
      const gchar * /*object_path*/,
      const gchar * /*interface_name*/,
      const gchar *method_name,
      GVariant *parameters,
      GDBusMethodInvocation *invocation,
      gpointer /*user_data*/
    ) {
      const gchar *payload = nullptr;
      g_variant_get(parameters, "(&s)", &payload);
      const std::string payload_str = payload ? std::string(payload) : std::string {};

      std::string reply;
      if (std::string_view(method_name) == "EvaluateExisting") {
        reply = handle_evaluate_existing(payload_str);
      } else if (std::string_view(method_name) == "ReportExistingResult") {
        reply = handle_report_existing(payload_str);
      } else if (std::string_view(method_name) == "EvaluateWindow") {
        reply = handle_evaluate_window(payload_str);
      } else if (std::string_view(method_name) == "EvaluateClose") {
        reply = closer::handle_evaluate_close(payload_str);
      } else if (std::string_view(method_name) == "ReportCloseResult") {
        reply = closer::handle_report_close(payload_str);
      } else {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
        return;
      }
      g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", reply.c_str()));
    }

    const GDBusInterfaceVTable k_vtable = {
      on_dbus_method_call,
      nullptr,
      nullptr,
      {nullptr},
    };

    bool ensure_dbus_started(std::string &out_bus_name) {
      auto &st = rt();
      {
        std::lock_guard lg {st.mutex};
        if (st.dbus_reg) {
          out_bus_name = st.dbus_reg.unique_bus_name;
          return true;
        }
      }

      auto reg = sunbeam::dbus_host::register_object(
        detail::DBUS_PATH,
        DBUS_INTROSPECTION_XML,
        &k_vtable,
        nullptr,
        nullptr,
        "Sunbeam window placement"
      );
      if (!reg) {
        return false;
      }

      bool duplicate = false;
      {
        std::lock_guard lg {st.mutex};
        if (st.dbus_reg) {
          out_bus_name = st.dbus_reg.unique_bus_name;
          duplicate = true;
        } else {
          st.dbus_reg = std::move(reg);
          out_bus_name = st.dbus_reg.unique_bus_name;
        }
      }
      if (duplicate) {
        sunbeam::dbus_host::unregister_object(reg);
      }
      return true;
    }

    GDBusConnection *get_dbus_conn() {
      return sunbeam::dbus_host::session_connection("Sunbeam window placement");
    }
  }  // namespace

  namespace detail {
    std::optional<launch_spec_t> take_active_spec_and_stop() {
      std::optional<launch_spec_t> active;
      {
        auto &st = rt();
        std::lock_guard lg {st.mutex};
        if (st.has_active_spec) {
          active = st.active_spec;
        }
      }
      stop();
      return active;
    }

    bool ensure_dbus_host(std::string &out_bus_name, std::uint64_t &out_scan_seq) {
      if (!ensure_dbus_started(out_bus_name)) {
        return false;
      }
      auto &st = rt();
      std::lock_guard lg {st.mutex};
      ++st.scan_counter;
      out_scan_seq = st.scan_counter;
      return true;
    }
  }  // namespace detail

  existing_route_result_t prepare_and_route_existing(
    const proc::ctx_t &app,
    std::string_view target_output
  ) {
    existing_route_result_t result;
    if (is_desktop_app(app) || target_output.empty()) {
      return result;
    }
    if (const char *disabled = std::getenv("SUNBEAM_DISABLE_WINDOW_PLACEMENT"); disabled && std::string_view(disabled) == "1") {
      return result;
    }

    stop();

    launch_spec_t spec = build_launch_spec(app, target_output);
    if (spec.kind == app_kind_t::desktop) {
      return result;
    }

    std::string bus_name;
    if (!ensure_dbus_started(bus_name)) {
      return result;
    }

    auto &st = rt();
    std::string scan_id;
    {
      std::lock_guard lg {st.mutex};
      ++st.scan_counter;
      scan_id = std::to_string(st.scan_counter);
      st.active_scan_id = scan_id;
      st.active_spec = spec;
      st.has_active_spec = true;
      st.scan_reported = false;
      st.scan_moved_count = 0;
      st.scan_already_count = 0;
      st.scan_minimized_count = 0;
    }

    kwin_script_params_t params;
    params.dbus_service = bus_name;
    params.dbus_path = detail::DBUS_PATH;
    params.dbus_interface = detail::DBUS_INTERFACE;
    params.scan_id = scan_id;
    params.target_output = std::string(target_output);
    if (spec.kind == app_kind_t::steam_game && !spec.steam_appid.empty()) {
      params.fast_steam_class = "steam_app_" + spec.steam_appid;
    } else if (spec.kind == app_kind_t::flatpak) {
      params.fast_flatpak_id = spec.flatpak_id;
    } else if (spec.kind == app_kind_t::steam_big_picture) {
      params.fast_big_picture = true;
      params.watch_existing_transitions = true;
    }

    const std::string script_path = kwin_scripts::write_temp_script(generate_kwin_script(params));
    if (script_path.empty()) {
      BOOST_LOG(warning) << "Sunbeam window placement: failed to write KWin helper script";
      stop();
      return result;
    }

    GDBusConnection *conn = get_dbus_conn();
    sunbeam::kwin_scripting::unload_script(conn, KWIN_PLUGIN_NAME);
    const int script_id = sunbeam::kwin_scripting::load_script(conn, script_path, KWIN_PLUGIN_NAME, "Sunbeam window placement");
    if (script_id < 0) {
      std::error_code ec;
      fs::remove(script_path, ec);
      stop();
      return result;
    }

    {
      std::lock_guard lg {st.mutex};
      st.active_script_id = script_id;
      st.active_script_path = script_path;
    }

    if (!sunbeam::kwin_scripting::run_script(conn, script_id, "Sunbeam window placement")) {
      stop();
      return result;
    }

    result.active = true;
    {
      std::unique_lock lk {st.mutex};
      if (st.scan_cv.wait_for(lk, 500ms, [&]() {
            return st.scan_reported || st.active_scan_id != scan_id;
          })) {
        if (st.scan_reported && st.active_scan_id == scan_id) {
          result.moved_count = st.scan_moved_count;
          result.already_on_target_count = st.scan_already_count;
          result.minimized_count = st.scan_minimized_count;
        }
      }
    }

    BOOST_LOG(info) << "Sunbeam window placement: armed for [" << app.name << "] -> [" << target_output
                    << "] (existing moved=" << result.moved_count
                    << ", alreadyOnTarget=" << result.already_on_target_count
                    << ", minimized=" << result.minimized_count << ")";
    return result;
  }

  void register_spawned_pid(int pid) {
    if (pid <= 0) {
      return;
    }
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    if (!st.has_active_spec) {
      return;
    }
    auto &pids = st.active_spec.spawned_pids;
    if (std::find(pids.begin(), pids.end(), pid) == pids.end()) {
      pids.push_back(pid);
    }
  }

  void stop() {
    auto &st = rt();
    int script_id = -1;
    std::string script_path;
    GDBusConnection *conn = nullptr;
    bool has_dbus = false;
    {
      std::lock_guard lg {st.mutex};
      st.has_active_spec = false;
      st.active_scan_id.clear();
      st.active_spec = {};
      st.scan_reported = false;
      st.scan_moved_count = 0;
      st.scan_already_count = 0;
      st.scan_minimized_count = 0;
      script_id = st.active_script_id;
      st.active_script_id = -1;
      script_path = std::move(st.active_script_path);
      st.active_script_path.clear();
      has_dbus = static_cast<bool>(st.dbus_reg);
    }
    st.scan_cv.notify_all();
    sunbeam::proc_tree::shared_cache().prune();

    if (has_dbus && (!script_path.empty() || script_id >= 0)) {
      conn = get_dbus_conn();
    }

    if (conn) {
      if (script_id >= 0) {
        sunbeam::kwin_scripting::stop_script(conn, script_id);
      }
      if (!script_path.empty() || script_id >= 0) {
        sunbeam::kwin_scripting::unload_script(conn, KWIN_PLUGIN_NAME);
      }
    }
    if (!script_path.empty()) {
      std::error_code ec;
      fs::remove(script_path, ec);
    }
  }

  void shutdown() {
    stop();
    auto &st = rt();
    sunbeam::dbus_host::registration_t reg;
    {
      std::lock_guard lg {st.mutex};
      reg = std::move(st.dbus_reg);
      st.dbus_reg = {};
    }
    sunbeam::dbus_host::unregister_object(reg);
  }
#else
  existing_route_result_t prepare_and_route_existing(
    const proc::ctx_t & /*app*/,
    std::string_view /*target_output*/
  ) {
    return {};
  }

  void register_spawned_pid(int /*pid*/) {
  }

  void stop() {
  }

  void shutdown() {
  }
#endif
}  // namespace sunbeam::window_placement
