/**
 * @file src/sunbeam_apps_icons.h
 * @brief Icon PNG materialization, poster framing, and bounded discovered-icon path/bytes cache.
 */
#pragma once

// standard includes
#include <cstddef>
#include <filesystem>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sunbeam::apps::icons {
  inline constexpr std::size_t k_default_max_cache_entries = 256;

  struct cached_icon_bytes_t {
    std::filesystem::path source_path;
    std::string bytes;
    std::string content_type;
  };

  /**
   * @brief Thread-safe bounded LRU/evict-oldest cache for discovered icon paths and rendered preview bytes.
   */
  class bounded_icon_cache_t {
  public:
    explicit bounded_icon_cache_t(std::size_t max_entries = k_default_max_cache_entries);

    std::size_t max_entries() const;
    std::size_t path_count() const;
    std::size_t bytes_count() const;

    void put_path(const std::string &key, const std::filesystem::path &path);
    void replace_paths(const std::vector<std::pair<std::string, std::filesystem::path>> &entries);
    std::optional<std::filesystem::path> get_path(std::string_view key);

    void put_bytes(
      const std::string &key,
      const std::filesystem::path &source_path,
      std::string bytes,
      std::string content_type
    );
    bool get_bytes(
      std::string_view key,
      const std::filesystem::path &expected_source_path,
      std::string &out_bytes,
      std::string &out_content_type
    );

    void clear();

  private:
    using path_list_t = std::list<std::pair<std::string, std::filesystem::path>>;
    using bytes_list_t = std::list<std::pair<std::string, cached_icon_bytes_t>>;

    std::size_t max_entries_;
    mutable std::mutex mutex_;
    path_list_t path_lru_;
    std::unordered_map<std::string, path_list_t::iterator> path_index_;
    bytes_list_t bytes_lru_;
    std::unordered_map<std::string, bytes_list_t::iterator> bytes_index_;
  };

  /**
   * @brief Global bounded cache backing /sunbeam-apps/discover and /sunbeam-apps/discover-icon.
   */
  bounded_icon_cache_t &global_icon_cache();

  /**
   * @brief Convert/copy an icon source image (.png, .jpg/.jpeg/.webp, .svg/.svgz) into a validated PNG inside covers_dir.
   */
  std::optional<std::filesystem::path> materialize_icon_to_png(
    const std::filesystem::path &src,
    const std::filesystem::path &covers_dir,
    std::string_view slug
  );

  /**
   * @brief Read raw image bytes (rasterizing SVG to PNG when needed) for a resolved icon path,
   *        using the bounded preview bytes cache when available.
   */
  bool read_icon_bytes_for_path(
    std::string_view key,
    const std::filesystem::path &src,
    std::string &out_bytes,
    std::string &out_content_type,
    bounded_icon_cache_t *cache = nullptr
  );
}  // namespace sunbeam::apps::icons
