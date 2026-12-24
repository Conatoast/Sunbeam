/**
 * @file src/sunbeam_apps_store.h
 * @brief Shared apps.json persistence, normalization, app-ID resolution, and cross-module file lock.
 */
#pragma once

// standard includes
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>

// lib includes
#include <nlohmann/json_fwd.hpp>

namespace sunbeam::apps {
  /**
   * @brief Shared mutex protecting concurrent reads/writes of Sunshine's apps.json file
   *        across both Sunbeam's /sunbeam-apps endpoints and upstream confighttp.cpp handlers.
   */
  std::mutex &apps_file_mutex();

  namespace store {
    /**
     * @brief Resolve an optional apps.json override path, falling back to config::stream.file_apps.
     */
    std::string resolve_apps_path(const std::string &apps_file_path);

    /**
     * @brief Parse a Sunshine string app ID into an integer, returning std::nullopt on failure.
     */
    std::optional<int> parse_app_id_int(const std::string &id_str);

    /**
     * @brief Look up the live runtime app ID from proc::proc by index/name.
     */
    std::optional<int> resolve_live_app_id(const std::string &name, std::size_t index);

    /**
     * @brief Normalize legacy stringified boolean/integer fields on an app JSON object for API reads.
     */
    void normalize_app_for_read(nlohmann::json &app);

    /**
     * @brief Strip null/empty optional fields and trim strings on an app JSON object before persisting.
     */
    void normalize_app_for_write(nlohmann::json &app);

    /**
     * @brief Load and parse apps.json while the caller holds @ref apps_file_mutex().
     */
    nlohmann::json load_apps_tree_locked(const std::string &path);

    /**
     * @brief Write apps.json atomically (creating parent directories if needed) while holding @ref apps_file_mutex().
     */
    void save_apps_tree_locked(const std::string &path, const nlohmann::json &tree);

    /**
     * @brief Sort an apps JSON array lexicographically by the "name" field (matching confighttp.cpp).
     */
    void sort_apps_by_name(nlohmann::json &apps);
  }  // namespace store
}  // namespace sunbeam::apps
