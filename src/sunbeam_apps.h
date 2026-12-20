/**
 * @file src/sunbeam_apps.h
 * @brief Paired-client host app management API (/sunbeam-apps) with Linux desktop/Steam discovery and icon extraction.
 */
#pragma once

// standard includes
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sunbeam::apps {
  struct discover_options_t {
    std::vector<std::filesystem::path> desktop_dirs;
    std::vector<std::filesystem::path> icon_dirs;
    std::vector<std::filesystem::path> steam_roots;
    bool include_presets = true;
  };

  enum class delete_status_t {
    ok,
    bad_request,
    not_found,
    conflict_running,
    error,
  };

  /**
   * @brief Convert/copy an icon source image (.png, .jpg/.jpeg/.webp, .svg/.svgz) into a validated PNG inside covers_dir.
   */
  std::optional<std::filesystem::path> materialize_icon_to_png(
    const std::filesystem::path &src,
    const std::filesystem::path &covers_dir,
    std::string_view slug
  );

  /**
   * @brief Serialize configured apps.json entries with indexes, normalized types, and running state for GET /sunbeam-apps.
   */
  std::string list_apps_json(const std::string &apps_file_path = "");

  /**
   * @brief Discover Steam games, XDG .desktop apps, and display-mode presets for GET /sunbeam-apps/discover.
   */
  std::string discover_apps_json(const discover_options_t &opts = {});

  /**
   * @brief Read raw image bytes (converting SVG to PNG when needed) for a previously discovered app key.
   */
  bool read_discovered_icon_bytes(
    std::string_view key,
    std::string &out_bytes,
    std::string &out_content_type
  );

  /**
   * @brief Create (index == -1) or update (index >= 0) an app entry in apps.json and reload proc live.
   *        When apps_file_path is empty, operates on config::stream.file_apps.
   */
  bool save_app_json(
    std::string_view body,
    std::string &out_json,
    std::string &out_error,
    const std::string &apps_file_path = "",
    bool do_refresh = true
  );

  /**
   * @brief Delete an app entry by index from apps.json.
   *        If the app is currently running and terminate_if_running is false, returns delete_status_t::conflict_running.
   */
  delete_status_t delete_app_by_index(
    int index,
    bool terminate_if_running,
    std::string &out_json,
    std::string &out_error,
    const std::string &apps_file_path = "",
    bool do_refresh = true
  );

#ifdef SUNSHINE_TESTS
  namespace testing {
    void clear_discover_cache();
  }  // namespace testing
#endif
}  // namespace sunbeam::apps
