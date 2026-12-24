/**
 * @file src/sunbeam_steam_manifest.cpp
 * @brief Shared Valve VDF (libraryfolders.vdf) and ACF (appmanifest_*.acf) parsing helpers.
 */

// local includes
#include "sunbeam_steam_manifest.h"

// standard includes
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace sunbeam::steam_manifest {
  namespace {
    std::string to_lower_copy(std::string_view s) {
      std::string out(s);
      std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return out;
    }

    void add_unique_dir(std::vector<fs::path> &out, std::set<std::string> &seen, const fs::path &p) {
      std::error_code ec;
      if (!fs::is_directory(p, ec)) {
        return;
      }
      const fs::path norm = fs::weakly_canonical(p, ec);
      const std::string key = ec ? p.string() : norm.string();
      if (seen.insert(key).second) {
        out.push_back(ec ? p : norm);
      }
    }

    std::optional<std::string> read_text_file(const fs::path &path) {
      std::ifstream in(path);
      if (!in) {
        return std::nullopt;
      }
      std::ostringstream ss;
      ss << in.rdbuf();
      return ss.str();
    }
  }  // namespace

  std::optional<std::pair<std::string, std::string>> parse_vdf_kv(std::string_view line) {
    auto read_quoted = [&](std::size_t &pos) -> std::optional<std::string> {
      while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) {
        ++pos;
      }
      if (pos >= line.size() || line[pos] != '"') {
        return std::nullopt;
      }
      ++pos;
      std::string out;
      while (pos < line.size()) {
        const char c = line[pos++];
        if (c == '\\' && pos < line.size()) {
          out.push_back(line[pos++]);
        } else if (c == '"') {
          return out;
        } else {
          out.push_back(c);
        }
      }
      return std::nullopt;
    };

    std::size_t pos = 0;
    auto k = read_quoted(pos);
    if (!k) {
      return std::nullopt;
    }
    auto v = read_quoted(pos);
    if (!v) {
      return std::nullopt;
    }
    return std::make_pair(std::move(*k), std::move(*v));
  }

  std::vector<fs::path> parse_library_folders_vdf(std::string_view content) {
    std::vector<fs::path> paths;
    std::size_t pos = 0;
    while (pos < content.size()) {
      const std::size_t nl = content.find('\n', pos);
      const std::string_view line = (nl == std::string_view::npos)
                                      ? content.substr(pos)
                                      : content.substr(pos, nl - pos);
      auto kv = parse_vdf_kv(line);
      if (kv && to_lower_copy(kv->first) == "path" && !kv->second.empty()) {
        paths.emplace_back(std::move(kv->second));
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    return paths;
  }

  std::optional<app_manifest_t> parse_app_manifest_acf(std::string_view content) {
    app_manifest_t manifest;
    std::size_t pos = 0;
    while (pos < content.size()) {
      const std::size_t nl = content.find('\n', pos);
      const std::string_view line = (nl == std::string_view::npos)
                                      ? content.substr(pos)
                                      : content.substr(pos, nl - pos);
      if (auto kv = parse_vdf_kv(line)) {
        const std::string key = to_lower_copy(kv->first);
        if (key == "appid" && manifest.appid.empty()) {
          manifest.appid = std::move(kv->second);
        } else if (key == "name" && manifest.name.empty()) {
          manifest.name = std::move(kv->second);
        } else if (key == "installdir" && manifest.install_dir.empty()) {
          manifest.install_dir = std::move(kv->second);
        }
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }

    if (manifest.appid.empty() && manifest.name.empty() && manifest.install_dir.empty()) {
      return std::nullopt;
    }
    return manifest;
  }

  std::optional<app_manifest_t> parse_app_manifest_acf_file(const fs::path &acf_path) {
    const auto text = read_text_file(acf_path);
    if (!text) {
      return std::nullopt;
    }
    return parse_app_manifest_acf(*text);
  }

  std::vector<fs::path> default_steam_roots() {
    std::vector<fs::path> dirs;
    std::set<std::string> seen;
    if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
      add_unique_dir(dirs, seen, fs::path(home) / ".local/share/Steam");
      add_unique_dir(dirs, seen, fs::path(home) / ".steam/steam");
    }
    return dirs;
  }

  std::vector<fs::path> find_steam_library_paths(const fs::path &steam_root) {
    std::vector<fs::path> libraries;
    std::set<std::string> seen_libs;
    add_unique_dir(libraries, seen_libs, steam_root);

    if (const auto vdf_text = read_text_file(steam_root / "steamapps" / "libraryfolders.vdf")) {
      for (const auto &p : parse_library_folders_vdf(*vdf_text)) {
        add_unique_dir(libraries, seen_libs, p);
      }
    }
    return libraries;
  }

  std::optional<app_manifest_t> resolve_app_manifest(
    std::string_view appid,
    const std::vector<fs::path> &steam_roots
  ) {
    if (appid.empty()) {
      return std::nullopt;
    }
    const auto roots = steam_roots.empty() ? default_steam_roots() : steam_roots;
    const std::string filename = "appmanifest_" + std::string(appid) + ".acf";
    for (const auto &steam_root : roots) {
      for (const auto &lib : find_steam_library_paths(steam_root)) {
        if (auto manifest = parse_app_manifest_acf_file(lib / "steamapps" / filename)) {
          if (!manifest->install_dir.empty() || !manifest->name.empty()) {
            return manifest;
          }
        }
      }
    }
    return std::nullopt;
  }
}  // namespace sunbeam::steam_manifest
