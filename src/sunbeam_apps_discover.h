/**
 * @file src/sunbeam_apps_discover.h
 * @brief Steam game discovery, XDG .desktop entry discovery, and display-mode presets.
 */
#pragma once

// standard includes
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "sunbeam_apps.h"

namespace sunbeam::apps::discover {
  struct discovered_entry_t {
    std::string key;
    std::string category;
    std::string name;
    std::string source;
    std::string launch_mode;
    std::vector<std::string> detached;
    std::string image_path;
    bool sunbeam_isolated = false;
    nlohmann::json prep_cmd = nlohmann::json::array();
    std::optional<std::filesystem::path> icon_source;
  };

  /**
   * @brief Default Linux XDG .desktop application directories.
   */
  std::vector<std::filesystem::path> default_desktop_dirs();

  /**
   * @brief Default Linux XDG icon theme and pixmap directories.
   */
  std::vector<std::filesystem::path> default_icon_dirs();

  /**
   * @brief Discover Steam games, XDG .desktop apps, and display-mode presets sorted by category and name.
   */
  void discover_apps(
    const discover_options_t &opts,
    std::vector<discovered_entry_t> &out_items,
    std::vector<std::pair<std::string, std::filesystem::path>> &out_icons
  );
}  // namespace sunbeam::apps::discover
