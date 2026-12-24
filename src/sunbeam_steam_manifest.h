/**
 * @file src/sunbeam_steam_manifest.h
 * @brief Shared Valve VDF (libraryfolders.vdf) and ACF (appmanifest_*.acf) parsing helpers.
 */
#pragma once

// standard includes
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sunbeam::steam_manifest {
  struct app_manifest_t {
    std::string appid;
    std::string name;
    std::string install_dir;
  };

  /**
   * @brief Parse a single Valve VDF/ACF quoted "key" "value" line (with backslash escape handling).
   */
  std::optional<std::pair<std::string, std::string>> parse_vdf_kv(std::string_view line);

  /**
   * @brief Parse all `"path" "<dir>"` library folder entries from libraryfolders.vdf text.
   */
  std::vector<std::filesystem::path> parse_library_folders_vdf(std::string_view content);

  /**
   * @brief Parse appid, name, and installdir fields from appmanifest_<appid>.acf text.
   *
   * @return Populated app_manifest_t when at least one known field is found, or std::nullopt.
   */
  std::optional<app_manifest_t> parse_app_manifest_acf(std::string_view content);

  /**
   * @brief Read and parse an appmanifest_<appid>.acf file from disk.
   */
  std::optional<app_manifest_t> parse_app_manifest_acf_file(const std::filesystem::path &acf_path);

  /**
   * @brief Discover default existing Steam root directories for the current user ($HOME/.local/share/Steam, $HOME/.steam/steam).
   */
  std::vector<std::filesystem::path> default_steam_roots();

  /**
   * @brief Collect unique existing Steam library directories for a given steam_root (including steam_root itself and libraryfolders.vdf paths).
   */
  std::vector<std::filesystem::path> find_steam_library_paths(const std::filesystem::path &steam_root);

  /**
   * @brief Resolve appmanifest_<appid>.acf across steam_roots (or default_steam_roots() when empty).
   */
  std::optional<app_manifest_t> resolve_app_manifest(
    std::string_view appid,
    const std::vector<std::filesystem::path> &steam_roots = {}
  );
}  // namespace sunbeam::steam_manifest
