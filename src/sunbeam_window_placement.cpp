/**
 * @file src/sunbeam_window_placement.cpp
 * @brief Route launched non-Desktop app windows (and already-running instances) onto the stream monitor via KWin scripting.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef __linux__
  #include <fcntl.h>
  #include <signal.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif
#endif

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/program_options/parsers.hpp>
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_window_placement.h"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace sunbeam::window_placement {
  namespace {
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

    std::string normalize_alnum_lower(std::string_view s) {
      std::string out;
      out.reserve(s.size());
      for (unsigned char c : s) {
        if (std::isalnum(c)) {
          out.push_back(static_cast<char>(std::tolower(c)));
        }
      }
      return out;
    }

    std::string basename_lower(std::string_view token) {
      std::string s = to_lower_copy(token);
      const auto pos = s.find_last_of("/\\");
      if (pos != std::string::npos) {
        return s.substr(pos + 1);
      }
      return s;
    }

    std::string strip_desktop_suffix(std::string_view name) {
      std::string lower = to_lower_copy(name);
      constexpr std::string_view suffix = ".desktop";
      if (lower.size() >= suffix.size() && lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0) {
        lower.erase(lower.size() - suffix.size());
      }
      return lower;
    }

    void push_unique(std::vector<std::string> &vec, std::string value) {
      if (value.empty()) {
        return;
      }
      if (std::find(vec.begin(), vec.end(), value) == vec.end()) {
        vec.push_back(std::move(value));
      }
    }

#ifdef __linux__
    bool is_all_digits(std::string_view s) {
      return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isdigit(c) != 0;
      });
    }
#endif

    std::optional<std::string> extract_steam_appid_from_url(std::string_view cmd) {
      const std::string lower = to_lower_copy(cmd);
      for (std::string_view prefix : {"steam://rungameid/", "steam://run/"}) {
        std::size_t pos = lower.find(prefix);
        if (pos == std::string::npos) {
          continue;
        }
        pos += prefix.size();
        std::size_t end = pos;
        while (end < lower.size() && std::isdigit(static_cast<unsigned char>(lower[end]))) {
          ++end;
        }
        if (end > pos) {
          return lower.substr(pos, end - pos);
        }
      }
      return std::nullopt;
    }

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

    std::vector<fs::path> default_steam_roots() {
      std::vector<fs::path> dirs;
      std::set<std::string> seen;
      if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
        add_unique_dir(dirs, seen, fs::path(home) / ".local/share/Steam");
        add_unique_dir(dirs, seen, fs::path(home) / ".steam/steam");
      }
      return dirs;
    }

    void resolve_steam_manifest(
      const std::string &appid,
      const steam_lookup_options_t &opts,
      std::string &out_install_dir,
      std::string &out_manifest_name
    ) {
      if (appid.empty()) {
        return;
      }
      const auto steam_roots = opts.steam_roots.empty() ? default_steam_roots() : opts.steam_roots;
      for (const auto &steam_root : steam_roots) {
        std::vector<fs::path> libraries;
        std::set<std::string> seen_libs;
        add_unique_dir(libraries, seen_libs, steam_root);

        std::ifstream vdf_in(steam_root / "steamapps" / "libraryfolders.vdf");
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
          const fs::path acf = lib / "steamapps" / ("appmanifest_" + appid + ".acf");
          std::ifstream acf_in(acf);
          if (!acf_in) {
            continue;
          }
          std::string line;
          while (std::getline(acf_in, line)) {
            auto kv = parse_vdf_kv(line);
            if (!kv) {
              continue;
            }
            const std::string key = to_lower_copy(kv->first);
            if (key == "installdir" && out_install_dir.empty()) {
              out_install_dir = kv->second;
            } else if (key == "name" && out_manifest_name.empty()) {
              out_manifest_name = kv->second;
            }
          }
          if (!out_install_dir.empty() || !out_manifest_name.empty()) {
            return;
          }
        }
      }
    }

    std::vector<std::string> split_command_tokens(const std::string &cmd) {
      try {
        return boost::program_options::split_unix(cmd);
      } catch (...) {
        std::vector<std::string> fallback;
        std::istringstream iss(cmd);
        std::string tok;
        while (iss >> tok) {
          fallback.push_back(std::move(tok));
        }
        return fallback;
      }
    }

    bool is_generic_wrapper(std::string_view base) {
      static const std::unordered_set<std::string_view> wrappers = {
        "sh",
        "bash",
        "zsh",
        "dash",
        "fish",
        "env",
        "setsid",
        "nohup",
        "steam",
        "flatpak",
        "flatpak-spawn",
        "xdg-open",
        "kioclient",
        "kioclient5",
        "kde-open",
        "python",
        "python3",
        "perl",
        "ruby",
        "java",
        "wine",
        "wine64",
        "proton",
        "gamemoderun",
        "mangohud",
      };
      return wrappers.find(base) != wrappers.end();
    }

    bool is_shell_name(std::string_view base) {
      return base == "sh" || base == "bash" || base == "zsh" || base == "dash" || base == "fish";
    }

    bool is_steam_client_class(std::string_view lower_class) {
      return lower_class == "steam" || lower_class == "steamwebhelper";
    }

    bool is_known_non_game_shell_or_browser(std::string_view lower_class) {
      static const std::unordered_set<std::string_view> excluded = {
        "firefox",
        "chromium",
        "google-chrome",
        "brave-browser",
        "vivaldi-stable",
        "opera",
        "microsoft-edge",
        "code",
        "antigravity",
        "konsole",
        "kitty",
        "alacritty",
        "wezterm",
        "dolphin",
        "plasmashell",
        "systemsettings",
      };
      return excluded.find(lower_class) != excluded.end();
    }

    void skip_leading_wrappers(std::vector<std::string> &tokens, std::size_t &idx) {
      while (idx < tokens.size()) {
        const std::string base = basename_lower(tokens[idx]);
        if (base == "setsid" || base == "nohup" || base == "gamemoderun" || base == "mangohud" || base == "prime-run" || base == "dbus-launch") {
          ++idx;
          continue;
        }
        if (base == "flatpak-spawn") {
          ++idx;
          while (idx < tokens.size() && !tokens[idx].empty() && tokens[idx][0] == '-') {
            ++idx;
          }
          continue;
        }
        if (base == "env") {
          ++idx;
          while (idx < tokens.size()) {
            const std::string &t = tokens[idx];
            if (!t.empty() && t[0] == '-') {
              ++idx;
              continue;
            }
            if (t.find('=') != std::string::npos && (t.empty() || t[0] != '/')) {
              ++idx;
              continue;
            }
            break;
          }
          continue;
        }
        break;
      }
    }

    void parse_generic_or_flatpak_command(const std::string &cmd, launch_spec_t &spec, bool allow_shell_unwrap = true) {
      auto tokens = split_command_tokens(cmd);
      std::size_t idx = 0;
      skip_leading_wrappers(tokens, idx);
      if (idx >= tokens.size()) {
        return;
      }

      const std::string base = basename_lower(tokens[idx]);

      if (allow_shell_unwrap && is_shell_name(base) && idx + 2 < tokens.size() && tokens[idx + 1] == "-c") {
        parse_generic_or_flatpak_command(tokens[idx + 2], spec, false);
        return;
      }

      if (base == "flatpak" && idx + 1 < tokens.size() && to_lower_copy(tokens[idx + 1]) == "run") {
        std::size_t j = idx + 2;
        while (j < tokens.size() && !tokens[j].empty() && tokens[j][0] == '-') {
          ++j;
        }
        if (j < tokens.size() && !tokens[j].empty()) {
          spec.kind = app_kind_t::flatpak;
          spec.flatpak_id = tokens[j];
          return;
        }
      }

      if (tokens[idx].find("://") != std::string::npos) {
        return;
      }

      if (!is_generic_wrapper(base)) {
        if (tokens[idx].find('/') != std::string::npos || tokens[idx].find('\\') != std::string::npos) {
          push_unique(spec.exe_paths, to_lower_copy(tokens[idx]));
        }
        push_unique(spec.exe_basenames, base);
      }
    }

    bool contains_appid_token(std::string_view cmdline, std::string_view appid) {
      if (cmdline.empty() || appid.empty()) {
        return false;
      }
      const std::string needle = "appid=" + std::string(appid);
      const std::string lower = to_lower_copy(cmdline);
      std::size_t pos = lower.find(needle);
      while (pos != std::string::npos) {
        const std::size_t end = pos + needle.size();
        if (end >= lower.size() || !std::isdigit(static_cast<unsigned char>(lower[end]))) {
          return true;
        }
        pos = lower.find(needle, pos + 1);
      }
      return false;
    }

    bool contains_install_dir(std::string_view haystack, std::string_view install_dir_lower) {
      if (haystack.empty() || install_dir_lower.empty()) {
        return false;
      }
      const std::string lower = to_lower_copy(haystack);
      const std::string needle = "/steamapps/common/" + std::string(install_dir_lower);
      std::size_t pos = lower.find(needle);
      while (pos != std::string::npos) {
        const std::size_t end = pos + needle.size();
        if (end >= lower.size() || lower[end] == '/' || lower[end] == '\\' || std::isspace(static_cast<unsigned char>(lower[end]))) {
          return true;
        }
        pos = lower.find(needle, pos + 1);
      }
      return false;
    }

    bool is_spawned_pid(const launch_spec_t &spec, int pid) {
      if (pid <= 0) {
        return false;
      }
      return std::find(spec.spawned_pids.begin(), spec.spawned_pids.end(), pid) != spec.spawned_pids.end();
    }

    bool is_steam_process_entry(const proc_entry_t &entry) {
      if (!entry.exe.empty() && is_steam_client_class(basename_lower(entry.exe))) {
        return true;
      }
      return false;
    }

    template <typename Pred>
    bool has_ancestor_matching(int start_pid, const proc_snapshot_t &procs, Pred &&pred) {
      if (start_pid <= 0) {
        return false;
      }
      std::unordered_set<int> visited;
      int cur = start_pid;
      for (int depth = 0; depth < 32 && cur > 1; ++depth) {
        if (!visited.insert(cur).second) {
          break;
        }
        auto it = procs.by_pid.find(cur);
        if (it == procs.by_pid.end()) {
          break;
        }
        if (pred(it->second)) {
          return true;
        }
        cur = it->second.ppid;
      }
      return false;
    }

    bool caption_matches_name(std::string_view lower_caption, std::string_view name) {
      if (lower_caption.empty()) {
        return false;
      }
      const std::string lower_name = to_lower_copy(trim_copy(name));
      if (lower_name.size() < 4) {
        return false;
      }
      if (lower_caption == lower_name) {
        return true;
      }
      if (lower_caption.rfind(lower_name, 0) == 0 && lower_caption.size() > lower_name.size()) {
        const char next = lower_caption[lower_name.size()];
        return next == ' ' || next == ':' || next == '-' || next == '\t';
      }
      return false;
    }

    bool has_running_steam_game_process(const launch_spec_t &spec, const proc_snapshot_t &procs) {
      const std::string install_dir_lower = to_lower_copy(spec.steam_install_dir);
      for (const auto &[_, entry] : procs.by_pid) {
        if (entry.steam_app_id == spec.steam_appid) {
          return true;
        }
        if (contains_appid_token(entry.cmdline, spec.steam_appid)) {
          return true;
        }
        if (!install_dir_lower.empty()) {
          if (contains_install_dir(entry.cmdline, install_dir_lower) ||
              contains_install_dir(entry.exe, install_dir_lower) ||
              contains_install_dir(entry.cwd, install_dir_lower)) {
            return true;
          }
        }
      }
      return false;
    }

    std::string first_cmdline_token_basename_lower(std::string_view cmdline) {
      if (cmdline.empty()) {
        return {};
      }
      const auto tokens = split_command_tokens(std::string(cmdline));
      if (tokens.empty()) {
        return {};
      }
      return basename_lower(tokens[0]);
    }

    bool is_protected_close_process(const proc_entry_t &entry) {
      if (is_steam_process_entry(entry)) {
        return true;
      }
      static const std::unordered_set<std::string_view> kProtectedBasenames = {
        "kwin_wayland",
        "kwin_x11",
        "plasmashell",
        "systemd",
        "dbus-daemon",
        "dbus-broker",
        "pipewire",
        "wireplumber",
        "sunshine",
        "sunbeam",
        "xwayland",
        "sddm",
      };
      if (!entry.exe.empty() && kProtectedBasenames.count(basename_lower(entry.exe)) > 0) {
        return true;
      }
      const std::string cmd_base = first_cmdline_token_basename_lower(entry.cmdline);
      if (!cmd_base.empty() && kProtectedBasenames.count(cmd_base) > 0) {
        return true;
      }
      return false;
    }

    std::string last_dot_segment_lower(std::string_view id) {
      const auto pos = id.rfind('.');
      if (pos == std::string_view::npos || pos + 1 >= id.size()) {
        return {};
      }
      return to_lower_copy(id.substr(pos + 1));
    }

    std::string json_quote(std::string_view s) {
      return nlohmann::json(std::string(s)).dump();
    }

    std::string replace_all(std::string s, std::string_view from, std::string_view to) {
      if (from.empty()) {
        return s;
      }
      std::size_t pos = 0;
      while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
      }
      return s;
    }

#ifdef __linux__
    std::string read_small_file(const fs::path &p) {
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        return {};
      }
      std::string data;
      char buf[4096];
      while (in && data.size() < 65536) {
        in.read(buf, sizeof(buf));
        const auto got = in.gcount();
        if (got <= 0) {
          break;
        }
        data.append(buf, static_cast<std::size_t>(got));
      }
      return data;
    }

    std::string readlink_safe(const fs::path &p) {
      std::error_code ec;
      const fs::path target = fs::read_symlink(p, ec);
      return ec ? std::string {} : target.string();
    }

    int parse_ppid_from_stat(std::string_view stat) {
      const auto rparen = stat.rfind(')');
      if (rparen == std::string_view::npos) {
        return 0;
      }
      std::string_view rest = stat.substr(rparen + 1);
      while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) {
        rest.remove_prefix(1);
      }
      // First field after ')' is state (single char), second is ppid.
      const auto sp = rest.find(' ');
      if (sp == std::string_view::npos) {
        return 0;
      }
      rest.remove_prefix(sp + 1);
      while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) {
        rest.remove_prefix(1);
      }
      int ppid = 0;
      for (char c : rest) {
        if (std::isdigit(static_cast<unsigned char>(c))) {
          ppid = ppid * 10 + (c - '0');
        } else {
          break;
        }
      }
      return ppid;
    }

    std::string join_nul_cmdline(const std::string &raw) {
      if (raw.empty()) {
        return {};
      }
      std::string out;
      out.reserve(raw.size());
      for (char c : raw) {
        out.push_back(c == '\0' ? ' ' : c);
      }
      boost::trim(out);
      return out;
    }

    std::string extract_steam_appid_from_environ(const std::string &raw) {
      if (raw.empty()) {
        return {};
      }
      std::string fallback_game_id;
      std::size_t start = 0;
      while (start < raw.size()) {
        const std::size_t end = raw.find('\0', start);
        const std::string_view entry(raw.data() + start, (end == std::string::npos ? raw.size() : end) - start);
        if (entry.rfind("SteamAppId=", 0) == 0) {
          std::string val(entry.substr(11));
          if (!val.empty() && val != "0") {
            return val;
          }
        } else if (entry.rfind("SteamGameId=", 0) == 0) {
          std::string val(entry.substr(12));
          if (!val.empty() && val != "0") {
            fallback_game_id = std::move(val);
          }
        }
        if (end == std::string::npos) {
          break;
        }
        start = end + 1;
      }
      return fallback_game_id;
    }

    proc_snapshot_t capture_proc_snapshot() {
      proc_snapshot_t snap;
      std::error_code ec;
      for (const auto &dir_entry : fs::directory_iterator("/proc", fs::directory_options::skip_permission_denied, ec)) {
        const std::string name = dir_entry.path().filename().string();
        if (!is_all_digits(name)) {
          continue;
        }
        int pid = 0;
        try {
          pid = std::stoi(name);
        } catch (...) {
          continue;
        }
        if (pid <= 0) {
          continue;
        }

        const std::string stat = read_small_file(dir_entry.path() / "stat");
        if (stat.empty()) {
          continue;
        }

        proc_entry_t entry;
        entry.pid = pid;
        entry.ppid = parse_ppid_from_stat(stat);
        entry.cmdline = join_nul_cmdline(read_small_file(dir_entry.path() / "cmdline"));
        entry.steam_app_id = extract_steam_appid_from_environ(read_small_file(dir_entry.path() / "environ"));
        entry.exe = readlink_safe(dir_entry.path() / "exe");
        entry.cwd = readlink_safe(dir_entry.path() / "cwd");
        snap.by_pid.emplace(pid, std::move(entry));
      }
      return snap;
    }
#endif

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
    window_info_t parse_window_info(const nlohmann::json &j) {
      window_info_t w;
      if (!j.is_object()) {
        return w;
      }
      auto get_str = [&](const char *key) -> std::string {
        if (j.contains(key) && j[key].is_string()) {
          return j[key].get<std::string>();
        }
        return {};
      };
      auto get_bool = [&](const char *key, bool fallback) -> bool {
        if (j.contains(key) && j[key].is_boolean()) {
          return j[key].get<bool>();
        }
        return fallback;
      };
      w.internal_id = get_str("internalId");
      if (j.contains("pid") && j["pid"].is_number_integer()) {
        w.pid = j["pid"].get<int>();
      }
      w.resource_class = get_str("resourceClass");
      w.resource_name = get_str("resourceName");
      w.desktop_file_name = get_str("desktopFileName");
      w.caption = get_str("caption");
      w.output_name = get_str("outputName");
      w.normal_window = get_bool("normalWindow", false);
      w.dialog = get_bool("dialog", false);
      w.splash = get_bool("splash", false);
      w.full_screen = get_bool("fullScreen", false);
      w.moveable_across_screens = get_bool("moveableAcrossScreens", true);
      w.excluded_type = get_bool("excludedType", false);
      w.minimized = get_bool("minimized", false);
      w.minimizable = get_bool("minimizable", true);
      return w;
    }
#endif
  }  // namespace

  bool is_desktop_app(const proc::ctx_t &app) {
    return app.cmd.empty() && app.detached.empty();
  }

  launch_spec_t build_launch_spec(
    const proc::ctx_t &app,
    std::string_view target_output,
    const steam_lookup_options_t &opts
  ) {
    launch_spec_t spec;
    spec.app_name = app.name;
    spec.target_output = std::string(target_output);

    if (is_desktop_app(app)) {
      spec.kind = app_kind_t::desktop;
      return spec;
    }

    std::vector<std::string> commands;
    commands.reserve(app.detached.size() + (app.cmd.empty() ? 0 : 1));
    for (const auto &d : app.detached) {
      if (!d.empty()) {
        commands.push_back(d);
      }
    }
    if (!app.cmd.empty()) {
      commands.push_back(app.cmd);
    }

    // 1. Steam Big Picture
    for (const auto &cmd : commands) {
      if (to_lower_copy(cmd).find("steam://open/bigpicture") != std::string::npos) {
        spec.kind = app_kind_t::steam_big_picture;
        return spec;
      }
    }

    // 2. Steam Game
    for (const auto &cmd : commands) {
      if (auto appid = extract_steam_appid_from_url(cmd)) {
        spec.kind = app_kind_t::steam_game;
        spec.steam_appid = std::move(*appid);
        resolve_steam_manifest(spec.steam_appid, opts, spec.steam_install_dir, spec.steam_manifest_name);
        return spec;
      }
    }

    // 3. Flatpak or 4. Generic app
    spec.kind = app_kind_t::generic;
    for (const auto &cmd : commands) {
      parse_generic_or_flatpak_command(cmd, spec);
      if (spec.kind == app_kind_t::flatpak) {
        return spec;
      }
    }

    return spec;
  }

  match_result_t match_window(
    const launch_spec_t &spec,
    const window_info_t &win,
    const proc_snapshot_t &procs
  ) {
    if (spec.kind == app_kind_t::desktop) {
      return {false, {}};
    }
    if (win.excluded_type) {
      return {false, {}};
    }
    if (!(win.normal_window || win.dialog || win.splash)) {
      return {false, {}};
    }
    if (!win.moveable_across_screens && !win.full_screen) {
      return {false, {}};
    }

    const std::string lower_class = to_lower_copy(win.resource_class);
    const std::string lower_name = to_lower_copy(win.resource_name);
    const std::string lower_desktop = strip_desktop_suffix(win.desktop_file_name);
    const std::string lower_caption = to_lower_copy(trim_copy(win.caption));

    switch (spec.kind) {
      case app_kind_t::desktop:
        return {false, {}};

      case app_kind_t::steam_game:
        {
          if (!spec.steam_appid.empty()) {
            const std::string steam_cls = "steam_app_" + to_lower_copy(spec.steam_appid);
            if (lower_class == steam_cls || lower_name == steam_cls) {
              return {true, "steam_app_class"};
            }
          }

          const bool is_steam_client = is_steam_client_class(lower_class) || is_steam_client_class(lower_name);
          if (!is_steam_client && win.pid > 0) {
            const std::string install_dir_lower = to_lower_copy(spec.steam_install_dir);
            if (has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return !spec.steam_appid.empty() && e.steam_app_id == spec.steam_appid;
                })) {
              return {true, "proc_steam_appid_env"};
            }
            if (has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return contains_appid_token(e.cmdline, spec.steam_appid);
                })) {
              return {true, "proc_reaper_appid"};
            }
            if (!install_dir_lower.empty() && has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return contains_install_dir(e.cmdline, install_dir_lower) ||
                         contains_install_dir(e.exe, install_dir_lower) ||
                         contains_install_dir(e.cwd, install_dir_lower);
                })) {
              return {true, "proc_steam_installdir"};
            }
            if (!spec.spawned_pids.empty() && has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return is_spawned_pid(spec, e.pid) && !is_steam_process_entry(e);
                })) {
              return {true, "spawned_pid_tree"};
            }
          }

          // Caption fallback strictly for XWayland/Wine/Proton windows where pid is missing or the game is confirmed running.
          if (!is_steam_client && !is_known_non_game_shell_or_browser(lower_class)) {
            const bool allow_caption = (win.pid <= 0) || has_running_steam_game_process(spec, procs);
            if (allow_caption &&
                (caption_matches_name(lower_caption, spec.app_name) ||
                 caption_matches_name(lower_caption, spec.steam_manifest_name))) {
              return {true, "steam_caption_fallback"};
            }
          }
          return {false, {}};
        }

      case app_kind_t::steam_big_picture:
        {
          if (lower_caption.find("big picture") != std::string::npos) {
            return {true, "big_picture_caption"};
          }
          if ((is_steam_client_class(lower_class) || is_steam_client_class(lower_name) ||
               lower_class == "gamescope" || lower_name == "gamescope") &&
              win.full_screen) {
            return {true, "steam_fullscreen"};
          }
          return {false, {}};
        }

      case app_kind_t::flatpak:
        {
          const std::string lower_fp = to_lower_copy(spec.flatpak_id);
          if (!lower_fp.empty() && lower_desktop == lower_fp) {
            return {true, "flatpak_desktop_file"};
          }
          const std::string last_seg = last_dot_segment_lower(lower_fp);
          if (!lower_fp.empty() && (lower_class == lower_fp || lower_name == lower_fp)) {
            return {true, "flatpak_class"};
          }
          if (last_seg.size() >= 3 && (lower_class == last_seg || lower_name == last_seg)) {
            return {true, "flatpak_class"};
          }
          if (win.pid > 0 && has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                if (is_spawned_pid(spec, e.pid)) {
                  return true;
                }
                return !lower_fp.empty() && to_lower_copy(e.cmdline).find(lower_fp) != std::string::npos;
              })) {
            return {true, "flatpak_proc"};
          }
          return {false, {}};
        }

      case app_kind_t::generic:
        {
          if (win.pid > 0 && !spec.spawned_pids.empty() &&
              has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                return is_spawned_pid(spec, e.pid);
              })) {
            return {true, "spawned_pid_tree"};
          }

          for (const auto &base : spec.exe_basenames) {
            if (base.empty()) {
              continue;
            }
            if (lower_desktop == base ||
                (lower_desktop.size() > base.size() + 1 &&
                 lower_desktop.compare(lower_desktop.size() - base.size() - 1, base.size() + 1, "." + base) == 0)) {
              return {true, "desktop_file"};
            }
            if (lower_class == base || lower_name == base) {
              return {true, "window_class"};
            }
            if (win.pid > 0) {
              auto matches_proc_exe = [&](int p) -> bool {
                auto it = procs.by_pid.find(p);
                if (it == procs.by_pid.end()) {
                  return false;
                }
                if (!it->second.exe.empty() && basename_lower(it->second.exe) == base) {
                  return true;
                }
                if (first_cmdline_token_basename_lower(it->second.cmdline) == base) {
                  return true;
                }
                return false;
              };
              if (matches_proc_exe(win.pid)) {
                return {true, "proc_exe"};
              }
              if (auto it = procs.by_pid.find(win.pid); it != procs.by_pid.end() && it->second.ppid > 1) {
                if (matches_proc_exe(it->second.ppid)) {
                  return {true, "proc_exe"};
                }
              }
            }
          }

          const std::string norm_app = normalize_alnum_lower(spec.app_name);
          if (norm_app.size() >= 4) {
            if (normalize_alnum_lower(lower_desktop) == norm_app ||
                normalize_alnum_lower(lower_class) == norm_app) {
              return {true, "app_name_class"};
            }
          }
          return {false, {}};
        }
    }

    return {false, {}};
  }

  bool should_minimize_on_target(
    const launch_spec_t &spec,
    const window_info_t &win,
    const proc_snapshot_t &procs
  ) {
    if (spec.kind == app_kind_t::desktop || spec.target_output.empty()) {
      return false;
    }
    if (win.output_name != spec.target_output) {
      return false;
    }
    if (win.excluded_type || !(win.normal_window || win.dialog || win.splash)) {
      return false;
    }
    if (win.minimized || !win.minimizable) {
      return false;
    }
    if (match_window(spec, win, procs).matched) {
      return false;
    }
    return true;
  }

  std::string generate_kwin_script(const kwin_script_params_t &params) {
    static constexpr std::string_view tmpl = R"JS((function() {
    var DBUS_SERVICE = __DBUS_SERVICE__;
    var DBUS_PATH = __DBUS_PATH__;
    var DBUS_INTERFACE = __DBUS_INTERFACE__;
    var SCAN_ID = __SCAN_ID__;
    var TARGET_OUTPUT = __TARGET_OUTPUT__;
    var FAST_STEAM_CLASS = __FAST_STEAM_CLASS__;
    var FAST_FLATPAK_ID = __FAST_FLATPAK_ID__;
    var FAST_BIG_PICTURE = __FAST_BIG_PICTURE__;
    var WATCH_EXISTING_TRANSITIONS = __WATCH_EXISTING_TRANSITIONS__;

    var matchedIds = {};
    var movingIds = {};
    var guardUntil = {};
    var addedAt = {};
    var lastQueryAt = {};
    var lastMeta = {};
    var wiredIds = {};
    var existingScanned = false;

    function strVal(v) {
        return (v === undefined || v === null) ? "" : String(v);
    }

    function stripDesktop(name) {
        var s = strVal(name).toLowerCase();
        if (s.length >= 8 && s.slice(-8) === ".desktop") {
            return s.slice(0, -8);
        }
        return s;
    }

    function findTargetOutput(name) {
        if (!name) return null;
        var outs = workspace.screens || [];
        for (var i = 0; i < outs.length; ++i) {
            if (outs[i] && outs[i].name === name) {
                return outs[i];
            }
        }
        return null;
    }

    function isExcludedWindow(w) {
        return !w || !!w.deleted || !!w.desktopWindow || !!w.dock || !!w.popupWindow ||
            !!w.tooltip || !!w.notification || !!w.criticalNotification ||
            !!w.onScreenDisplay || !!w.appletPopup || !!w.menu ||
            !!w.dropdownMenu || !!w.popupMenu || !!w.comboBox ||
            !!w.dndIcon || !!w.inputMethod;
    }

    function serializeWindow(w) {
        return {
            internalId: strVal(w.internalId),
            pid: Number(w.pid || 0),
            resourceClass: strVal(w.resourceClass),
            resourceName: strVal(w.resourceName),
            desktopFileName: strVal(w.desktopFileName),
            caption: strVal(w.caption),
            outputName: (w.output && w.output.name) ? strVal(w.output.name) : "",
            normalWindow: !!w.normalWindow,
            dialog: !!w.dialog,
            splash: !!w.splash,
            fullScreen: !!w.fullScreen,
            moveableAcrossScreens: !!w.moveableAcrossScreens,
            excludedType: isExcludedWindow(w),
            minimized: !!w.minimized,
            minimizable: (w.minimizable === undefined || w.minimizable === null) ? true : !!w.minimizable
        };
    }

    function findWindowById(id) {
        var wins = workspace.windowList();
        for (var i = 0; i < wins.length; ++i) {
            if (wins[i] && !wins[i].deleted && strVal(wins[i].internalId) === id) {
                return wins[i];
            }
        }
        return null;
    }

    function metaSignature(w) {
        return strVal(w.resourceClass) + "\n" + strVal(w.resourceName) + "\n" +
            strVal(w.desktopFileName) + "\n" + strVal(w.caption) + "\n" + (w.fullScreen ? "1" : "0");
    }

    function moveWindowToOutput(w, targetOutput, focusWindow) {
        if (!w || w.deleted || !targetOutput) return false;
        var id = strVal(w.internalId);
        if (movingIds[id]) return false;
        movingIds[id] = true;
        try {
            if (w.minimized) {
                w.minimized = false;
            }
            if (!w.onAllDesktops && workspace.currentDesktop) {
                var desks = w.desktops || [];
                var onCur = false;
                for (var i = 0; i < desks.length; ++i) {
                    if (desks[i] === workspace.currentDesktop) {
                        onCur = true;
                        break;
                    }
                }
                if (!onCur) {
                    w.desktops = [workspace.currentDesktop];
                }
            }
            var moved = false;
            if (!(w.output && w.output.name === targetOutput.name)) {
                var wasFullScreen = !!w.fullScreen;
                workspace.sendClientToScreen(w, targetOutput);
                moved = true;
                if (wasFullScreen && !w.fullScreen) {
                    w.fullScreen = true;
                } else if (!wasFullScreen && (!w.maximizeMode || w.maximizeMode === 0)) {
                    try {
                        var area = workspace.clientArea(KWin.MaximizeArea, w, targetOutput);
                        var fg = w.frameGeometry;
                        if (area && fg) {
                            var nw = fg.width;
                            var nh = fg.height;
                            var nx = fg.x;
                            var ny = fg.y;
                            var changed = false;
                            if (nw > area.width && area.width > 0) { nw = area.width; changed = true; }
                            if (nh > area.height && area.height > 0) { nh = area.height; changed = true; }
                            if (nx < area.x) { nx = area.x; changed = true; }
                            if (ny < area.y) { ny = area.y; changed = true; }
                            if (nx + nw > area.x + area.width) { nx = Math.max(area.x, area.x + area.width - nw); changed = true; }
                            if (ny + nh > area.y + area.height) { ny = Math.max(area.y, area.y + area.height - nh); changed = true; }
                            if (changed) {
                                fg.x = nx;
                                fg.y = ny;
                                fg.width = nw;
                                fg.height = nh;
                                w.frameGeometry = fg;
                            }
                        }
                    } catch (e) {}
                }
            }
            if (focusWindow) {
                workspace.activeWindow = w;
            }
            return moved;
        } finally {
            movingIds[id] = false;
        }
    }

    function armGuard(w) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        matchedIds[id] = true;
        guardUntil[id] = Date.now() + 8000;
        wireWindowSignals(w, false);
    }

    function matchesFastPath(w) {
        if (isExcludedWindow(w) || !(w.normalWindow || w.dialog || w.splash)) {
            return false;
        }
        var cls = strVal(w.resourceClass).toLowerCase();
        var rname = strVal(w.resourceName).toLowerCase();
        if (FAST_STEAM_CLASS && (cls === FAST_STEAM_CLASS || rname === FAST_STEAM_CLASS)) {
            return true;
        }
        if (FAST_FLATPAK_ID && stripDesktop(w.desktopFileName) === FAST_FLATPAK_ID) {
            return true;
        }
        if (FAST_BIG_PICTURE && strVal(w.caption).toLowerCase().indexOf("big picture") !== -1) {
            return true;
        }
        return false;
    }

    function evaluateSingleWindow(w) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        if (matchedIds[id]) return;
        var target = findTargetOutput(TARGET_OUTPUT);
        if (!target) return;
        if (matchesFastPath(w)) {
            armGuard(w);
            moveWindowToOutput(w, target, true);
            return;
        }
        var now = Date.now();
        if (lastQueryAt[id] && now - lastQueryAt[id] < 200) {
            return;
        }
        lastQueryAt[id] = now;
        lastMeta[id] = metaSignature(w);
        var payload = JSON.stringify({ scanId: SCAN_ID, window: serializeWindow(w) });
        callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "EvaluateWindow", payload, function(replyJson) {
            try {
                var res = JSON.parse(replyJson || "{}");
                if (res && res.move === true) {
                    var live = findWindowById(id);
                    var out = findTargetOutput(TARGET_OUTPUT);
                    if (live && out) {
                        armGuard(live);
                        moveWindowToOutput(live, out, true);
                    }
                }
            } catch (e) {}
        });
    }

    function handleLateMetadataChange(w, watchAlways) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        if (matchedIds[id]) return;
        if (!watchAlways) {
            var started = addedAt[id] || 0;
            if (!started || Date.now() - started > 15000) {
                return;
            }
        }
        var sig = metaSignature(w);
        if (sig === lastMeta[id]) return;
        lastMeta[id] = sig;
        evaluateSingleWindow(w);
    }

    function wireWindowSignals(w, isNewWindow) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        if (wiredIds[id]) return;
        wiredIds[id] = true;

        var watchAlways = WATCH_EXISTING_TRANSITIONS && !isNewWindow;
        var recheckSnapBack = function() {
            if (!w || w.deleted) return;
            var deadline = guardUntil[id] || 0;
            if (deadline > 0 && Date.now() <= deadline) {
                var target = findTargetOutput(TARGET_OUTPUT);
                if (target && w.output && w.output.name !== TARGET_OUTPUT) {
                    moveWindowToOutput(w, target, false);
                }
            }
        };

        w.outputChanged.connect(recheckSnapBack);
        w.fullScreenChanged.connect(function() {
            recheckSnapBack();
            if (isNewWindow || WATCH_EXISTING_TRANSITIONS) {
                handleLateMetadataChange(w, watchAlways);
            }
        });
        if (isNewWindow || WATCH_EXISTING_TRANSITIONS) {
            w.captionChanged.connect(function() { handleLateMetadataChange(w, watchAlways); });
        }
        if (isNewWindow) {
            w.windowClassChanged.connect(function() { handleLateMetadataChange(w, false); });
            w.desktopFileNameChanged.connect(function() { handleLateMetadataChange(w, false); });
        }
        w.closed.connect(function() {
            delete matchedIds[id];
            delete movingIds[id];
            delete guardUntil[id];
            delete addedAt[id];
            delete lastQueryAt[id];
            delete lastMeta[id];
            delete wiredIds[id];
        });
    }

    function scanExisting() {
        if (existingScanned) return;
        var target = findTargetOutput(TARGET_OUTPUT);
        if (!target) return;
        existingScanned = true;

        var wins = workspace.windowList();
        var serialized = [];
        for (var i = 0; i < wins.length; ++i) {
            var w = wins[i];
            if (!w || w.deleted) continue;
            serialized.push(serializeWindow(w));
            if (WATCH_EXISTING_TRANSITIONS) {
                wireWindowSignals(w, false);
            }
        }

        var payload = JSON.stringify({ scanId: SCAN_ID, windows: serialized });
        callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "EvaluateExisting", payload, function(replyJson) {
            var movedCount = 0;
            var alreadyCount = 0;
            var minimizedCount = 0;
            try {
                var res = JSON.parse(replyJson || "{}");
                var out = findTargetOutput(TARGET_OUTPUT);
                var minimizeIds = (res && res.minimize) ? res.minimize : [];
                var moveIds = (res && res.move) ? res.move : [];
                var alreadyIds = (res && res.alreadyOnTarget) ? res.alreadyOnTarget : [];
                for (var z = 0; z < minimizeIds.length; ++z) {
                    var zw = findWindowById(strVal(minimizeIds[z]));
                    if (zw && !zw.deleted && !zw.minimized && zw.minimizable !== false) {
                        try {
                            zw.minimized = true;
                            minimizedCount++;
                        } catch (e) {}
                    }
                }
                for (var a = 0; a < alreadyIds.length; ++a) {
                    var aw = findWindowById(strVal(alreadyIds[a]));
                    if (aw) {
                        armGuard(aw);
                        if (aw.minimized) {
                            aw.minimized = false;
                        }
                        if (moveIds.length === 0 && a === alreadyIds.length - 1) {
                            workspace.activeWindow = aw;
                        }
                        alreadyCount++;
                    }
                }
                for (var m = 0; m < moveIds.length; ++m) {
                    var mw = findWindowById(strVal(moveIds[m]));
                    if (mw && out) {
                        armGuard(mw);
                        moveWindowToOutput(mw, out, m === moveIds.length - 1);
                        movedCount++;
                    }
                }
            } catch (e) {}
            var report = JSON.stringify({
                scanId: SCAN_ID,
                movedCount: movedCount,
                alreadyOnTargetCount: alreadyCount,
                minimizedCount: minimizedCount
            });
            callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "ReportExistingResult", report, function() {});
        });
    }

    workspace.windowAdded.connect(function(w) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        addedAt[id] = Date.now();
        lastMeta[id] = metaSignature(w);
        wireWindowSignals(w, true);
        evaluateSingleWindow(w);
    });

    workspace.screensChanged.connect(function() {
        if (!existingScanned && findTargetOutput(TARGET_OUTPUT)) {
            scanExisting();
        }
    });

    scanExisting();
})();
)JS";

    std::string script(tmpl);
    script = replace_all(std::move(script), "__DBUS_SERVICE__", json_quote(params.dbus_service));
    script = replace_all(std::move(script), "__DBUS_PATH__", json_quote(params.dbus_path));
    script = replace_all(std::move(script), "__DBUS_INTERFACE__", json_quote(params.dbus_interface));
    script = replace_all(std::move(script), "__SCAN_ID__", json_quote(params.scan_id));
    script = replace_all(std::move(script), "__TARGET_OUTPUT__", json_quote(params.target_output));
    script = replace_all(std::move(script), "__FAST_STEAM_CLASS__", json_quote(to_lower_copy(params.fast_steam_class)));
    script = replace_all(std::move(script), "__FAST_FLATPAK_ID__", json_quote(to_lower_copy(params.fast_flatpak_id)));
    script = replace_all(std::move(script), "__FAST_BIG_PICTURE__", params.fast_big_picture ? "true" : "false");
    script = replace_all(std::move(script), "__WATCH_EXISTING_TRANSITIONS__", params.watch_existing_transitions ? "true" : "false");
    return script;
  }

  std::vector<int> collect_close_target_pids(
    const launch_spec_t &spec,
    const std::vector<int> &matched_window_pids,
    const proc_snapshot_t &procs,
    int self_pid
  ) {
    if (spec.kind == app_kind_t::desktop || spec.kind == app_kind_t::steam_big_picture) {
      return {};
    }

    std::vector<int> result;
    std::unordered_set<int> seen;
    auto try_add_pid = [&](int pid) {
      if (pid <= 1 || (self_pid > 0 && pid == self_pid)) {
        return;
      }
      if (auto it = procs.by_pid.find(pid); it != procs.by_pid.end()) {
        if (is_protected_close_process(it->second)) {
          return;
        }
      }
      if (seen.insert(pid).second) {
        result.push_back(pid);
      }
    };

    for (int pid : matched_window_pids) {
      try_add_pid(pid);
    }

    switch (spec.kind) {
      case app_kind_t::desktop:
      case app_kind_t::steam_big_picture:
        break;

      case app_kind_t::steam_game:
        {
          const std::string install_dir_lower = to_lower_copy(spec.steam_install_dir);
          for (const auto &[pid, entry] : procs.by_pid) {
            if (is_protected_close_process(entry)) {
              continue;
            }
            const bool matches_appid = !spec.steam_appid.empty() &&
              (entry.steam_app_id == spec.steam_appid || contains_appid_token(entry.cmdline, spec.steam_appid));
            const bool matches_install_dir = !install_dir_lower.empty() &&
              (contains_install_dir(entry.cmdline, install_dir_lower) ||
               contains_install_dir(entry.exe, install_dir_lower) ||
               contains_install_dir(entry.cwd, install_dir_lower));
            const bool matches_spawned = !spec.spawned_pids.empty() &&
              has_ancestor_matching(pid, procs, [&](const proc_entry_t &e) {
                return is_spawned_pid(spec, e.pid) && !is_steam_process_entry(e);
              });
            if (matches_appid || matches_install_dir || matches_spawned) {
              try_add_pid(pid);
            }
          }
          break;
        }

      case app_kind_t::flatpak:
        {
          const std::string lower_fp = to_lower_copy(spec.flatpak_id);
          for (const auto &[pid, entry] : procs.by_pid) {
            if (is_protected_close_process(entry)) {
              continue;
            }
            const bool matches_fp = !lower_fp.empty() && to_lower_copy(entry.cmdline).find(lower_fp) != std::string::npos;
            const bool matches_spawned = !spec.spawned_pids.empty() &&
              has_ancestor_matching(pid, procs, [&](const proc_entry_t &e) {
                return is_spawned_pid(spec, e.pid);
              });
            if (matches_fp || matches_spawned) {
              try_add_pid(pid);
            }
          }
          break;
        }

      case app_kind_t::generic:
        {
          if (!spec.spawned_pids.empty()) {
            for (const auto &[pid, entry] : procs.by_pid) {
              if (is_protected_close_process(entry)) {
                continue;
              }
              if (is_spawned_pid(spec, pid) ||
                  has_ancestor_matching(pid, procs, [&](const proc_entry_t &e) {
                    return is_spawned_pid(spec, e.pid);
                  })) {
                try_add_pid(pid);
              }
            }
          }
          break;
        }
    }

    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  }

  std::string generate_close_kwin_script(const close_kwin_script_params_t &params) {
    static constexpr std::string_view tmpl = R"JS((function() {
    var DBUS_SERVICE = __DBUS_SERVICE__;
    var DBUS_PATH = __DBUS_PATH__;
    var DBUS_INTERFACE = __DBUS_INTERFACE__;
    var SCAN_ID = __SCAN_ID__;

    function strVal(v) {
        return (v === undefined || v === null) ? "" : String(v);
    }

    function isExcludedWindow(w) {
        return !w || !!w.deleted || !!w.desktopWindow || !!w.dock || !!w.popupWindow ||
            !!w.tooltip || !!w.notification || !!w.criticalNotification ||
            !!w.onScreenDisplay || !!w.appletPopup || !!w.menu ||
            !!w.dropdownMenu || !!w.popupMenu || !!w.comboBox ||
            !!w.dndIcon || !!w.inputMethod;
    }

    function serializeWindow(w) {
        return {
            internalId: strVal(w.internalId),
            pid: Number(w.pid || 0),
            resourceClass: strVal(w.resourceClass),
            resourceName: strVal(w.resourceName),
            desktopFileName: strVal(w.desktopFileName),
            caption: strVal(w.caption),
            outputName: (w.output && w.output.name) ? strVal(w.output.name) : "",
            normalWindow: !!w.normalWindow,
            dialog: !!w.dialog,
            splash: !!w.splash,
            fullScreen: !!w.fullScreen,
            moveableAcrossScreens: !!w.moveableAcrossScreens,
            excludedType: isExcludedWindow(w)
        };
    }

    function findWindowById(id) {
        var wins = workspace.windowList();
        for (var i = 0; i < wins.length; ++i) {
            if (wins[i] && !wins[i].deleted && strVal(wins[i].internalId) === id) {
                return wins[i];
            }
        }
        return null;
    }

    var wins = workspace.windowList();
    var serialized = [];
    for (var i = 0; i < wins.length; ++i) {
        var w = wins[i];
        if (!w || w.deleted) continue;
        serialized.push(serializeWindow(w));
    }

    var payload = JSON.stringify({ scanId: SCAN_ID, windows: serialized });
    callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "EvaluateClose", payload, function(replyJson) {
        var closedCount = 0;
        try {
            var res = JSON.parse(replyJson || "{}");
            var closeIds = (res && res.close) ? res.close : [];
            for (var c = 0; c < closeIds.length; ++c) {
                var cw = findWindowById(strVal(closeIds[c]));
                if (cw && !cw.deleted) {
                    try {
                        cw.closeWindow();
                        closedCount++;
                    } catch (e) {}
                }
            }
        } catch (e) {}
        var report = JSON.stringify({
            scanId: SCAN_ID,
            closedCount: closedCount
        });
        callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "ReportCloseResult", report, function() {});
    });
})();
)JS";

    std::string script(tmpl);
    script = replace_all(std::move(script), "__DBUS_SERVICE__", json_quote(params.dbus_service));
    script = replace_all(std::move(script), "__DBUS_PATH__", json_quote(params.dbus_path));
    script = replace_all(std::move(script), "__DBUS_INTERFACE__", json_quote(params.dbus_interface));
    script = replace_all(std::move(script), "__SCAN_ID__", json_quote(params.scan_id));
    return script;
  }

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  namespace {
    constexpr const char *DBUS_PATH = "/dev/lizardbyte/sunbeam/WindowPlacement";
    constexpr const char *DBUS_INTERFACE = "dev.lizardbyte.sunbeam.WindowPlacement";
    constexpr const char *KWIN_PLUGIN_NAME = "sunbeam_window_placement";
    constexpr const char *KWIN_CLOSE_PLUGIN_NAME = "sunbeam_window_close";

    constexpr const char *DBUS_INTROSPECTION_XML = R"XML(
<node>
  <interface name="dev.lizardbyte.sunbeam.WindowPlacement">
    <method name="EvaluateExisting">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="responseJson" direction="out"/>
    </method>
    <method name="ReportExistingResult">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="ack" direction="out"/>
    </method>
    <method name="EvaluateWindow">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="responseJson" direction="out"/>
    </method>
    <method name="EvaluateClose">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="responseJson" direction="out"/>
    </method>
    <method name="ReportCloseResult">
      <arg type="s" name="payloadJson" direction="in"/>
      <arg type="s" name="ack" direction="out"/>
    </method>
  </interface>
</node>
)XML";

    struct runtime_state_t {
      std::mutex mutex;
      std::condition_variable scan_cv;

      GDBusConnection *dbus_conn = nullptr;
      GDBusNodeInfo *introspection = nullptr;
      guint registration_id = 0;
      GMainContext *main_ctx = nullptr;
      GMainLoop *main_loop = nullptr;
      std::thread loop_thread;
      bool loop_started = false;
      bool dbus_warned = false;

      std::string unique_bus_name;
      std::string active_scan_id;
      launch_spec_t active_spec;
      bool has_active_spec = false;

      bool scan_reported = false;
      int scan_moved_count = 0;
      int scan_already_count = 0;
      int scan_minimized_count = 0;

      int active_script_id = -1;
      std::string active_script_path;
      std::uint64_t scan_counter = 0;

      std::condition_variable close_cv;
      std::string active_close_scan_id;
      launch_spec_t active_close_spec;
      bool has_active_close_spec = false;
      bool close_reported = false;
      int close_window_count = 0;
      std::vector<int> close_matched_pids;
    };

    runtime_state_t &rt() {
      static runtime_state_t state;
      return state;
    }

    std::string handle_evaluate_existing(const std::string &payload_json) {
      auto &st = rt();
      nlohmann::json out = {
        {"move", nlohmann::json::array()},
        {"alreadyOnTarget", nlohmann::json::array()},
        {"minimize", nlohmann::json::array()},
      };

      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (payload.is_discarded() || !payload.is_object()) {
        return out.dump();
      }
      const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
        ? payload["scanId"].get<std::string>()
        : "";

      launch_spec_t spec_copy;
      {
        std::lock_guard lg {st.mutex};
        if (!st.has_active_spec || scan_id != st.active_scan_id) {
          return out.dump();
        }
        spec_copy = st.active_spec;
      }

      if (!payload.contains("windows") || !payload["windows"].is_array()) {
        return out.dump();
      }

      const proc_snapshot_t procs = capture_proc_snapshot();
      for (const auto &wj : payload["windows"]) {
        const window_info_t win = parse_window_info(wj);
        if (win.internal_id.empty()) {
          continue;
        }
        const auto m = match_window(spec_copy, win, procs);
        if (!m.matched) {
          if (should_minimize_on_target(spec_copy, win, procs)) {
            BOOST_LOG(info) << "Sunbeam window placement: minimizing other window [" << win.caption
                            << "] class=[" << win.resource_class << "] pid=" << win.pid
                            << " on [" << win.output_name << "] before launch";
            out["minimize"].push_back(win.internal_id);
          }
          continue;
        }
        BOOST_LOG(info) << "Sunbeam window placement: matched existing window [" << win.caption
                        << "] class=[" << win.resource_class << "] pid=" << win.pid
                        << " on [" << win.output_name << "] (" << m.reason << ")";
        if (win.output_name == spec_copy.target_output) {
          out["alreadyOnTarget"].push_back(win.internal_id);
        } else {
          out["move"].push_back(win.internal_id);
        }
      }
      return out.dump();
    }

    std::string handle_report_existing(const std::string &payload_json) {
      auto &st = rt();
      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (!payload.is_discarded() && payload.is_object()) {
        const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
          ? payload["scanId"].get<std::string>()
          : "";
        const int moved = payload.contains("movedCount") && payload["movedCount"].is_number_integer()
          ? payload["movedCount"].get<int>()
          : 0;
        const int already = payload.contains("alreadyOnTargetCount") && payload["alreadyOnTargetCount"].is_number_integer()
          ? payload["alreadyOnTargetCount"].get<int>()
          : 0;
        const int minimized = payload.contains("minimizedCount") && payload["minimizedCount"].is_number_integer()
          ? payload["minimizedCount"].get<int>()
          : 0;
        {
          std::lock_guard lg {st.mutex};
          if (scan_id == st.active_scan_id) {
            st.scan_moved_count = moved;
            st.scan_already_count = already;
            st.scan_minimized_count = minimized;
            st.scan_reported = true;
          }
        }
        st.scan_cv.notify_all();
      }
      return "ok";
    }

    std::string handle_evaluate_window(const std::string &payload_json) {
      auto &st = rt();
      nlohmann::json out = {{"move", false}};

      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (payload.is_discarded() || !payload.is_object()) {
        return out.dump();
      }
      const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
        ? payload["scanId"].get<std::string>()
        : "";

      launch_spec_t spec_copy;
      {
        std::lock_guard lg {st.mutex};
        if (!st.has_active_spec || scan_id != st.active_scan_id) {
          return out.dump();
        }
        spec_copy = st.active_spec;
      }

      if (!payload.contains("window") || !payload["window"].is_object()) {
        return out.dump();
      }

      const window_info_t win = parse_window_info(payload["window"]);
      const proc_snapshot_t procs = capture_proc_snapshot();
      const auto m = match_window(spec_copy, win, procs);
      if (m.matched) {
        BOOST_LOG(info) << "Sunbeam window placement: matched new window [" << win.caption
                        << "] class=[" << win.resource_class << "] pid=" << win.pid
                        << " -> [" << spec_copy.target_output << "] (" << m.reason << ")";
        out["move"] = true;
      }
      return out.dump();
    }

    std::string handle_evaluate_close(const std::string &payload_json) {
      auto &st = rt();
      nlohmann::json out = {{"close", nlohmann::json::array()}};

      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (payload.is_discarded() || !payload.is_object()) {
        return out.dump();
      }
      const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
        ? payload["scanId"].get<std::string>()
        : "";

      launch_spec_t spec_copy;
      {
        std::lock_guard lg {st.mutex};
        if (!st.has_active_close_spec || scan_id != st.active_close_scan_id) {
          return out.dump();
        }
        spec_copy = st.active_close_spec;
      }

      if (!payload.contains("windows") || !payload["windows"].is_array()) {
        return out.dump();
      }

      const proc_snapshot_t procs = capture_proc_snapshot();
      std::vector<int> matched_pids;
      for (const auto &wj : payload["windows"]) {
        const window_info_t win = parse_window_info(wj);
        if (win.internal_id.empty()) {
          continue;
        }
        const auto m = match_window(spec_copy, win, procs);
        if (!m.matched) {
          continue;
        }
        BOOST_LOG(info) << "Sunbeam close app: matched window [" << win.caption
                        << "] class=[" << win.resource_class << "] pid=" << win.pid
                        << " (" << m.reason << ")";
        out["close"].push_back(win.internal_id);
        if (win.pid > 0) {
          matched_pids.push_back(win.pid);
        }
      }

      if (!matched_pids.empty()) {
        std::lock_guard lg {st.mutex};
        if (st.has_active_close_spec && scan_id == st.active_close_scan_id) {
          st.close_matched_pids.insert(st.close_matched_pids.end(), matched_pids.begin(), matched_pids.end());
        }
      }
      return out.dump();
    }

    std::string handle_report_close(const std::string &payload_json) {
      auto &st = rt();
      const nlohmann::json payload = nlohmann::json::parse(payload_json, nullptr, false);
      if (!payload.is_discarded() && payload.is_object()) {
        const std::string scan_id = payload.contains("scanId") && payload["scanId"].is_string()
          ? payload["scanId"].get<std::string>()
          : "";
        const int closed = payload.contains("closedCount") && payload["closedCount"].is_number_integer()
          ? payload["closedCount"].get<int>()
          : 0;
        {
          std::lock_guard lg {st.mutex};
          if (scan_id == st.active_close_scan_id) {
            st.close_window_count = closed;
            st.close_reported = true;
          }
        }
        st.close_cv.notify_all();
      }
      return "ok";
    }

    void on_dbus_method_call(
      GDBusConnection * /*conn*/,
      const gchar * /*sender*/,
      const gchar * /*object_path*/,
      const gchar * /*interface_name*/,
      const gchar *method_name,
      GVariant *parameters,
      GDBusMethodInvocation *invocation,
      gpointer /*user_data*/
    ) {
      const gchar *payload = nullptr;
      g_variant_get(parameters, "(&s)", &payload);
      const std::string payload_str = payload ? std::string(payload) : std::string {};

      std::string reply;
      if (std::string_view(method_name) == "EvaluateExisting") {
        reply = handle_evaluate_existing(payload_str);
      } else if (std::string_view(method_name) == "ReportExistingResult") {
        reply = handle_report_existing(payload_str);
      } else if (std::string_view(method_name) == "EvaluateWindow") {
        reply = handle_evaluate_window(payload_str);
      } else if (std::string_view(method_name) == "EvaluateClose") {
        reply = handle_evaluate_close(payload_str);
      } else if (std::string_view(method_name) == "ReportCloseResult") {
        reply = handle_report_close(payload_str);
      } else {
        g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
        return;
      }
      g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", reply.c_str()));
    }

    const GDBusInterfaceVTable k_vtable = {
      on_dbus_method_call,
      nullptr,
      nullptr,
      {nullptr},
    };

    bool ensure_dbus_started(std::string &out_bus_name) {
      auto &st = rt();
      std::lock_guard lg {st.mutex};
      if (st.loop_started && st.dbus_conn && st.registration_id > 0) {
        out_bus_name = st.unique_bus_name;
        return true;
      }

      if (!st.dbus_conn) {
        GError *err = nullptr;
        st.dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!st.dbus_conn) {
          if (!st.dbus_warned) {
            BOOST_LOG(info) << "Sunbeam window placement: session D-Bus unavailable: " << (err ? err->message : "unknown error");
            st.dbus_warned = true;
          }
          if (err) {
            g_error_free(err);
          }
          return false;
        }
      }

      if (!st.introspection) {
        GError *err = nullptr;
        st.introspection = g_dbus_node_info_new_for_xml(DBUS_INTROSPECTION_XML, &err);
        if (!st.introspection || !st.introspection->interfaces || !st.introspection->interfaces[0]) {
          if (err) {
            g_error_free(err);
          }
          return false;
        }
      }

      if (!st.main_ctx) {
        st.main_ctx = g_main_context_new();
      }
      if (!st.main_loop) {
        st.main_loop = g_main_loop_new(st.main_ctx, FALSE);
      }

      if (st.registration_id == 0) {
        g_main_context_push_thread_default(st.main_ctx);
        GError *err = nullptr;
        st.registration_id = g_dbus_connection_register_object(
          st.dbus_conn,
          DBUS_PATH,
          st.introspection->interfaces[0],
          &k_vtable,
          nullptr,
          nullptr,
          &err
        );
        g_main_context_pop_thread_default(st.main_ctx);
        if (st.registration_id == 0) {
          if (!st.dbus_warned) {
            BOOST_LOG(warning) << "Sunbeam window placement: failed to register D-Bus object: " << (err ? err->message : "unknown error");
            st.dbus_warned = true;
          }
          if (err) {
            g_error_free(err);
          }
          return false;
        }
      }

      const gchar *unique = g_dbus_connection_get_unique_name(st.dbus_conn);
      st.unique_bus_name = unique ? std::string(unique) : std::string {};
      if (st.unique_bus_name.empty()) {
        return false;
      }

      if (!st.loop_started) {
        GMainContext *ctx = st.main_ctx;
        GMainLoop *loop = st.main_loop;
        st.loop_thread = std::thread([ctx, loop]() {
          g_main_context_push_thread_default(ctx);
          g_main_loop_run(loop);
          g_main_context_pop_thread_default(ctx);
        });
        st.loop_started = true;
      }

      out_bus_name = st.unique_bus_name;
      return true;
    }

    GDBusConnection *get_dbus_conn() {
      auto &st = rt();
      std::lock_guard lg {st.mutex};
      return st.dbus_conn;
    }

    void kwin_unload_script(GDBusConnection *conn, const char *plugin_name = KWIN_PLUGIN_NAME) {
      if (!conn) {
        return;
      }
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        "/Scripting",
        "org.kde.kwin.Scripting",
        "unloadScript",
        g_variant_new("(s)", plugin_name),
        G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE,
        500,
        nullptr,
        &err
      );
      if (reply) {
        g_variant_unref(reply);
      }
      if (err) {
        g_error_free(err);
      }
    }

    void kwin_stop_script(GDBusConnection *conn, int script_id) {
      if (!conn || script_id < 0) {
        return;
      }
      const std::string path = "/Scripting/Script" + std::to_string(script_id);
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        path.c_str(),
        "org.kde.kwin.Script",
        "stop",
        nullptr,
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        300,
        nullptr,
        &err
      );
      if (reply) {
        g_variant_unref(reply);
      }
      if (err) {
        g_error_free(err);
      }
    }

    int kwin_load_script(GDBusConnection *conn, const std::string &script_path, const char *plugin_name = KWIN_PLUGIN_NAME) {
      if (!conn) {
        return -1;
      }
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        "/Scripting",
        "org.kde.kwin.Scripting",
        "loadScript",
        g_variant_new("(ss)", script_path.c_str(), plugin_name),
        G_VARIANT_TYPE("(i)"),
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        nullptr,
        &err
      );
      if (!reply) {
        BOOST_LOG(warning) << "Sunbeam window placement: KWin loadScript failed: " << (err ? err->message : "unknown error");
        if (err) {
          g_error_free(err);
        }
        return -1;
      }
      gint32 script_id = -1;
      g_variant_get(reply, "(i)", &script_id);
      g_variant_unref(reply);
      return static_cast<int>(script_id);
    }

    bool kwin_run_script(GDBusConnection *conn, int script_id) {
      if (!conn || script_id < 0) {
        return false;
      }
      const std::string path = "/Scripting/Script" + std::to_string(script_id);
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        path.c_str(),
        "org.kde.kwin.Script",
        "run",
        nullptr,
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        nullptr,
        &err
      );
      if (!reply) {
        BOOST_LOG(warning) << "Sunbeam window placement: KWin script run failed: " << (err ? err->message : "unknown error");
        if (err) {
          g_error_free(err);
        }
        return false;
      }
      g_variant_unref(reply);
      return true;
    }

    std::string write_temp_script(const std::string &content, const char *prefix = "sunbeam-window-placement-") {
      const char *runtime_dir = std::getenv("XDG_RUNTIME_DIR");
      const fs::path dir = (runtime_dir && runtime_dir[0] != '\0') ? fs::path(runtime_dir) : fs::temp_directory_path();
      const fs::path path = dir / (std::string(prefix) + std::to_string(getpid()) + ".js");
      const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (fd < 0) {
        return {};
      }
      const char *ptr = content.data();
      std::size_t rem = content.size();
      while (rem > 0) {
        const ssize_t written = write(fd, ptr, rem);
        if (written <= 0) {
          close(fd);
          return {};
        }
        ptr += written;
        rem -= static_cast<std::size_t>(written);
      }
      close(fd);
      return path.string();
    }
  }  // namespace

  existing_route_result_t prepare_and_route_existing(
    const proc::ctx_t &app,
    std::string_view target_output
  ) {
    existing_route_result_t result;
    if (is_desktop_app(app) || target_output.empty()) {
      return result;
    }
    if (const char *disabled = std::getenv("SUNBEAM_DISABLE_WINDOW_PLACEMENT"); disabled && std::string_view(disabled) == "1") {
      return result;
    }

    stop();

    launch_spec_t spec = build_launch_spec(app, target_output);
    if (spec.kind == app_kind_t::desktop) {
      return result;
    }

    std::string bus_name;
    if (!ensure_dbus_started(bus_name)) {
      return result;
    }

    auto &st = rt();
    std::string scan_id;
    {
      std::lock_guard lg {st.mutex};
      ++st.scan_counter;
      scan_id = std::to_string(st.scan_counter);
      st.active_scan_id = scan_id;
      st.active_spec = spec;
      st.has_active_spec = true;
      st.scan_reported = false;
      st.scan_moved_count = 0;
      st.scan_already_count = 0;
      st.scan_minimized_count = 0;
    }

    kwin_script_params_t params;
    params.dbus_service = bus_name;
    params.dbus_path = DBUS_PATH;
    params.dbus_interface = DBUS_INTERFACE;
    params.scan_id = scan_id;
    params.target_output = std::string(target_output);
    if (spec.kind == app_kind_t::steam_game && !spec.steam_appid.empty()) {
      params.fast_steam_class = "steam_app_" + spec.steam_appid;
    } else if (spec.kind == app_kind_t::flatpak) {
      params.fast_flatpak_id = spec.flatpak_id;
    } else if (spec.kind == app_kind_t::steam_big_picture) {
      params.fast_big_picture = true;
      params.watch_existing_transitions = true;
    }

    const std::string script_path = write_temp_script(generate_kwin_script(params));
    if (script_path.empty()) {
      BOOST_LOG(warning) << "Sunbeam window placement: failed to write KWin helper script";
      stop();
      return result;
    }

    GDBusConnection *conn = get_dbus_conn();
    kwin_unload_script(conn);
    const int script_id = kwin_load_script(conn, script_path);
    if (script_id < 0) {
      std::error_code ec;
      fs::remove(script_path, ec);
      stop();
      return result;
    }

    {
      std::lock_guard lg {st.mutex};
      st.active_script_id = script_id;
      st.active_script_path = script_path;
    }

    if (!kwin_run_script(conn, script_id)) {
      stop();
      return result;
    }

    result.active = true;
    {
      std::unique_lock lk {st.mutex};
      if (st.scan_cv.wait_for(lk, 500ms, [&]() {
            return st.scan_reported || st.active_scan_id != scan_id;
          })) {
        if (st.scan_reported && st.active_scan_id == scan_id) {
          result.moved_count = st.scan_moved_count;
          result.already_on_target_count = st.scan_already_count;
          result.minimized_count = st.scan_minimized_count;
        }
      }
    }

    BOOST_LOG(info) << "Sunbeam window placement: armed for [" << app.name << "] -> [" << target_output
                    << "] (existing moved=" << result.moved_count
                    << ", alreadyOnTarget=" << result.already_on_target_count
                    << ", minimized=" << result.minimized_count << ")";
    return result;
  }

  void register_spawned_pid(int pid) {
    if (pid <= 0) {
      return;
    }
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    if (!st.has_active_spec) {
      return;
    }
    auto &pids = st.active_spec.spawned_pids;
    if (std::find(pids.begin(), pids.end(), pid) == pids.end()) {
      pids.push_back(pid);
    }
  }

  void stop() {
    auto &st = rt();
    int script_id = -1;
    std::string script_path;
    GDBusConnection *conn = nullptr;
    {
      std::lock_guard lg {st.mutex};
      st.has_active_spec = false;
      st.active_scan_id.clear();
      st.active_spec = {};
      st.scan_reported = false;
      st.scan_moved_count = 0;
      st.scan_already_count = 0;
      st.scan_minimized_count = 0;
      script_id = st.active_script_id;
      st.active_script_id = -1;
      script_path = std::move(st.active_script_path);
      st.active_script_path.clear();
      conn = st.dbus_conn;
    }
    st.scan_cv.notify_all();

    if (conn) {
      if (script_id >= 0) {
        kwin_stop_script(conn, script_id);
      }
      if (!script_path.empty() || script_id >= 0) {
        kwin_unload_script(conn);
      }
    }
    if (!script_path.empty()) {
      std::error_code ec;
      fs::remove(script_path, ec);
    }
  }

  close_app_result_t close_app(const proc::ctx_t &app) {
    close_app_result_t result;
    if (is_desktop_app(app)) {
      return result;
    }
    if (const char *disabled = std::getenv("SUNBEAM_DISABLE_WINDOW_PLACEMENT"); disabled && std::string_view(disabled) == "1") {
      return result;
    }

    auto &st = rt();
    launch_spec_t spec;
    {
      std::lock_guard lg {st.mutex};
      if (st.has_active_spec) {
        spec = st.active_spec;
      } else {
        spec = build_launch_spec(app, "");
      }
    }

    // Unload placement script first so it doesn't fight window closing.
    stop();

    if (spec.kind == app_kind_t::desktop) {
      return result;
    }

    std::vector<int> matched_pids;
    std::string bus_name;
    if (ensure_dbus_started(bus_name)) {
      std::string scan_id;
      {
        std::lock_guard lg {st.mutex};
        ++st.scan_counter;
        scan_id = "close-" + std::to_string(st.scan_counter);
        st.active_close_scan_id = scan_id;
        st.active_close_spec = spec;
        st.has_active_close_spec = true;
        st.close_reported = false;
        st.close_window_count = 0;
        st.close_matched_pids.clear();
      }

      close_kwin_script_params_t params;
      params.dbus_service = bus_name;
      params.dbus_path = DBUS_PATH;
      params.dbus_interface = DBUS_INTERFACE;
      params.scan_id = scan_id;

      const std::string script_path = write_temp_script(generate_close_kwin_script(params), "sunbeam-window-close-");
      GDBusConnection *conn = get_dbus_conn();
      int script_id = -1;
      if (!script_path.empty() && conn) {
        kwin_unload_script(conn, KWIN_CLOSE_PLUGIN_NAME);
        script_id = kwin_load_script(conn, script_path, KWIN_CLOSE_PLUGIN_NAME);
        if (script_id >= 0 && kwin_run_script(conn, script_id)) {
          std::unique_lock lk {st.mutex};
          st.close_cv.wait_for(lk, 1000ms, [&]() {
            return st.close_reported || st.active_close_scan_id != scan_id;
          });
          if (st.close_reported && st.active_close_scan_id == scan_id) {
            result.windows_closed = st.close_window_count;
            matched_pids = st.close_matched_pids;
          }
        }
      }

      {
        std::lock_guard lg {st.mutex};
        if (st.active_close_scan_id == scan_id) {
          st.has_active_close_spec = false;
          st.active_close_scan_id.clear();
          st.active_close_spec = {};
          st.close_reported = false;
          st.close_window_count = 0;
          st.close_matched_pids.clear();
        }
      }
      if (conn) {
        if (script_id >= 0) {
          kwin_stop_script(conn, script_id);
        }
        kwin_unload_script(conn, KWIN_CLOSE_PLUGIN_NAME);
      }
      if (!script_path.empty()) {
        std::error_code ec;
        fs::remove(script_path, ec);
      }
    }

    if (spec.kind != app_kind_t::steam_big_picture) {
      const int self_pid = static_cast<int>(getpid());
      const std::vector<int> target_pids = collect_close_target_pids(spec, matched_pids, capture_proc_snapshot(), self_pid);
      auto any_alive = [](const std::vector<int> &pids) {
        for (int pid : pids) {
          if (pid > 1 && kill(pid, 0) == 0) {
            return true;
          }
        }
        return false;
      };

      if (result.windows_closed > 0 && !target_pids.empty()) {
        const auto deadline = std::chrono::steady_clock::now() + 2000ms;
        while (std::chrono::steady_clock::now() < deadline && any_alive(target_pids)) {
          std::this_thread::sleep_for(100ms);
        }
      }

      const std::vector<int> remaining = collect_close_target_pids(spec, matched_pids, capture_proc_snapshot(), self_pid);
      std::vector<int> signaled;
      for (int pid : remaining) {
        if (pid > 1 && kill(pid, SIGTERM) == 0) {
          ++result.pids_signaled;
          signaled.push_back(pid);
          BOOST_LOG(info) << "Sunbeam close app: sent SIGTERM to pid=" << pid;
        }
      }

      if (!signaled.empty()) {
        const auto deadline = std::chrono::steady_clock::now() + 1000ms;
        while (std::chrono::steady_clock::now() < deadline && any_alive(signaled)) {
          std::this_thread::sleep_for(100ms);
        }
      }
    }

    BOOST_LOG(info) << "Sunbeam close app: [" << app.name << "] windows_closed=" << result.windows_closed
                    << " pids_signaled=" << result.pids_signaled;
    return result;
  }

  void shutdown() {
    stop();
    auto &st = rt();
    GMainLoop *loop = nullptr;
    GMainContext *ctx = nullptr;
    std::thread thread;
    GDBusConnection *conn = nullptr;
    GDBusNodeInfo *introspection = nullptr;
    guint reg_id = 0;
    {
      std::lock_guard lg {st.mutex};
      reg_id = st.registration_id;
      st.registration_id = 0;
      loop = st.main_loop;
      st.main_loop = nullptr;
      ctx = st.main_ctx;
      st.main_ctx = nullptr;
      if (st.loop_started) {
        thread = std::move(st.loop_thread);
        st.loop_started = false;
      }
      conn = st.dbus_conn;
      st.dbus_conn = nullptr;
      introspection = st.introspection;
      st.introspection = nullptr;
    }

    if (conn && reg_id > 0) {
      g_dbus_connection_unregister_object(conn, reg_id);
    }
    if (loop && ctx) {
      g_main_context_invoke(
        ctx,
        [](gpointer data) -> gboolean {
          g_main_loop_quit(static_cast<GMainLoop *>(data));
          return G_SOURCE_REMOVE;
        },
        loop
      );
    }
    if (thread.joinable()) {
      thread.join();
    }
    if (loop) {
      g_main_loop_unref(loop);
    }
    if (ctx) {
      g_main_context_unref(ctx);
    }
    if (introspection) {
      g_dbus_node_info_unref(introspection);
    }
    if (conn) {
      g_object_unref(conn);
    }
  }
#else
  existing_route_result_t prepare_and_route_existing(
    const proc::ctx_t & /*app*/,
    std::string_view /*target_output*/
  ) {
    return {};
  }

  void register_spawned_pid(int /*pid*/) {
  }

  void stop() {
  }

  close_app_result_t close_app(const proc::ctx_t & /*app*/) {
    return {};
  }

  void shutdown() {
  }
#endif
}  // namespace sunbeam::window_placement
