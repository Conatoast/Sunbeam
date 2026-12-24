/**
 * @file src/sunbeam_apps_discover.cpp
 * @brief Steam game discovery, XDG .desktop entry discovery, and display-mode presets.
 */

// standard includes
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "sunbeam_apps_discover.h"
#include "sunbeam_steam_manifest.h"
#include "sunbeam_string_utils.h"

namespace fs = std::filesystem;

namespace sunbeam::apps::discover {
  namespace {
    std::optional<std::string> get_home_dir() {
      const char *home = std::getenv("HOME");
      if (home && home[0] != '\0') {
        return std::string(home);
      }
      return std::nullopt;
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

    bool is_steam_runtime_or_tool(std::string_view name) {
      const std::string lower = sunbeam::string_utils::to_lower_ascii(name);
      return lower.rfind("proton ", 0) == 0 ||
             lower.rfind("proton-", 0) == 0 ||
             lower.find("proton experimental") != std::string::npos ||
             lower.find("proton hotfix") != std::string::npos ||
             lower.find("steam linux runtime") != std::string::npos ||
             lower.find("steamworks common redistributables") != std::string::npos;
    }

    std::optional<fs::path> find_steam_icon(const fs::path &steam_root, std::string_view appid) {
      const fs::path cache_root = steam_root / "appcache" / "librarycache";
      std::error_code ec;
      if (!fs::is_directory(cache_root, ec)) {
        return std::nullopt;
      }

      const fs::path app_dir = cache_root / appid;
      const std::vector<std::string> preferred_names = {
        "library_600x900.jpg",
        "library_600x900.png",
        "library_capsule.jpg",
        "library_capsule.png",
        "header.jpg",
        "header.png",
      };

      if (fs::is_directory(app_dir, ec)) {
        for (const auto &fname : preferred_names) {
          fs::path candidate = app_dir / fname;
          if (fs::is_regular_file(candidate, ec)) {
            return candidate;
          }
        }
        // Newer Steam hashes sometimes nest artwork one directory deeper under <appid>/<hash>/
        for (const auto &entry : fs::directory_iterator(app_dir, fs::directory_options::skip_permission_denied, ec)) {
          if (entry.is_directory(ec)) {
            for (const auto &fname : preferred_names) {
              fs::path candidate = entry.path() / fname;
              if (fs::is_regular_file(candidate, ec)) {
                return candidate;
              }
            }
          }
        }
      }

      // Legacy flat filenames in librarycache/
      for (const std::string suffix : {
             "_library_600x900.jpg",
             "_library_capsule.jpg",
             "_header.jpg",
             "_library_600x900.png",
             "_header.png",
           }) {
        fs::path candidate = cache_root / (std::string(appid) + suffix);
        if (fs::is_regular_file(candidate, ec)) {
          return candidate;
        }
      }

      fs::path logo = app_dir / "logo.png";
      if (fs::is_regular_file(logo, ec)) {
        return logo;
      }

      return std::nullopt;
    }

    std::string strip_desktop_exec_codes(std::string_view exec_raw) {
      std::string out;
      out.reserve(exec_raw.size());
      for (std::size_t i = 0; i < exec_raw.size(); ++i) {
        if (exec_raw[i] == '%' && i + 1 < exec_raw.size()) {
          const char next = exec_raw[i + 1];
          if (next == '%') {
            out.push_back('%');
            ++i;
            continue;
          }
          if (std::string_view("fFuUickdDnNvm").find(next) != std::string_view::npos) {
            ++i;
            continue;
          }
        }
        out.push_back(exec_raw[i]);
      }
      // Collapse repeated spaces introduced by removed field codes
      std::string collapsed;
      bool prev_space = false;
      for (char c : out) {
        if (std::isspace(static_cast<unsigned char>(c))) {
          if (!prev_space) {
            collapsed.push_back(' ');
            prev_space = true;
          }
        } else {
          collapsed.push_back(c);
          prev_space = false;
        }
      }
      return sunbeam::string_utils::trim_ascii(collapsed);
    }

    std::optional<fs::path> resolve_xdg_icon(const std::string &icon_name, const std::vector<fs::path> &icon_dirs) {
      if (icon_name.empty()) {
        return std::nullopt;
      }
      std::error_code ec;
      fs::path maybe_abs(icon_name);
      if (maybe_abs.is_absolute() && fs::is_regular_file(maybe_abs, ec)) {
        return maybe_abs;
      }

      static const std::vector<std::string> themes = {"hicolor", "breeze", "Adwaita", "Papirus"};
      static const std::vector<std::string> sizes = {
        "512x512",
        "256x256",
        "192x192",
        "128x128",
        "96x96",
        "64x64",
        "48x48",
      };

      for (const auto &base : icon_dirs) {
        // Direct match for pixmaps/
        if (base.filename() == "pixmaps") {
          for (const char *ext : {".png", ".svg", ".jpg"}) {
            fs::path p = base / (icon_name + ext);
            if (fs::is_regular_file(p, ec)) {
              return p;
            }
          }
          fs::path exact = base / icon_name;
          if (fs::is_regular_file(exact, ec)) {
            return exact;
          }
          continue;
        }

        for (const auto &theme : themes) {
          fs::path theme_dir = base / theme;
          if (!fs::is_directory(theme_dir, ec)) {
            continue;
          }
          for (const auto &sz : sizes) {
            fs::path p = theme_dir / sz / "apps" / (icon_name + ".png");
            if (fs::is_regular_file(p, ec)) {
              return p;
            }
          }
          fs::path svg = theme_dir / "scalable" / "apps" / (icon_name + ".svg");
          if (fs::is_regular_file(svg, ec)) {
            return svg;
          }
        }
      }

      return std::nullopt;
    }

    void discover_steam_apps(
      const std::vector<fs::path> &steam_roots,
      std::vector<discovered_entry_t> &out_items
    ) {
      std::set<std::string> seen_appids;

      for (const auto &steam_root : steam_roots) {
        const auto libraries = sunbeam::steam_manifest::find_steam_library_paths(steam_root);

        for (const auto &lib : libraries) {
          fs::path steamapps = lib / "steamapps";
          std::error_code ec;
          if (!fs::is_directory(steamapps, ec)) {
            continue;
          }
          for (const auto &entry : fs::directory_iterator(steamapps, fs::directory_options::skip_permission_denied, ec)) {
            if (!entry.is_regular_file(ec)) {
              continue;
            }
            const std::string fname = entry.path().filename().string();
            if (fname.rfind("appmanifest_", 0) != 0 || entry.path().extension() != ".acf") {
              continue;
            }
            const auto manifest = sunbeam::steam_manifest::parse_app_manifest_acf_file(entry.path());
            if (!manifest) {
              continue;
            }
            const std::string &appid = manifest->appid;
            const std::string &name = manifest->name;
            if (appid.empty() || name.empty() || is_steam_runtime_or_tool(name)) {
              continue;
            }
            if (!seen_appids.insert(appid).second) {
              continue;
            }

            discovered_entry_t item;
            item.key = "steam:" + appid;
            item.category = "steam";
            item.name = name;
            item.source = "Steam";
            item.launch_mode = "detached";
            item.detached = {"setsid steam steam://rungameid/" + appid};
            item.icon_source = find_steam_icon(steam_root, appid);
            if (!item.icon_source) {
              // Also check if library itself hosts appcache
              item.icon_source = find_steam_icon(lib, appid);
            }
            out_items.push_back(std::move(item));
          }
        }
      }
    }

    void discover_desktop_apps(
      const std::vector<fs::path> &desktop_dirs,
      const std::vector<fs::path> &icon_dirs,
      std::vector<discovered_entry_t> &out_items
    ) {
      std::set<std::string> seen_stems;
      std::error_code ec;

      for (const auto &dir : desktop_dirs) {
        if (!fs::is_directory(dir, ec)) {
          continue;
        }
        for (const auto &entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
          if (!entry.is_regular_file(ec) || entry.path().extension() != ".desktop") {
            continue;
          }
          const std::string stem = entry.path().stem().string();
          if (!seen_stems.insert(stem).second) {
            continue;
          }

          std::ifstream in(entry.path());
          if (!in) {
            continue;
          }

          bool in_main = false;
          std::string type;
          std::string name;
          std::string exec;
          std::string icon;
          bool no_display = false;
          bool hidden = false;

          std::string line;
          while (std::getline(in, line)) {
            const std::string trimmed = sunbeam::string_utils::trim_ascii(line);
            if (trimmed.empty() || trimmed[0] == '#') {
              continue;
            }
            if (trimmed.front() == '[' && trimmed.back() == ']') {
              if (in_main) {
                break;  // stop at next section after [Desktop Entry]
              }
              in_main = (trimmed == "[Desktop Entry]");
              continue;
            }
            if (!in_main) {
              continue;
            }
            const auto eq = trimmed.find('=');
            if (eq == std::string::npos) {
              continue;
            }
            const std::string key = sunbeam::string_utils::trim_ascii(trimmed.substr(0, eq));
            const std::string val = sunbeam::string_utils::trim_ascii(trimmed.substr(eq + 1));
            if (key == "Type") {
              type = val;
            } else if (key == "Name" && name.empty()) {
              name = val;
            } else if (key == "Exec" && exec.empty()) {
              exec = val;
            } else if (key == "Icon" && icon.empty()) {
              icon = val;
            } else if (key == "NoDisplay") {
              no_display = sunbeam::string_utils::equals_ignore_case_ascii(val, "true");
            } else if (key == "Hidden") {
              hidden = sunbeam::string_utils::equals_ignore_case_ascii(val, "true");
            }
          }

          if (type != "Application" || no_display || hidden || name.empty() || exec.empty()) {
            continue;
          }

          std::string clean_exec = strip_desktop_exec_codes(exec);
          if (clean_exec.empty()) {
            continue;
          }
          if (clean_exec.rfind("setsid ", 0) != 0) {
            clean_exec = "setsid " + clean_exec;
          }

          discovered_entry_t item;
          item.key = "desktop:" + stem;
          item.category = "desktop";
          item.name = name;
          item.source = entry.path().filename().string();
          item.launch_mode = "detached";
          item.detached = {clean_exec};
          item.icon_source = resolve_xdg_icon(icon, icon_dirs);
          out_items.push_back(std::move(item));
        }
      }
    }

    void add_presets(std::vector<discovered_entry_t> &out_items) {
      discovered_entry_t display_mode;
      display_mode.key = "preset:display-mode";
      display_mode.category = "preset";
      display_mode.name = "Display Mode Desktop";
      display_mode.source = "Template · xrandr do/undo";
      display_mode.launch_mode = "desktop";
      display_mode.image_path = "desktop.png";
      display_mode.prep_cmd = nlohmann::json::array({
        {
          {"do", "xrandr --output HDMI-1 --mode 1920x1080"},
          {"undo", "xrandr --output HDMI-1 --mode 1920x1200"},
        },
      });
      out_items.push_back(std::move(display_mode));

      discovered_entry_t isolated;
      isolated.key = "preset:isolated-desktop";
      isolated.category = "preset";
      isolated.name = "Isolated Desktop";
      isolated.source = "Template · Independent co-op desktop";
      isolated.launch_mode = "desktop";
      isolated.image_path = "desktop.png";
      isolated.sunbeam_isolated = true;
      out_items.push_back(std::move(isolated));

      discovered_entry_t blank;
      blank.key = "preset:blank-desktop";
      blank.category = "preset";
      blank.name = "Blank Desktop";
      blank.source = "Template · Desktop only";
      blank.launch_mode = "desktop";
      blank.image_path = "desktop.png";
      out_items.push_back(std::move(blank));
    }
  }  // namespace

  std::vector<fs::path> default_desktop_dirs() {
    std::vector<fs::path> dirs;
    std::set<std::string> seen;
    if (auto home = get_home_dir()) {
      add_unique_dir(dirs, seen, fs::path(*home) / ".local/share/applications");
      add_unique_dir(dirs, seen, fs::path(*home) / ".local/share/flatpak/exports/share/applications");
    }
    add_unique_dir(dirs, seen, "/var/lib/flatpak/exports/share/applications");
    add_unique_dir(dirs, seen, "/usr/local/share/applications");
    add_unique_dir(dirs, seen, "/usr/share/applications");
    return dirs;
  }

  std::vector<fs::path> default_icon_dirs() {
    std::vector<fs::path> dirs;
    std::set<std::string> seen;
    if (auto home = get_home_dir()) {
      add_unique_dir(dirs, seen, fs::path(*home) / ".local/share/icons");
      add_unique_dir(dirs, seen, fs::path(*home) / ".local/share/flatpak/exports/share/icons");
    }
    add_unique_dir(dirs, seen, "/var/lib/flatpak/exports/share/icons");
    add_unique_dir(dirs, seen, "/usr/share/icons");
    add_unique_dir(dirs, seen, "/usr/share/pixmaps");
    return dirs;
  }

  void discover_apps(
    const discover_options_t &opts,
    std::vector<discovered_entry_t> &out_items,
    std::vector<std::pair<std::string, fs::path>> &out_icons
  ) {
    out_items.clear();
    out_icons.clear();

    const auto desktop_dirs = opts.desktop_dirs.empty() ? default_desktop_dirs() : opts.desktop_dirs;
    const auto icon_dirs = opts.icon_dirs.empty() ? default_icon_dirs() : opts.icon_dirs;
    const auto steam_roots = opts.steam_roots.empty() ? sunbeam::steam_manifest::default_steam_roots() : opts.steam_roots;

    discover_steam_apps(steam_roots, out_items);
    discover_desktop_apps(desktop_dirs, icon_dirs, out_items);
    if (opts.include_presets) {
      add_presets(out_items);
    }

    auto cat_rank = [](const std::string &cat) {
      if (cat == "steam") {
        return 0;
      }
      if (cat == "desktop") {
        return 1;
      }
      return 2;
    };

    std::sort(out_items.begin(), out_items.end(), [&](const discovered_entry_t &a, const discovered_entry_t &b) {
      const int ra = cat_rank(a.category);
      const int rb = cat_rank(b.category);
      if (ra != rb) {
        return ra < rb;
      }
      return sunbeam::string_utils::to_lower_ascii(a.name) < sunbeam::string_utils::to_lower_ascii(b.name);
    });

    for (const auto &item : out_items) {
      if (item.icon_source) {
        out_icons.emplace_back(item.key, *item.icon_source);
      }
    }
  }
}  // namespace sunbeam::apps::discover
