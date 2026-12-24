/**
 * @file src/sunbeam_app_closer.cpp
 * @brief Graceful closing and process-tree termination for non-Desktop host apps on stream quit.
 */

// standard includes
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef __linux__
  #include <signal.h>
  #include <unistd.h>
  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif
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

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace sunbeam::window_placement {
  namespace closer {
    bool is_protected_close_process(const proc_entry_t &entry) {
      if (matcher::is_steam_process_entry(entry)) {
        return true;
      }
      static const std::unordered_set<std::string_view> kProtectedBasenames = {
        "kwin_wayland",
        "kwin_x11",
        "plasmashell",
        "systemd",
        "dbus-daemon",
        "dbus-broker",
        "pipewire",
        "wireplumber",
        "sunshine",
        "sunbeam",
        "xwayland",
        "sddm",
      };
      if (!entry.exe.empty() && kProtectedBasenames.count(matcher::basename_lower(entry.exe)) > 0) {
        return true;
      }
      const std::string cmd_base = matcher::first_cmdline_token_basename_lower(entry.cmdline);
      if (!cmd_base.empty() && kProtectedBasenames.count(cmd_base) > 0) {
        return true;
      }
      return false;
    }

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO) && defined(SUNSHINE_BUILD_KWIN)
    namespace {
      constexpr const char *KWIN_CLOSE_PLUGIN_NAME = "sunbeam_window_close";

      struct close_runtime_state_t {
        std::mutex mutex;
        std::condition_variable close_cv;
        std::string active_close_scan_id;
        launch_spec_t active_close_spec;
        bool has_active_close_spec = false;
        bool close_reported = false;
        int close_window_count = 0;
        std::vector<int> close_matched_pids;
      };

      close_runtime_state_t &close_rt() {
        static close_runtime_state_t instance;
        return instance;
      }
    }  // namespace

    std::string handle_evaluate_close(const std::string &payload_json) {
      auto &st = close_rt();
      nlohmann::json out = {{"close", nlohmann::json::array()}};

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
        if (!st.has_active_close_spec || scan_id != st.active_close_scan_id) {
          return out.dump();
        }
        spec_copy = st.active_close_spec;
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

      std::vector<int> matched_pids;
      for (const auto &win : windows) {
        auto m = match_window(spec_copy, win, procs);
        if (!m.matched && matcher::may_match_steam_caption_fallback(spec_copy, win)) {
          if (!full_procs) {
            full_procs = sunbeam::proc_tree::capture_full_snapshot();
          }
          m = match_window(spec_copy, win, *full_procs);
        }
        if (!m.matched) {
          continue;
        }
        BOOST_LOG(info) << "Sunbeam close app: matched window [" << win.caption
                        << "] class=[" << win.resource_class << "] pid=" << win.pid
                        << " (" << m.reason << ")";
        out["close"].push_back(win.internal_id);
        if (win.pid > 0) {
          matched_pids.push_back(win.pid);
        }
      }

      if (!matched_pids.empty()) {
        std::lock_guard lg {st.mutex};
        if (st.has_active_close_spec && scan_id == st.active_close_scan_id) {
          st.close_matched_pids.insert(st.close_matched_pids.end(), matched_pids.begin(), matched_pids.end());
        }
      }
      return out.dump();
    }

    std::string handle_report_close(const std::string &payload_json) {
      auto &st = close_rt();
      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (!payload.is_discarded() && payload.is_object()) {
        const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
          ? payload["scanId"].get<std::string>()
          : "";
        const int closed = payload.contains("closedCount") && payload["closedCount"].is_number_integer()
          ? payload["closedCount"].get<int>()
          : 0;
        {
          std::lock_guard lg {st.mutex};
          if (scan_id == st.active_close_scan_id) {
            st.close_window_count = closed;
            st.close_reported = true;
          }
        }
        st.close_cv.notify_all();
      }
      return "ok";
    }
#endif
  }  // namespace closer

  std::vector<int> collect_close_target_pids(
    const launch_spec_t &spec,
    const std::vector<int> &matched_window_pids,
    const proc_snapshot_t &procs,
    int self_pid
  ) {
    if (spec.kind == app_kind_t::desktop || spec.kind == app_kind_t::steam_big_picture) {
      return {};
    }

    std::vector<int> result;
    std::unordered_set<int> seen;
    auto try_add_pid = [&](int pid) {
      if (pid <= 1 || (self_pid > 0 && pid == self_pid)) {
        return;
      }
      if (auto it = procs.by_pid.find(pid); it != procs.by_pid.end()) {
        if (closer::is_protected_close_process(it->second)) {
          return;
        }
      }
      if (seen.insert(pid).second) {
        result.push_back(pid);
      }
    };

    for (int pid : matched_window_pids) {
      try_add_pid(pid);
    }

    switch (spec.kind) {
      case app_kind_t::desktop:
      case app_kind_t::steam_big_picture:
        break;

      case app_kind_t::steam_game:
        {
          const std::string install_dir_lower = matcher::to_lower_copy(spec.steam_install_dir);
          for (const auto &[pid, entry] : procs.by_pid) {
            if (closer::is_protected_close_process(entry)) {
              continue;
            }
            const bool matches_appid = !spec.steam_appid.empty() &&
              (entry.steam_app_id == spec.steam_appid || matcher::contains_appid_token(entry.cmdline, spec.steam_appid));
            const bool matches_install_dir = !install_dir_lower.empty() &&
              (matcher::contains_install_dir(entry.cmdline, install_dir_lower) ||
               matcher::contains_install_dir(entry.exe, install_dir_lower) ||
               matcher::contains_install_dir(entry.cwd, install_dir_lower));
            const bool matches_spawned = !spec.spawned_pids.empty() &&
              sunbeam::proc_tree::has_ancestor_matching(pid, procs, [&](const proc_entry_t &e) {
                return matcher::is_spawned_pid(spec, e.pid) && !matcher::is_steam_process_entry(e);
              });
            if (matches_appid || matches_install_dir || matches_spawned) {
              try_add_pid(pid);
            }
          }
          break;
        }

      case app_kind_t::flatpak:
        {
          const std::string lower_fp = matcher::to_lower_copy(spec.flatpak_id);
          for (const auto &[pid, entry] : procs.by_pid) {
            if (closer::is_protected_close_process(entry)) {
              continue;
            }
            const bool matches_fp = !lower_fp.empty() && matcher::to_lower_copy(entry.cmdline).find(lower_fp) != std::string::npos;
            const bool matches_spawned = !spec.spawned_pids.empty() &&
              sunbeam::proc_tree::has_ancestor_matching(pid, procs, [&](const proc_entry_t &e) {
                return matcher::is_spawned_pid(spec, e.pid);
              });
            if (matches_fp || matches_spawned) {
              try_add_pid(pid);
            }
          }
          break;
        }

      case app_kind_t::generic:
        {
          if (!spec.spawned_pids.empty()) {
            for (const auto &[pid, entry] : procs.by_pid) {
              if (closer::is_protected_close_process(entry)) {
                continue;
              }
              if (matcher::is_spawned_pid(spec, pid) ||
                  sunbeam::proc_tree::has_ancestor_matching(pid, procs, [&](const proc_entry_t &e) {
                    return matcher::is_spawned_pid(spec, e.pid);
                  })) {
                try_add_pid(pid);
              }
            }
          }
          break;
        }
    }

    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  }

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO) && defined(SUNSHINE_BUILD_KWIN)
  close_app_result_t close_app(const proc::ctx_t &app) {
    close_app_result_t result;
    if (is_desktop_app(app)) {
      return result;
    }
    if (const char *disabled = std::getenv("SUNBEAM_DISABLE_WINDOW_PLACEMENT"); disabled && std::string_view(disabled) == "1") {
      return result;
    }

    // Grab any active placement spec and unload the placement script first so it doesn't fight closing.
    launch_spec_t spec;
    if (auto active = detail::take_active_spec_and_stop()) {
      spec = std::move(*active);
    } else {
      spec = build_launch_spec(app, "");
    }

    if (spec.kind == app_kind_t::desktop) {
      return result;
    }

    auto &st = closer::close_rt();
    std::vector<int> matched_pids;
    std::string bus_name;
    std::uint64_t scan_seq = 0;
    if (detail::ensure_dbus_host(bus_name, scan_seq)) {
      const std::string scan_id = "close-" + std::to_string(scan_seq);
      {
        std::lock_guard lg {st.mutex};
        st.active_close_scan_id = scan_id;
        st.active_close_spec = spec;
        st.has_active_close_spec = true;
        st.close_reported = false;
        st.close_window_count = 0;
        st.close_matched_pids.clear();
      }

      close_kwin_script_params_t params;
      params.dbus_service = bus_name;
      params.dbus_path = detail::DBUS_PATH;
      params.dbus_interface = detail::DBUS_INTERFACE;
      params.scan_id = scan_id;

      const std::string script_path = kwin_scripts::write_temp_script(generate_close_kwin_script(params), "sunbeam-window-close-");
      GDBusConnection *conn = sunbeam::dbus_host::session_connection("Sunbeam window placement");
      int script_id = -1;
      if (!script_path.empty() && conn) {
        sunbeam::kwin_scripting::unload_script(conn, closer::KWIN_CLOSE_PLUGIN_NAME);
        script_id = sunbeam::kwin_scripting::load_script(conn, script_path, closer::KWIN_CLOSE_PLUGIN_NAME, "Sunbeam window placement");
        if (script_id >= 0 && sunbeam::kwin_scripting::run_script(conn, script_id, "Sunbeam window placement")) {
          std::unique_lock lk {st.mutex};
          st.close_cv.wait_for(lk, 1000ms, [&]() {
            return st.close_reported || st.active_close_scan_id != scan_id;
          });
          if (st.close_reported && st.active_close_scan_id == scan_id) {
            result.windows_closed = st.close_window_count;
            matched_pids = st.close_matched_pids;
          }
        }
      }

      {
        std::lock_guard lg {st.mutex};
        if (st.active_close_scan_id == scan_id) {
          st.has_active_close_spec = false;
          st.active_close_scan_id.clear();
          st.active_close_spec = {};
          st.close_reported = false;
          st.close_window_count = 0;
          st.close_matched_pids.clear();
        }
      }
      if (conn) {
        if (script_id >= 0) {
          sunbeam::kwin_scripting::stop_script(conn, script_id);
        }
        sunbeam::kwin_scripting::unload_script(conn, closer::KWIN_CLOSE_PLUGIN_NAME);
      }
      if (!script_path.empty()) {
        std::error_code ec;
        fs::remove(script_path, ec);
      }
    }

    if (spec.kind != app_kind_t::steam_big_picture) {
      const int self_pid = static_cast<int>(getpid());
      const std::vector<int> target_pids = collect_close_target_pids(
        spec,
        matched_pids,
        sunbeam::proc_tree::capture_full_snapshot(),
        self_pid
      );
      auto any_alive = [](const std::vector<int> &pids) {
        for (int pid : pids) {
          if (pid > 1 && kill(pid, 0) == 0) {
            return true;
          }
        }
        return false;
      };

      if (result.windows_closed > 0 && !target_pids.empty()) {
        const auto deadline = std::chrono::steady_clock::now() + 2000ms;
        while (std::chrono::steady_clock::now() < deadline && any_alive(target_pids)) {
          std::this_thread::sleep_for(100ms);
        }
      }

      const std::vector<int> remaining = collect_close_target_pids(
        spec,
        matched_pids,
        sunbeam::proc_tree::capture_full_snapshot(),
        self_pid
      );
      std::vector<int> signaled;
      for (int pid : remaining) {
        if (pid > 1 && kill(pid, SIGTERM) == 0) {
          ++result.pids_signaled;
          signaled.push_back(pid);
          BOOST_LOG(info) << "Sunbeam close app: sent SIGTERM to pid=" << pid;
        }
      }

      if (!signaled.empty()) {
        const auto deadline = std::chrono::steady_clock::now() + 1000ms;
        while (std::chrono::steady_clock::now() < deadline && any_alive(signaled)) {
          std::this_thread::sleep_for(100ms);
        }
      }
    }

    BOOST_LOG(info) << "Sunbeam close app: [" << app.name << "] windows_closed=" << result.windows_closed
                    << " pids_signaled=" << result.pids_signaled;
    return result;
  }
#else
  close_app_result_t close_app(const proc::ctx_t & /*app*/) {
    return {};
  }
#endif
}  // namespace sunbeam::window_placement
