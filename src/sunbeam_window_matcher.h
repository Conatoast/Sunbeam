/**
 * @file src/sunbeam_window_matcher.h
 * @brief App launch spec resolution, window matching predicates, and JSON window deserialization.
 */
#pragma once

// standard includes
#include <string>
#include <string_view>

// lib includes
#include <nlohmann/json_fwd.hpp>

// local includes
#include "sunbeam_window_placement.h"

namespace sunbeam::window_placement::matcher {
  std::string to_lower_copy(std::string_view s);
  std::string basename_lower(std::string_view token);
  std::string first_cmdline_token_basename_lower(std::string_view cmdline);
  bool contains_appid_token(std::string_view cmdline, std::string_view appid);
  bool contains_install_dir(std::string_view haystack, std::string_view install_dir_lower);
  bool is_spawned_pid(const launch_spec_t &spec, int pid);
  bool is_steam_process_entry(const proc_entry_t &entry);

  /**
   * @brief Return true when a Steam game window with pid > 0 could match via the caption fallback
   *        if a full /proc scan confirms the game process is running.
   */
  bool may_match_steam_caption_fallback(const launch_spec_t &spec, const window_info_t &win);

  /**
   * @brief Deserialize a KWin script window metadata JSON object into window_info_t.
   */
  window_info_t parse_window_info(const nlohmann::json &j);
}  // namespace sunbeam::window_placement::matcher
