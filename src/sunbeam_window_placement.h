/**
 * @file src/sunbeam_window_placement.h
 * @brief Route launched non-Desktop app windows (and already-running instances) onto the stream monitor via KWin scripting.
 */
#pragma once

// standard includes
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// local includes
#include "process.h"

namespace sunbeam::window_placement {
  enum class app_kind_t {
    desktop,
    steam_game,
    steam_big_picture,
    flatpak,
    generic,
  };

  struct steam_lookup_options_t {
    std::vector<std::filesystem::path> steam_roots;
  };

  struct launch_spec_t {
    app_kind_t kind = app_kind_t::desktop;
    std::string app_name;
    std::string target_output;
    std::string steam_appid;
    std::string steam_install_dir;
    std::string steam_manifest_name;
    std::string flatpak_id;
    std::vector<std::string> exe_basenames;
    std::vector<std::string> exe_paths;
    std::vector<int> spawned_pids;
  };

  struct window_info_t {
    std::string internal_id;
    int pid = 0;
    std::string resource_class;
    std::string resource_name;
    std::string desktop_file_name;
    std::string caption;
    std::string output_name;
    bool normal_window = false;
    bool dialog = false;
    bool splash = false;
    bool full_screen = false;
    bool moveable_across_screens = true;
    bool excluded_type = false;
    bool minimized = false;
    bool minimizable = true;
  };

  struct proc_entry_t {
    int pid = 0;
    int ppid = 0;
    std::string exe;
    std::string cwd;
    std::string cmdline;
    std::string steam_app_id;
  };

  struct proc_snapshot_t {
    std::unordered_map<int, proc_entry_t> by_pid;
  };

  struct match_result_t {
    bool matched = false;
    std::string reason;
  };

  struct existing_route_result_t {
    bool active = false;
    int moved_count = 0;
    int already_on_target_count = 0;
    int minimized_count = 0;

    int matched_existing_count() const {
      return moved_count + already_on_target_count;
    }
  };

  struct kwin_script_params_t {
    std::string dbus_service;
    std::string dbus_path;
    std::string dbus_interface;
    std::string scan_id;
    std::string target_output;
    std::string fast_steam_class;
    std::string fast_flatpak_id;
    bool fast_big_picture = false;
    bool watch_existing_transitions = false;
  };

  struct close_kwin_script_params_t {
    std::string dbus_service;
    std::string dbus_path;
    std::string dbus_interface;
    std::string scan_id;
  };

  struct close_app_result_t {
    int windows_closed = 0;
    int pids_signaled = 0;
  };

  /**
   * @brief Return true for Desktop-only entries (no cmd and no detached commands).
   */
  bool is_desktop_app(const proc::ctx_t &app);

  /**
   * @brief Parse an app configuration into a window-matching launch specification.
   */
  launch_spec_t build_launch_spec(
    const proc::ctx_t &app,
    std::string_view target_output,
    const steam_lookup_options_t &opts = {}
  );

  /**
   * @brief Evaluate whether a window belongs to the app described by spec.
   */
  match_result_t match_window(
    const launch_spec_t &spec,
    const window_info_t &win,
    const proc_snapshot_t &procs
  );

  /**
   * @brief Return true when a non-matching window sitting on spec.target_output should be minimized
   *        before launching a non-Desktop app.
   */
  bool should_minimize_on_target(
    const launch_spec_t &spec,
    const window_info_t &win,
    const proc_snapshot_t &procs
  );

  /**
   * @brief Generate the KWin 6.8 JS script that scans existing windows and routes newly spawned ones.
   */
  std::string generate_kwin_script(const kwin_script_params_t &params);

  /**
   * @brief Generate a one-shot KWin JS script that asks the host which windows to close and calls closeWindow().
   */
  std::string generate_close_kwin_script(const close_kwin_script_params_t &params);

  /**
   * @brief Collect non-protected PIDs to SIGTERM when closing an app after window close requests.
   */
  std::vector<int> collect_close_target_pids(
    const launch_spec_t &spec,
    const std::vector<int> &matched_window_pids,
    const proc_snapshot_t &procs,
    int self_pid = 0
  );

  /**
   * @brief Close matching windows and remaining processes for a non-Desktop app without killing Steam or system services.
   */
  close_app_result_t close_app(const proc::ctx_t &app);

  /**
   * @brief Load the KWin placement script for app, route any already-running windows to target_output,
   *        and leave the script active to catch newly spawned windows for this launch.
   */
  existing_route_result_t prepare_and_route_existing(
    const proc::ctx_t &app,
    std::string_view target_output
  );

  /**
   * @brief Record a spawned child PID so descendant windows are matched accurately.
   */
  void register_spawned_pid(int pid);

  /**
   * @brief Unload the active KWin placement script and clear the current launch spec.
   */
  void stop();

  /**
   * @brief Stop placement and tear down any background D-Bus loop cleanly on process exit.
   */
  void shutdown();
}  // namespace sunbeam::window_placement
