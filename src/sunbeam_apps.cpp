/**
 * @file src/sunbeam_apps.cpp
 * @brief Paired-client host app management API (/sunbeam-apps) with Linux desktop/Steam discovery and icon extraction.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
  #include <fcntl.h>
  #include <sys/wait.h>
  #include <unistd.h>
#endif

// lib includes
#include <boost/algorithm/string.hpp>
#include <nlohmann/json.hpp>

// local includes
#include "config.h"
#include "file_handler.h"
#include "logging.h"
#include "process.h"
#include "sunbeam_apps.h"

namespace fs = std::filesystem;

namespace sunbeam::apps {
  namespace {
    std::mutex g_apps_file_mutex;
    std::mutex g_discover_mutex;
    std::unordered_map<std::string, fs::path> g_discover_icons;

    std::string to_lower_copy(std::string_view s) {
      std::string out(s);
      std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return out;
    }

    std::string trim_copy(std::string_view s) {
      std::string out(s);
      boost::trim(out);
      return out;
    }

    std::string make_safe_slug(std::string_view raw) {
      std::string out;
      out.reserve(std::min<std::size_t>(raw.size(), 48));
      for (unsigned char c : raw) {
        if (std::isalnum(c)) {
          out.push_back(static_cast<char>(std::tolower(c)));
        } else if (!out.empty() && out.back() != '_') {
          out.push_back('_');
        }
        if (out.size() >= 48) {
          break;
        }
      }
      while (!out.empty() && out.back() == '_') {
        out.pop_back();
      }
      return out.empty() ? "app" : out;
    }

    std::string fnv1a_hex8(std::string_view data) {
      std::uint32_t h = 2166136261u;
      for (unsigned char c : data) {
        h ^= c;
        h *= 16777619u;
      }
      std::ostringstream oss;
      oss << std::hex << std::setw(8) << std::setfill('0') << h;
      return oss.str();
    }

    std::optional<int> parse_app_id_int(const std::string &id_str) {
      if (id_str.empty()) {
        return std::nullopt;
      }
      try {
        return std::stoi(id_str);
      } catch (...) {
        return std::nullopt;
      }
    }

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
      fs::path norm = fs::weakly_canonical(p, ec);
      const std::string key = ec ? p.string() : norm.string();
      if (seen.insert(key).second) {
        out.push_back(ec ? p : norm);
      }
    }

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

    std::vector<fs::path> default_steam_roots() {
      std::vector<fs::path> dirs;
      std::set<std::string> seen;
      if (auto home = get_home_dir()) {
        add_unique_dir(dirs, seen, fs::path(*home) / ".local/share/Steam");
        add_unique_dir(dirs, seen, fs::path(*home) / ".steam/steam");
      }
      return dirs;
    }

    bool read_file_bytes(const fs::path &p, std::string &out) {
      std::ifstream in(p, std::ios::binary | std::ios::ate);
      if (!in) {
        return false;
      }
      const std::streamoff size = in.tellg();
      if (size < 0 || size > 16 * 1024 * 1024) {
        return false;
      }
      out.resize(static_cast<std::size_t>(size));
      return size == 0 || static_cast<bool>(in.seekg(0).read(out.data(), size));
    }

    std::optional<std::pair<std::uint32_t, std::uint32_t>> read_png_dimensions(const fs::path &path) {
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        return std::nullopt;
      }
      std::array<unsigned char, 24> header {};
      in.read(reinterpret_cast<char *>(header.data()), static_cast<std::streamsize>(header.size()));
      if (in.gcount() != static_cast<std::streamsize>(header.size())) {
        return std::nullopt;
      }
      static constexpr std::array<unsigned char, 8> kPngMagic = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
      if (!std::equal(kPngMagic.begin(), kPngMagic.end(), header.begin())) {
        return std::nullopt;
      }
      if (header[12] != 'I' || header[13] != 'H' || header[14] != 'D' || header[15] != 'R') {
        return std::nullopt;
      }
      const auto read_be32 = [&](std::size_t off) -> std::uint32_t {
        return (static_cast<std::uint32_t>(header[off]) << 24) |
               (static_cast<std::uint32_t>(header[off + 1]) << 16) |
               (static_cast<std::uint32_t>(header[off + 2]) << 8) |
               static_cast<std::uint32_t>(header[off + 3]);
      };
      const std::uint32_t w = read_be32(16);
      const std::uint32_t h = read_be32(20);
      if (w == 0 || h == 0) {
        return std::nullopt;
      }
      return std::make_pair(w, h);
    }

    bool needs_poster_framing(std::uint32_t width, std::uint32_t height) {
      return width > 0 && height > 0 &&
             static_cast<std::uint64_t>(width) * 100u > static_cast<std::uint64_t>(height) * 85u;
    }

    bool run_exec_quiet(const std::vector<std::string> &args) {
#ifdef _WIN32
      (void) args;
      return false;
#else
      if (args.empty()) {
        return false;
      }
      pid_t pid = fork();
      if (pid < 0) {
        return false;
      }
      if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
          dup2(devnull, STDOUT_FILENO);
          dup2(devnull, STDERR_FILENO);
          close(devnull);
        }
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (const auto &a : args) {
          argv.push_back(const_cast<char *>(a.c_str()));
        }
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
      }
      int status = 0;
      if (waitpid(pid, &status, 0) < 0) {
        return false;
      }
      return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
    }

    bool rasterize_svg_to_png(const fs::path &src, const fs::path &dst, int size_px) {
      std::error_code ec;
      if (dst.has_parent_path()) {
        fs::create_directories(dst.parent_path(), ec);
        if (ec) {
          return false;
        }
      }
      const std::string sz = std::to_string(size_px);
      const fs::path tmp = dst.string() + ".tmp.png";
      bool converted = run_exec_quiet({"rsvg-convert", "-w", sz, "-h", sz, "-a", "-f", "png", "-o", tmp.string(), src.string()});
      if (!converted) {
        converted = run_exec_quiet({"rsvg-convert", "-w", sz, "-h", sz, "-f", "png", "-o", tmp.string(), src.string()});
      }
      if (!converted) {
        converted = run_exec_quiet({"magick", "-background", "none", "-density", sz, src.string(), "-resize", sz + "x" + sz, tmp.string()});
      }
      if (converted && proc::check_valid_png(tmp)) {
        fs::rename(tmp, dst, ec);
        if (!ec) {
          return true;
        }
      }
      fs::remove(tmp, ec);
      return false;
    }

    bool frame_png_to_poster(const fs::path &src_png, const fs::path &dst_png, std::uint32_t src_w, std::uint32_t src_h) {
      const bool wide = static_cast<std::uint64_t>(src_w) * 100u > static_cast<std::uint64_t>(src_h) * 125u;
      const std::string box_geom = wide ? "512x380" : "352x352";
      const fs::path tmp = dst_png.string() + ".poster.tmp.png";
      const bool ok = run_exec_quiet({
        "magick",
        "-size",
        "600x800",
        "gradient:#222A37-#11151C",
        "(",
        "-size",
        "600x800",
        "-define",
        "gradient:center=432,224",
        "-define",
        "gradient:radii=460,460",
        "radial-gradient:rgba(224,139,82,0.18)-rgba(224,139,82,0.0)",
        ")",
        "-compose",
        "Over",
        "-composite",
        "(",
        src_png.string(),
        "-resize",
        box_geom,
        ")",
        "-gravity",
        "Center",
        "-geometry",
        "+0-56",
        "-compose",
        "Over",
        "-composite",
        "-define",
        "png:color-type=6",
        "PNG32:" + tmp.string(),
      });
      std::error_code ec;
      if (ok && proc::check_valid_png(tmp)) {
        const auto dims = read_png_dimensions(tmp);
        if (dims && dims->first == 600u && dims->second == 800u) {
          fs::rename(tmp, dst_png, ec);
          if (!ec) {
            return true;
          }
        }
      }
      fs::remove(tmp, ec);
      return false;
    }

    void erase_null_members(nlohmann::json &obj, std::initializer_list<const char *> members) {
      for (const char *m : members) {
        if (obj.contains(m) && obj[m].is_null()) {
          obj.erase(m);
        }
      }
    }

    void normalize_app_for_read(nlohmann::json &app) {
      static const char *boolean_keys[] = {
        "exclude-global-prep-cmd",
        "elevated",
        "auto-detach",
        "wait-all",
        "sunbeam-isolated",
      };
      for (const char *key : boolean_keys) {
        if (app.contains(key) && app[key].is_string()) {
          app[key] = app[key].get<std::string>() == "true";
        }
      }
      if (app.contains("exit-timeout") && app["exit-timeout"].is_string()) {
        try {
          app["exit-timeout"] = std::stoi(app["exit-timeout"].get<std::string>());
        } catch (...) {
          app.erase("exit-timeout");
        }
      }
      if (app.contains("prep-cmd") && app["prep-cmd"].is_array()) {
        for (auto &prep : app["prep-cmd"]) {
          if (prep.is_object() && prep.contains("elevated") && prep["elevated"].is_string()) {
            prep["elevated"] = prep["elevated"].get<std::string>() == "true";
          }
        }
      }
    }

    void normalize_app_for_write(nlohmann::json &app) {
      erase_null_members(app, {
                                "prep-cmd",
                                "detached",
                                "exclude-global-prep-cmd",
                                "elevated",
                                "auto-detach",
                                "wait-all",
                                "exit-timeout",
                                "cmd",
                                "output",
                                "working-dir",
                                "image-path",
                                "sunbeam-isolated",
                              });

      if (app.contains("prep-cmd")) {
        if (!app["prep-cmd"].is_array()) {
          app.erase("prep-cmd");
        } else {
          nlohmann::json cleaned = nlohmann::json::array();
          for (auto &step : app["prep-cmd"]) {
            if (!step.is_object()) {
              continue;
            }
            erase_null_members(step, {"do", "undo", "elevated"});
            std::string do_cmd = step.contains("do") && step["do"].is_string() ? trim_copy(step["do"].get<std::string>()) : "";
            std::string undo_cmd = step.contains("undo") && step["undo"].is_string() ? trim_copy(step["undo"].get<std::string>()) : "";
            if (do_cmd.empty() && undo_cmd.empty()) {
              continue;
            }
            nlohmann::json norm_step;
            norm_step["do"] = do_cmd;
            norm_step["undo"] = undo_cmd;
            if (step.contains("elevated") && step["elevated"].is_boolean() && step["elevated"].get<bool>()) {
              norm_step["elevated"] = true;
            }
            cleaned.push_back(std::move(norm_step));
          }
          if (cleaned.empty()) {
            app.erase("prep-cmd");
          } else {
            app["prep-cmd"] = std::move(cleaned);
          }
        }
      }

      if (app.contains("detached")) {
        if (!app["detached"].is_array()) {
          app.erase("detached");
        } else {
          nlohmann::json cleaned = nlohmann::json::array();
          for (auto &item : app["detached"]) {
            if (!item.is_string()) {
              continue;
            }
            std::string line = trim_copy(item.get<std::string>());
            if (!line.empty()) {
              cleaned.push_back(std::move(line));
            }
          }
          if (cleaned.empty()) {
            app.erase("detached");
          } else {
            app["detached"] = std::move(cleaned);
          }
        }
      }

      for (const char *str_key : {"cmd", "output", "working-dir", "image-path"}) {
        if (app.contains(str_key)) {
          if (!app[str_key].is_string()) {
            app.erase(str_key);
          } else {
            std::string val = trim_copy(app[str_key].get<std::string>());
            if (val.empty()) {
              app.erase(str_key);
            } else {
              app[str_key] = std::move(val);
            }
          }
        }
      }
    }

    nlohmann::json load_apps_tree_locked(const std::string &path) {
      std::error_code ec;
      if (!fs::exists(path, ec)) {
        return nlohmann::json {
          {"env", nlohmann::json::object()},
          {"apps", nlohmann::json::array()},
        };
      }
      const std::string content = file_handler::read_file(path.c_str());
      if (trim_copy(content).empty()) {
        return nlohmann::json {
          {"env", nlohmann::json::object()},
          {"apps", nlohmann::json::array()},
        };
      }
      nlohmann::json tree = nlohmann::json::parse(content);
      if (!tree.is_object()) {
        tree = nlohmann::json::object();
      }
      if (!tree.contains("apps") || !tree["apps"].is_array()) {
        tree["apps"] = nlohmann::json::array();
      }
      return tree;
    }

    std::string resolve_apps_path(const std::string &apps_file_path) {
      return apps_file_path.empty() ? config::stream.file_apps : apps_file_path;
    }

    // Extract "key" "value" from Valve VDF / ACF lines.
    std::optional<std::pair<std::string, std::string>> parse_vdf_kv(std::string_view line) {
      std::vector<std::string> tokens;
      std::size_t i = 0;
      while (i < line.size() && tokens.size() < 2) {
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) {
          ++i;
        }
        if (i >= line.size() || line[i] != '"') {
          return std::nullopt;
        }
        ++i;
        std::string tok;
        while (i < line.size() && line[i] != '"') {
          if (line[i] == '\\' && i + 1 < line.size()) {
            ++i;
          }
          tok.push_back(line[i++]);
        }
        if (i >= line.size() || line[i] != '"') {
          return std::nullopt;
        }
        ++i;
        tokens.push_back(std::move(tok));
      }
      if (tokens.size() == 2) {
        return std::make_pair(std::move(tokens[0]), std::move(tokens[1]));
      }
      return std::nullopt;
    }

    bool is_steam_runtime_or_tool(std::string_view name) {
      const std::string lower = to_lower_copy(name);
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
      return trim_copy(collapsed);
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
      std::optional<fs::path> icon_source;
    };

    void discover_steam_apps(
      const std::vector<fs::path> &steam_roots,
      std::vector<discovered_entry_t> &out_items,
      std::unordered_map<std::string, fs::path> &out_icons
    ) {
      std::set<std::string> seen_appids;

      for (const auto &steam_root : steam_roots) {
        std::vector<fs::path> libraries;
        std::set<std::string> seen_libs;
        add_unique_dir(libraries, seen_libs, steam_root);

        fs::path vdf = steam_root / "steamapps" / "libraryfolders.vdf";
        std::ifstream vdf_in(vdf);
        if (vdf_in) {
          std::string line;
          while (std::getline(vdf_in, line)) {
            auto kv = parse_vdf_kv(line);
            if (kv && to_lower_copy(kv->first) == "path") {
              add_unique_dir(libraries, seen_libs, fs::path(kv->second));
            }
          }
        }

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
            std::ifstream acf_in(entry.path());
            if (!acf_in) {
              continue;
            }
            std::string appid;
            std::string name;
            std::string line;
            while (std::getline(acf_in, line)) {
              auto kv = parse_vdf_kv(line);
              if (!kv) {
                continue;
              }
              const std::string k = to_lower_copy(kv->first);
              if (k == "appid" && appid.empty()) {
                appid = kv->second;
              } else if (k == "name" && name.empty()) {
                name = kv->second;
              }
            }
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
            if (item.icon_source) {
              out_icons[item.key] = *item.icon_source;
            }
            out_items.push_back(std::move(item));
          }
        }
      }
    }

    void discover_desktop_apps(
      const std::vector<fs::path> &desktop_dirs,
      const std::vector<fs::path> &icon_dirs,
      std::vector<discovered_entry_t> &out_items,
      std::unordered_map<std::string, fs::path> &out_icons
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
            std::string trimmed = trim_copy(line);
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
            const std::string key = trim_copy(trimmed.substr(0, eq));
            const std::string val = trim_copy(trimmed.substr(eq + 1));
            if (key == "Type") {
              type = val;
            } else if (key == "Name" && name.empty()) {
              name = val;
            } else if (key == "Exec" && exec.empty()) {
              exec = val;
            } else if (key == "Icon" && icon.empty()) {
              icon = val;
            } else if (key == "NoDisplay") {
              no_display = (to_lower_copy(val) == "true");
            } else if (key == "Hidden") {
              hidden = (to_lower_copy(val) == "true");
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
          if (item.icon_source) {
            out_icons[item.key] = *item.icon_source;
          }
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

    std::optional<fs::path> lookup_discovered_icon(std::string_view key) {
      {
        std::lock_guard lg {g_discover_mutex};
        auto it = g_discover_icons.find(std::string(key));
        if (it != g_discover_icons.end()) {
          return it->second;
        }
      }
      // Populate cache on cold call
      (void) discover_apps_json({});
      std::lock_guard lg {g_discover_mutex};
      auto it = g_discover_icons.find(std::string(key));
      if (it != g_discover_icons.end()) {
        return it->second;
      }
      return std::nullopt;
    }

    std::optional<int> resolve_live_app_id(const std::string &name, std::size_t index) {
      const auto &live_apps = proc::proc.get_apps();
      if (index < live_apps.size() && live_apps[index].name == name) {
        return parse_app_id_int(live_apps[index].id);
      }
      for (const auto &ctx : live_apps) {
        if (ctx.name == name) {
          return parse_app_id_int(ctx.id);
        }
      }
      return std::nullopt;
    }
  }  // namespace

  std::optional<fs::path> materialize_icon_to_png(
    const fs::path &src,
    const fs::path &covers_dir,
    std::string_view slug
  ) {
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) {
      return std::nullopt;
    }
    fs::create_directories(covers_dir, ec);
    if (ec) {
      return std::nullopt;
    }

    const fs::path dst = covers_dir / (make_safe_slug(slug) + "_" + fnv1a_hex8(src.string()) + ".png");
    fs::path working_png;
    fs::path raw_tmp;

    if (proc::check_valid_png(src)) {
      working_png = src;
    } else {
      const std::string ext = to_lower_copy(src.extension().string());
      raw_tmp = dst.string() + ".raw.tmp.png";
      bool converted = false;
      if (ext == ".jpg" || ext == ".jpeg" || ext == ".webp") {
        converted = run_exec_quiet({"magick", src.string(), "-resize", "600x900>", raw_tmp.string()});
        if (!converted) {
          converted = run_exec_quiet({"ffmpeg", "-y", "-loglevel", "error", "-i", src.string(), raw_tmp.string()});
        }
      } else if (ext == ".svg" || ext == ".svgz") {
        converted = rasterize_svg_to_png(src, raw_tmp, 384);
      } else {
        return std::nullopt;
      }

      if (!converted || !proc::check_valid_png(raw_tmp)) {
        fs::remove(raw_tmp, ec);
        return std::nullopt;
      }
      working_png = raw_tmp;
    }

    if (const auto dims = read_png_dimensions(working_png); dims && needs_poster_framing(dims->first, dims->second)) {
      if (frame_png_to_poster(working_png, dst, dims->first, dims->second)) {
        if (!raw_tmp.empty()) {
          fs::remove(raw_tmp, ec);
        }
        return dst;
      }
    }

    if (!raw_tmp.empty()) {
      fs::rename(raw_tmp, dst, ec);
      if (ec) {
        ec.clear();
        fs::copy_file(raw_tmp, dst, fs::copy_options::overwrite_existing, ec);
        fs::remove(raw_tmp);
      }
    } else if (src != dst) {
      const fs::path copy_tmp = dst.string() + ".copy.tmp.png";
      fs::copy_file(src, copy_tmp, fs::copy_options::overwrite_existing, ec);
      if (!ec && proc::check_valid_png(copy_tmp)) {
        fs::rename(copy_tmp, dst, ec);
      } else {
        fs::remove(copy_tmp, ec);
        return std::nullopt;
      }
    }

    if (!ec && proc::check_valid_png(dst)) {
      return dst;
    }
    fs::remove(dst, ec);
    return std::nullopt;
  }

  std::string list_apps_json(const std::string &apps_file_path) {
    const std::string path = resolve_apps_path(apps_file_path);
    const bool is_live = apps_file_path.empty();

    nlohmann::json tree;
    {
      std::lock_guard lg {g_apps_file_mutex};
      try {
        tree = load_apps_tree_locked(path);
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "SunbeamApps list_apps_json failed: " << e.what();
        tree = nlohmann::json {
          {"env", nlohmann::json::object()},
          {"apps", nlohmann::json::array()},
        };
      }
    }

    nlohmann::json out_apps = nlohmann::json::array();
    auto &apps = tree["apps"];
    for (std::size_t i = 0; i < apps.size(); ++i) {
      if (!apps[i].is_object()) {
        continue;
      }
      nlohmann::json entry = apps[i];
      normalize_app_for_read(entry);
      entry["index"] = static_cast<int>(i);

      const std::string name = entry.contains("name") && entry["name"].is_string()
        ? entry["name"].get<std::string>()
        : "";
      const std::string img = entry.contains("image-path") && entry["image-path"].is_string()
        ? entry["image-path"].get<std::string>()
        : "";

      std::optional<int> id_opt;
      if (is_live) {
        id_opt = resolve_live_app_id(name, i);
      } else {
        auto [base_id, _] = proc::calculate_app_id(name, img, static_cast<int>(i));
        id_opt = parse_app_id_int(base_id);
      }
      if (id_opt) {
        entry["id"] = *id_opt;
      }
      out_apps.push_back(std::move(entry));
    }

    nlohmann::json body = {
      {"sunbeam", true},
      {"schemaVersion", 1},
      {"canDiscover", true},
      {"canWrite", true},
      {"canCloseAppOnQuit", true},
      {"runningAppId", is_live ? proc::proc.running() : 0},
      {"apps", std::move(out_apps)},
    };
    return body.dump();
  }

  std::string discover_apps_json(const discover_options_t &opts) {
    const auto desktop_dirs = opts.desktop_dirs.empty() ? default_desktop_dirs() : opts.desktop_dirs;
    const auto icon_dirs = opts.icon_dirs.empty() ? default_icon_dirs() : opts.icon_dirs;
    const auto steam_roots = opts.steam_roots.empty() ? default_steam_roots() : opts.steam_roots;

    std::vector<discovered_entry_t> items;
    std::unordered_map<std::string, fs::path> icon_map;

    discover_steam_apps(steam_roots, items, icon_map);
    discover_desktop_apps(desktop_dirs, icon_dirs, items, icon_map);
    if (opts.include_presets) {
      add_presets(items);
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

    std::sort(items.begin(), items.end(), [&](const discovered_entry_t &a, const discovered_entry_t &b) {
      const int ra = cat_rank(a.category);
      const int rb = cat_rank(b.category);
      if (ra != rb) {
        return ra < rb;
      }
      return to_lower_copy(a.name) < to_lower_copy(b.name);
    });

    {
      std::lock_guard lg {g_discover_mutex};
      g_discover_icons = std::move(icon_map);
    }

    nlohmann::json json_items = nlohmann::json::array();
    for (const auto &it : items) {
      nlohmann::json obj = {
        {"key", it.key},
        {"category", it.category},
        {"name", it.name},
        {"source", it.source},
        {"launchMode", it.launch_mode},
        {"hasIcon", it.icon_source.has_value()},
      };
      if (!it.detached.empty()) {
        obj["detached"] = it.detached;
      }
      if (!it.image_path.empty()) {
        obj["image-path"] = it.image_path;
      }
      if (it.sunbeam_isolated) {
        obj["sunbeam-isolated"] = true;
      }
      if (it.prep_cmd.is_array() && !it.prep_cmd.empty()) {
        obj["prep-cmd"] = it.prep_cmd;
      }
      json_items.push_back(std::move(obj));
    }

    nlohmann::json body = {
      {"sunbeam", true},
      {"items", std::move(json_items)},
    };
    return body.dump();
  }

  bool read_discovered_icon_bytes(
    std::string_view key,
    std::string &out_bytes,
    std::string &out_content_type
  ) {
    out_bytes.clear();
    out_content_type.clear();
    if (key.empty()) {
      return false;
    }

    auto src_opt = lookup_discovered_icon(key);
    if (!src_opt) {
      return false;
    }
    const fs::path &src = *src_opt;
    const std::string ext = to_lower_copy(src.extension().string());

    if (ext == ".png") {
      out_content_type = "image/png";
      return read_file_bytes(src, out_bytes);
    }
    if (ext == ".jpg" || ext == ".jpeg") {
      out_content_type = "image/jpeg";
      return read_file_bytes(src, out_bytes);
    }
    if (ext == ".webp") {
      out_content_type = "image/webp";
      return read_file_bytes(src, out_bytes);
    }
    if (ext == ".svg" || ext == ".svgz") {
      std::error_code ec;
      const fs::path cache_dir = fs::temp_directory_path(ec) / "sunbeam_icon_preview_cache";
      fs::create_directories(cache_dir, ec);
      const fs::path expected = cache_dir / (make_safe_slug(key) + "_" + fnv1a_hex8(src.string()) + ".png");
      if (proc::check_valid_png(expected)) {
        out_content_type = "image/png";
        return read_file_bytes(expected, out_bytes);
      }
      if (!rasterize_svg_to_png(src, expected, 256)) {
        return false;
      }
      out_content_type = "image/png";
      return read_file_bytes(expected, out_bytes);
    }

    return false;
  }

  bool save_app_json(
    std::string_view body,
    std::string &out_json,
    std::string &out_error,
    const std::string &apps_file_path,
    bool do_refresh
  ) {
    out_json.clear();
    out_error.clear();

    nlohmann::json input = nlohmann::json::parse(body, nullptr, false);
    if (input.is_discarded() || !input.is_object()) {
      out_error = "Invalid JSON body: expected object";
      return false;
    }

    if (!input.contains("name") || !input["name"].is_string()) {
      out_error = "Field 'name' is required";
      return false;
    }
    const std::string name = trim_copy(input["name"].get<std::string>());
    if (name.empty()) {
      out_error = "Field 'name' cannot be empty";
      return false;
    }
    input["name"] = name;

    if (!input.contains("index") || !input["index"].is_number_integer()) {
      out_error = "Field 'index' must be an integer (-1 to add)";
      return false;
    }
    const int index = input["index"].get<int>();

    std::string discover_key;
    if (input.contains("discover-key") && input["discover-key"].is_string()) {
      discover_key = trim_copy(input["discover-key"].get<std::string>());
    }

    input.erase("index");
    input.erase("id");
    input.erase("discover-key");
    normalize_app_for_write(input);

    const std::string path = resolve_apps_path(apps_file_path);
    const fs::path covers_dir = fs::path(path).parent_path() / "covers";

    // Materialize discovered icon into covers/ as a PNG when no explicit image-path is supplied.
    if (!input.contains("image-path") && !discover_key.empty()) {
      if (auto src_opt = lookup_discovered_icon(discover_key)) {
        if (auto png = materialize_icon_to_png(*src_opt, covers_dir, name)) {
          input["image-path"] = png->string();
        }
      }
    } else if (input.contains("image-path") && input["image-path"].is_string()) {
      const fs::path img_path(input["image-path"].get<std::string>());
      const std::string ext = to_lower_copy(img_path.extension().string());
      std::error_code ec;
      if (ext != ".png" && img_path.is_absolute() && fs::is_regular_file(img_path, ec)) {
        if (auto png = materialize_icon_to_png(img_path, covers_dir, name)) {
          input["image-path"] = png->string();
        }
      }
    }

    {
      std::lock_guard lg {g_apps_file_mutex};
      try {
        nlohmann::json tree = load_apps_tree_locked(path);
        auto &apps = tree["apps"];

        if (index == -1) {
          apps.push_back(std::move(input));
        } else if (index >= 0 && static_cast<std::size_t>(index) < apps.size()) {
          apps[static_cast<std::size_t>(index)] = std::move(input);
        } else {
          out_error = "App index out of range";
          return false;
        }

        // Match confighttp.cpp::saveApp sorting by name
        std::sort(apps.begin(), apps.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
          const std::string an = a.contains("name") && a["name"].is_string() ? a["name"].get<std::string>() : "";
          const std::string bn = b.contains("name") && b["name"].is_string() ? b["name"].get<std::string>() : "";
          return an < bn;
        });

        std::error_code ec;
        if (fs::path(path).has_parent_path()) {
          fs::create_directories(fs::path(path).parent_path(), ec);
        }
        file_handler::write_file(path.c_str(), tree.dump(4));
      } catch (const std::exception &e) {
        out_error = e.what();
        return false;
      }
    }

    if (do_refresh) {
      proc::refresh(path);
    }

    out_json = list_apps_json(apps_file_path);
    return true;
  }

  delete_status_t delete_app_by_index(
    int index,
    bool terminate_if_running,
    std::string &out_json,
    std::string &out_error,
    const std::string &apps_file_path,
    bool do_refresh
  ) {
    out_json.clear();
    out_error.clear();

    if (index < 0) {
      out_error = "Invalid app index";
      return delete_status_t::bad_request;
    }

    const std::string path = resolve_apps_path(apps_file_path);
    bool need_terminate = false;

    {
      std::lock_guard lg {g_apps_file_mutex};
      try {
        nlohmann::json tree = load_apps_tree_locked(path);
        auto &apps = tree["apps"];
        if (static_cast<std::size_t>(index) >= apps.size()) {
          out_error = "App index out of range";
          return delete_status_t::not_found;
        }

        if (do_refresh) {
          const int running_id = proc::proc.running();
          if (running_id != 0) {
            const std::string name = apps[static_cast<std::size_t>(index)].contains("name") &&
                                       apps[static_cast<std::size_t>(index)]["name"].is_string()
              ? apps[static_cast<std::size_t>(index)]["name"].get<std::string>()
              : "";
            const auto target_id = resolve_live_app_id(name, static_cast<std::size_t>(index));
            if (target_id && *target_id == running_id) {
              if (!terminate_if_running) {
                out_error = "App is currently running";
                return delete_status_t::conflict_running;
              }
              need_terminate = true;
            }
          }
        }

        if (need_terminate) {
          proc::proc.terminate();
        }

        nlohmann::json next_apps = nlohmann::json::array();
        for (std::size_t i = 0; i < apps.size(); ++i) {
          if (static_cast<int>(i) != index) {
            next_apps.push_back(std::move(apps[i]));
          }
        }
        tree["apps"] = std::move(next_apps);

        std::error_code ec;
        if (fs::path(path).has_parent_path()) {
          fs::create_directories(fs::path(path).parent_path(), ec);
        }
        file_handler::write_file(path.c_str(), tree.dump(4));
      } catch (const std::exception &e) {
        out_error = e.what();
        return delete_status_t::error;
      }
    }

    if (do_refresh) {
      proc::refresh(path);
    }

    out_json = list_apps_json(apps_file_path);
    return delete_status_t::ok;
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void clear_discover_cache() {
      std::lock_guard lg {g_discover_mutex};
      g_discover_icons.clear();
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::apps
