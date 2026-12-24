/**
 * @file src/sunbeam_window_matcher.cpp
 * @brief App launch spec resolution, window matching predicates, and JSON window deserialization.
 */

// standard includes
#include <algorithm>
#include <cctype>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/program_options/parsers.hpp>
#include <nlohmann/json.hpp>

// local includes
#include "sunbeam_proc_tree.h"
#include "sunbeam_steam_manifest.h"
#include "sunbeam_window_matcher.h"

namespace sunbeam::window_placement {
  namespace {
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

    std::string strip_desktop_suffix(std::string_view name) {
      std::string lower = matcher::to_lower_copy(name);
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

    std::optional<std::string> extract_steam_appid_from_url(std::string_view cmd) {
      const std::string lower = matcher::to_lower_copy(cmd);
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

    void resolve_steam_manifest(
      const std::string &appid,
      const steam_lookup_options_t &opts,
      std::string &out_install_dir,
      std::string &out_manifest_name
    ) {
      if (const auto manifest = sunbeam::steam_manifest::resolve_app_manifest(appid, opts.steam_roots)) {
        out_install_dir = manifest->install_dir;
        out_manifest_name = manifest->name;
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
        const std::string base = matcher::basename_lower(tokens[idx]);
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

      const std::string base = matcher::basename_lower(tokens[idx]);

      if (allow_shell_unwrap && is_shell_name(base) && idx + 2 < tokens.size() && tokens[idx + 1] == "-c") {
        parse_generic_or_flatpak_command(tokens[idx + 2], spec, false);
        return;
      }

      if (base == "flatpak" && idx + 1 < tokens.size() && matcher::to_lower_copy(tokens[idx + 1]) == "run") {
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
          push_unique(spec.exe_paths, matcher::to_lower_copy(tokens[idx]));
        }
        push_unique(spec.exe_basenames, base);
      }
    }

    bool caption_matches_name(std::string_view lower_caption, std::string_view name) {
      if (lower_caption.empty()) {
        return false;
      }
      const std::string lower_name = matcher::to_lower_copy(trim_copy(name));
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
      const std::string install_dir_lower = matcher::to_lower_copy(spec.steam_install_dir);
      for (const auto &[_, entry] : procs.by_pid) {
        if (entry.steam_app_id == spec.steam_appid) {
          return true;
        }
        if (matcher::contains_appid_token(entry.cmdline, spec.steam_appid)) {
          return true;
        }
        if (!install_dir_lower.empty()) {
          if (matcher::contains_install_dir(entry.cmdline, install_dir_lower) ||
              matcher::contains_install_dir(entry.exe, install_dir_lower) ||
              matcher::contains_install_dir(entry.cwd, install_dir_lower)) {
            return true;
          }
        }
      }
      return false;
    }

    std::string last_dot_segment_lower(std::string_view id) {
      const auto pos = id.rfind('.');
      if (pos == std::string_view::npos || pos + 1 >= id.size()) {
        return {};
      }
      return matcher::to_lower_copy(id.substr(pos + 1));
    }

    bool is_eligible_window(const window_info_t &win) {
      if (win.excluded_type) {
        return false;
      }
      if (!(win.normal_window || win.dialog || win.splash)) {
        return false;
      }
      if (!win.moveable_across_screens && !win.full_screen) {
        return false;
      }
      return true;
    }
  }  // namespace

  namespace matcher {
    std::string to_lower_copy(std::string_view s) {
      std::string out(s);
      std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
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

    bool may_match_steam_caption_fallback(const launch_spec_t &spec, const window_info_t &win) {
      if (spec.kind != app_kind_t::steam_game || win.pid <= 0 || !is_eligible_window(win)) {
        return false;
      }
      const std::string lower_class = to_lower_copy(win.resource_class);
      const std::string lower_name = to_lower_copy(win.resource_name);
      if (is_steam_client_class(lower_class) || is_steam_client_class(lower_name) ||
          is_known_non_game_shell_or_browser(lower_class)) {
        return false;
      }
      const std::string lower_caption = to_lower_copy(trim_copy(win.caption));
      return caption_matches_name(lower_caption, spec.app_name) ||
             caption_matches_name(lower_caption, spec.steam_manifest_name);
    }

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
  }  // namespace matcher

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
      if (matcher::to_lower_copy(cmd).find("steam://open/bigpicture") != std::string::npos) {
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
    if (spec.kind == app_kind_t::desktop || !is_eligible_window(win)) {
      return {false, {}};
    }

    const std::string lower_class = matcher::to_lower_copy(win.resource_class);
    const std::string lower_name = matcher::to_lower_copy(win.resource_name);
    const std::string lower_desktop = strip_desktop_suffix(win.desktop_file_name);
    const std::string lower_caption = matcher::to_lower_copy(trim_copy(win.caption));

    switch (spec.kind) {
      case app_kind_t::desktop:
        return {false, {}};

      case app_kind_t::steam_game:
        {
          if (!spec.steam_appid.empty()) {
            const std::string steam_cls = "steam_app_" + matcher::to_lower_copy(spec.steam_appid);
            if (lower_class == steam_cls || lower_name == steam_cls) {
              return {true, "steam_app_class"};
            }
          }

          const bool is_steam_client = is_steam_client_class(lower_class) || is_steam_client_class(lower_name);
          if (!is_steam_client && win.pid > 0) {
            const std::string install_dir_lower = matcher::to_lower_copy(spec.steam_install_dir);
            if (sunbeam::proc_tree::has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return !spec.steam_appid.empty() && e.steam_app_id == spec.steam_appid;
                })) {
              return {true, "proc_steam_appid_env"};
            }
            if (sunbeam::proc_tree::has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return matcher::contains_appid_token(e.cmdline, spec.steam_appid);
                })) {
              return {true, "proc_reaper_appid"};
            }
            if (!install_dir_lower.empty() && sunbeam::proc_tree::has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return matcher::contains_install_dir(e.cmdline, install_dir_lower) ||
                         matcher::contains_install_dir(e.exe, install_dir_lower) ||
                         matcher::contains_install_dir(e.cwd, install_dir_lower);
                })) {
              return {true, "proc_steam_installdir"};
            }
            if (!spec.spawned_pids.empty() && sunbeam::proc_tree::has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                  return matcher::is_spawned_pid(spec, e.pid) && !matcher::is_steam_process_entry(e);
                })) {
              return {true, "spawned_pid_tree"};
            }
          }

          // Caption fallback strictly for XWayland/Wine/Proton windows where pid is missing or the game is confirmed running.
          if (!is_steam_client && !is_known_non_game_shell_or_browser(lower_class)) {
            if (caption_matches_name(lower_caption, spec.app_name) ||
                caption_matches_name(lower_caption, spec.steam_manifest_name)) {
              const bool allow_caption = (win.pid <= 0) || has_running_steam_game_process(spec, procs);
              if (allow_caption) {
                return {true, "steam_caption_fallback"};
              }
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
          const std::string lower_fp = matcher::to_lower_copy(spec.flatpak_id);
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
          if (win.pid > 0 && sunbeam::proc_tree::has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                if (matcher::is_spawned_pid(spec, e.pid)) {
                  return true;
                }
                return !lower_fp.empty() && matcher::to_lower_copy(e.cmdline).find(lower_fp) != std::string::npos;
              })) {
            return {true, "flatpak_proc"};
          }
          return {false, {}};
        }

      case app_kind_t::generic:
        {
          if (win.pid > 0 && !spec.spawned_pids.empty() &&
              sunbeam::proc_tree::has_ancestor_matching(win.pid, procs, [&](const proc_entry_t &e) {
                return matcher::is_spawned_pid(spec, e.pid);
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
                if (!it->second.exe.empty() && matcher::basename_lower(it->second.exe) == base) {
                  return true;
                }
                if (matcher::first_cmdline_token_basename_lower(it->second.cmdline) == base) {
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
}  // namespace sunbeam::window_placement
