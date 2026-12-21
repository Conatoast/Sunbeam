/**
 * @file tests/unit/test_sunbeam_window_placement.cpp
 * @brief Test src/sunbeam_window_placement.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

// local includes
#include <src/process.h>
#include <src/sunbeam_window_placement.h>

namespace fs = std::filesystem;
namespace wp = sunbeam::window_placement;

namespace {
  struct temp_dir_t {
    fs::path path;

    explicit temp_dir_t(const std::string &tag) {
      const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
      path = fs::temp_directory_path() / ("sunbeam_wp_test_" + tag + "_" + std::to_string(stamp));
      fs::create_directories(path);
    }

    ~temp_dir_t() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  };

  void write_text_file(const fs::path &p, const std::string &content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
  }

  wp::window_info_t make_normal_window(
    int pid,
    const std::string &cls,
    const std::string &caption,
    const std::string &desktop_file = ""
  ) {
    wp::window_info_t w;
    w.internal_id = "{win-" + std::to_string(pid) + "-" + cls + "}";
    w.pid = pid;
    w.resource_class = cls;
    w.resource_name = cls;
    w.desktop_file_name = desktop_file;
    w.caption = caption;
    w.output_name = "DP-2";
    w.normal_window = true;
    w.moveable_across_screens = true;
    return w;
  }
}  // namespace

TEST(SunbeamWindowPlacementTests, DesktopAppDetected) {
  proc::ctx_t desktop;
  desktop.name = "Desktop";
  EXPECT_TRUE(wp::is_desktop_app(desktop));

  proc::ctx_t low_res;
  low_res.name = "Low Res Desktop";
  low_res.prep_cmds.push_back({"xrandr --output HDMI-1 --mode 1920x1080", "xrandr --output HDMI-1 --mode 1920x1200", false});
  EXPECT_TRUE(wp::is_desktop_app(low_res));

  const auto spec = wp::build_launch_spec(low_res, "Virtual-Stream");
  EXPECT_EQ(spec.kind, wp::app_kind_t::desktop);

  wp::proc_snapshot_t procs;
  const auto win = make_normal_window(1234, "firefox", "Desktop");
  EXPECT_FALSE(wp::match_window(spec, win, procs).matched);
}

TEST(SunbeamWindowPlacementTests, SteamGameSpecAndManifestResolution) {
  temp_dir_t steam_root("steam_root");
  temp_dir_t second_lib("steam_lib2");

  write_text_file(
    steam_root.path / "steamapps" / "libraryfolders.vdf",
    "\"libraryfolders\"\n{\n"
    "\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" + steam_root.path.generic_string() + "\"\n\t}\n"
    "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" + second_lib.path.generic_string() + "\"\n\t}\n"
    "}\n"
  );
  write_text_file(
    second_lib.path / "steamapps" / "appmanifest_1158310.acf",
    "\"AppState\"\n{\n"
    "\t\"appid\"\t\t\"1158310\"\n"
    "\t\"name\"\t\t\"Crusader Kings III\"\n"
    "\t\"installdir\"\t\t\"Crusader Kings III\"\n"
    "}\n"
  );

  proc::ctx_t ck3;
  ck3.name = "Crusader Kings III";
  ck3.detached = {"setsid steam steam://rungameid/1158310"};

  wp::steam_lookup_options_t opts;
  opts.steam_roots = {steam_root.path};

  const auto spec = wp::build_launch_spec(ck3, "Virtual-Stream", opts);
  EXPECT_EQ(spec.kind, wp::app_kind_t::steam_game);
  EXPECT_EQ(spec.steam_appid, "1158310");
  EXPECT_EQ(spec.steam_install_dir, "Crusader Kings III");
  EXPECT_EQ(spec.steam_manifest_name, "Crusader Kings III");
  EXPECT_EQ(spec.target_output, "Virtual-Stream");
}

TEST(SunbeamWindowPlacementTests, SteamGameMatchesExistingLauncherAndGameTree) {
  wp::launch_spec_t spec;
  spec.kind = wp::app_kind_t::steam_game;
  spec.app_name = "Crusader Kings III";
  spec.target_output = "Virtual-Stream";
  spec.steam_appid = "1158310";
  spec.steam_install_dir = "Crusader Kings III";
  spec.steam_manifest_name = "Crusader Kings III";

  wp::proc_snapshot_t procs;
  // Simulate Steam reaper -> bwrap -> Paradox Launcher wrapper -> Electron Launcher (with empty environ)
  procs.by_pid[1000] = {1000, 900, "/home/u/.local/share/Steam/steamrt64/reaper", "", "reaper SteamLaunch AppId=1158310 -- dowser", "1158310"};
  procs.by_pid[1001] = {1001, 1000, "/usr/bin/bwrap", "", "srt-bwrap --args 26 pv-adverb", ""};
  procs.by_pid[1002] = {1002, 1001, "/usr/bin/bash", "", "/bin/sh /home/u/.paradoxlauncher/Paradox Launcher --gameDir /home/u/.local/share/Steam/steamapps/common/Crusader Kings III/launcher", ""};
  procs.by_pid[1003] = {1003, 1002, "/home/u/.paradoxlauncher/Launcher", "", "/home/u/.paradoxlauncher/Launcher --no-sandbox", ""};

  // Direct env match
  procs.by_pid[2000] = {2000, 1, "/some/game", "", "/some/game", "1158310"};

  // Install dir match without appid env
  procs.by_pid[2100] = {2100, 1, "/home/u/.local/share/Steam/steamapps/common/Crusader Kings III/binaries/ck3", "", "ck3", ""};

  // Different Steam game with prefix-colliding AppId=11583100
  procs.by_pid[3000] = {3000, 900, "/home/u/.local/share/Steam/steamrt64/reaper", "", "reaper SteamLaunch AppId=11583100 -- other", ""};
  procs.by_pid[3001] = {3001, 3000, "/some/other/game", "", "/some/other/game", ""};

  // Main Steam desktop client process
  procs.by_pid[900] = {900, 1, "/home/u/.local/share/Steam/steamrt64/steam", "", "steam", ""};

  // 1. Proton/Wine class match
  EXPECT_TRUE(wp::match_window(spec, make_normal_window(5555, "steam_app_1158310", "CK3"), procs).matched);

  // 2. Descendant PID of reaper AppId=1158310 with empty environ (Paradox Launcher case)
  const auto launcher_match = wp::match_window(spec, make_normal_window(1003, "Paradox Launcher", "Paradox Launcher"), procs);
  EXPECT_TRUE(launcher_match.matched);

  // 3. Direct SteamAppId env match
  const auto env_match = wp::match_window(spec, make_normal_window(2000, "ck3", "Crusader Kings III"), procs);
  EXPECT_TRUE(env_match.matched);
  EXPECT_EQ(env_match.reason, "proc_steam_appid_env");

  // 4. installdir match
  const auto dir_match = wp::match_window(spec, make_normal_window(2100, "ck3", "CK3"), procs);
  EXPECT_TRUE(dir_match.matched);
  EXPECT_EQ(dir_match.reason, "proc_steam_installdir");

  // 5. Prefix-colliding AppId=11583100 must NOT match
  EXPECT_FALSE(wp::match_window(spec, make_normal_window(3001, "othergame", "Other Game"), procs).matched);

  // 6. Main Steam desktop client must NOT match
  EXPECT_FALSE(wp::match_window(spec, make_normal_window(900, "steam", "Steam"), procs).matched);
  EXPECT_FALSE(wp::match_window(spec, make_normal_window(900, "steamwebhelper", "Crusader Kings III"), procs).matched);

  // 7. Browser tab titled after the game must NOT match even while game is running
  EXPECT_FALSE(wp::match_window(spec, make_normal_window(4000, "firefox", "Crusader Kings III Wiki - Mozilla Firefox"), procs).matched);

  // 8. XWayland window with pid=0 and matching title DOES match via caption fallback
  EXPECT_TRUE(wp::match_window(spec, make_normal_window(0, "unknown_game", "Crusader Kings III"), procs).matched);
}

TEST(SunbeamWindowPlacementTests, SteamBigPictureMatching) {
  proc::ctx_t bp;
  bp.name = "Steam Big Picture";
  bp.detached = {"setsid steam steam://open/bigpicture"};

  const auto spec = wp::build_launch_spec(bp, "Virtual-Stream");
  EXPECT_EQ(spec.kind, wp::app_kind_t::steam_big_picture);

  wp::proc_snapshot_t procs;

  auto bp_title = make_normal_window(900, "steamwebhelper", "Steam Big Picture Mode");
  EXPECT_TRUE(wp::match_window(spec, bp_title, procs).matched);

  auto steam_fs = make_normal_window(900, "steamwebhelper", "Steam");
  steam_fs.full_screen = true;
  EXPECT_TRUE(wp::match_window(spec, steam_fs, procs).matched);

  auto steam_windowed = make_normal_window(900, "steamwebhelper", "Steam");
  steam_windowed.full_screen = false;
  EXPECT_FALSE(wp::match_window(spec, steam_windowed, procs).matched);
}

TEST(SunbeamWindowPlacementTests, FlatpakAndGenericAppMatching) {
  // Flatpak
  proc::ctx_t discord;
  discord.name = "Discord";
  discord.detached = {"setsid flatpak run --branch=stable com.discordapp.Discord"};
  const auto fp_spec = wp::build_launch_spec(discord, "Virtual-Stream");
  EXPECT_EQ(fp_spec.kind, wp::app_kind_t::flatpak);
  EXPECT_EQ(fp_spec.flatpak_id, "com.discordapp.Discord");

  wp::proc_snapshot_t procs;
  EXPECT_TRUE(wp::match_window(fp_spec, make_normal_window(111, "other", "Discord", "com.discordapp.Discord.desktop"), procs).matched);
  EXPECT_TRUE(wp::match_window(fp_spec, make_normal_window(111, "discord", "Friends"), procs).matched);
  EXPECT_FALSE(wp::match_window(fp_spec, make_normal_window(222, "firefox", "News"), procs).matched);

  // Generic with env wrapper
  proc::ctx_t ff;
  ff.name = "Web Browser";
  ff.detached = {"setsid env FOO=1 /usr/bin/firefox --new-window"};
  const auto ff_spec = wp::build_launch_spec(ff, "Virtual-Stream");
  EXPECT_EQ(ff_spec.kind, wp::app_kind_t::generic);
  ASSERT_FALSE(ff_spec.exe_basenames.empty());
  EXPECT_EQ(ff_spec.exe_basenames[0], "firefox");

  procs.by_pid[500] = {500, 1, "/usr/lib/firefox/firefox", "", "/usr/lib/firefox/firefox", ""};
  EXPECT_TRUE(wp::match_window(ff_spec, make_normal_window(500, "customclass", "Home"), procs).matched);
  EXPECT_TRUE(wp::match_window(ff_spec, make_normal_window(600, "firefox", "Home"), procs).matched);
  EXPECT_TRUE(wp::match_window(ff_spec, make_normal_window(600, "x", "Home", "firefox.desktop"), procs).matched);

  // Spawned PID tree matching
  auto spawned_spec = ff_spec;
  spawned_spec.spawned_pids = {700};
  procs.by_pid[700] = {700, 1, "/usr/bin/launcher", "", "launcher", ""};
  procs.by_pid[701] = {701, 700, "/usr/bin/app-bin", "", "app-bin", ""};
  EXPECT_TRUE(wp::match_window(spawned_spec, make_normal_window(701, "weirdclass", "Untitled"), procs).matched);

  // Generic wrappers must not produce matchable exe basenames
  proc::ctx_t wrapped;
  wrapped.name = "Custom Tool";
  wrapped.detached = {"setsid sh -c 'python3 /opt/mytool.py'"};
  const auto wrapped_spec = wp::build_launch_spec(wrapped, "Virtual-Stream");
  EXPECT_TRUE(wrapped_spec.exe_basenames.empty());
  EXPECT_FALSE(wp::match_window(wrapped_spec, make_normal_window(800, "konsole", "Terminal"), procs).matched);
}

TEST(SunbeamWindowPlacementTests, ExcludedWindowTypesIgnored) {
  wp::launch_spec_t spec;
  spec.kind = wp::app_kind_t::generic;
  spec.app_name = "Firefox";
  spec.exe_basenames = {"firefox"};

  wp::proc_snapshot_t procs;
  auto win = make_normal_window(123, "firefox", "Firefox");
  win.excluded_type = true;
  EXPECT_FALSE(wp::match_window(spec, win, procs).matched);

  win.excluded_type = false;
  win.normal_window = false;
  win.dialog = false;
  win.splash = false;
  EXPECT_FALSE(wp::match_window(spec, win, procs).matched);

  win.normal_window = true;
  win.moveable_across_screens = false;
  win.full_screen = false;
  EXPECT_FALSE(wp::match_window(spec, win, procs).matched);
}

TEST(SunbeamWindowPlacementTests, GeneratedKWinScriptSanity) {
  wp::kwin_script_params_t params;
  params.dbus_service = ":1.42";
  params.dbus_path = "/dev/lizardbyte/sunbeam/WindowPlacement";
  params.dbus_interface = "dev.lizardbyte.sunbeam.WindowPlacement";
  params.scan_id = "7";
  params.target_output = "Virtual-\"Stream\"\\1";
  params.fast_steam_class = "steam_app_1158310";
  params.fast_big_picture = false;
  params.watch_existing_transitions = false;

  const std::string js = wp::generate_kwin_script(params);
  EXPECT_NE(js.find("workspace.sendClientToScreen"), std::string::npos);
  EXPECT_NE(js.find("callDBus"), std::string::npos);
  EXPECT_NE(js.find("workspace.windowAdded"), std::string::npos);
  EXPECT_NE(js.find("outputChanged"), std::string::npos);
  EXPECT_NE(js.find("\"Virtual-\\\"Stream\\\"\\\\1\""), std::string::npos);
  EXPECT_NE(js.find("\"steam_app_1158310\""), std::string::npos);
  EXPECT_NE(js.find("\":1.42\""), std::string::npos);
  EXPECT_NE(js.find("minimized"), std::string::npos);
  EXPECT_NE(js.find("minimizable"), std::string::npos);
  EXPECT_NE(js.find("res.minimize"), std::string::npos);
  EXPECT_NE(js.find("minimizedCount"), std::string::npos);
}

TEST(SunbeamWindowPlacementTests, CloseKwinScriptContainsRequiredSymbols) {
  wp::close_kwin_script_params_t params;
  params.dbus_service = ":1.99";
  params.dbus_path = "/dev/lizardbyte/sunbeam/WindowPlacement";
  params.dbus_interface = "dev.lizardbyte.sunbeam.WindowPlacement";
  params.scan_id = "close-12";

  const std::string js = wp::generate_close_kwin_script(params);
  EXPECT_NE(js.find("EvaluateClose"), std::string::npos);
  EXPECT_NE(js.find("ReportCloseResult"), std::string::npos);
  EXPECT_NE(js.find("closeWindow()"), std::string::npos);
  EXPECT_NE(js.find("\":1.99\""), std::string::npos);
  EXPECT_NE(js.find("\"/dev/lizardbyte/sunbeam/WindowPlacement\""), std::string::npos);
  EXPECT_NE(js.find("\"dev.lizardbyte.sunbeam.WindowPlacement\""), std::string::npos);
  EXPECT_NE(js.find("\"close-12\""), std::string::npos);
}

TEST(SunbeamWindowPlacementTests, CollectCloseTargetPidsFiltersSteamAndSystemProcesses) {
  wp::proc_snapshot_t procs;
  // Protected processes
  procs.by_pid[100] = {100, 1, "/usr/bin/plasmashell", "", "plasmashell", ""};
  procs.by_pid[101] = {101, 1, "/home/u/.local/bin/sunbeam", "", "sunbeam", ""};
  procs.by_pid[102] = {102, 1, "/home/u/.local/bin/sunbeam", "", "sunbeam", ""};  // self_pid
  procs.by_pid[900] = {900, 1, "/home/u/.local/share/Steam/steamrt64/steam", "", "steam", ""};
  procs.by_pid[901] = {901, 900, "/home/u/.local/share/Steam/steamrt64/steamwebhelper", "", "steamwebhelper", ""};

  // Steam game 1158310 + Paradox Launcher
  procs.by_pid[1000] = {1000, 900, "/home/u/.local/share/Steam/steamrt64/reaper", "", "reaper SteamLaunch AppId=1158310 -- dowser", "1158310"};
  procs.by_pid[1003] = {1003, 1000, "/home/u/.paradoxlauncher/Launcher", "", "/home/u/.paradoxlauncher/Launcher --no-sandbox", ""};
  procs.by_pid[2100] = {2100, 1, "/home/u/.local/share/Steam/steamapps/common/Crusader Kings III/binaries/ck3", "", "ck3", ""};

  // Other Steam game
  procs.by_pid[3000] = {3000, 900, "/home/u/.local/share/Steam/steamrt64/reaper", "", "reaper SteamLaunch AppId=11583100 -- other", ""};
  procs.by_pid[3001] = {3001, 3000, "/some/other/game", "", "/some/other/game", ""};

  // 1. Steam game includes game + launcher + non-protected matched window pid, excludes Steam/system/self/other games
  wp::launch_spec_t steam_spec;
  steam_spec.kind = wp::app_kind_t::steam_game;
  steam_spec.steam_appid = "1158310";
  steam_spec.steam_install_dir = "Crusader Kings III";
  steam_spec.spawned_pids = {1003};
  const auto steam_pids = wp::collect_close_target_pids(steam_spec, {900, 901, 100, 101, 102, 1003, 2100}, procs, 102);
  EXPECT_EQ(steam_pids, (std::vector<int> {1000, 1003, 2100}));

  // 2. Steam Big Picture returns empty even with matched window pids
  wp::launch_spec_t bp_spec;
  bp_spec.kind = wp::app_kind_t::steam_big_picture;
  EXPECT_TRUE(wp::collect_close_target_pids(bp_spec, {901}, procs, 102).empty());

  // 3. Desktop returns empty
  wp::launch_spec_t desktop_spec;
  desktop_spec.kind = wp::app_kind_t::desktop;
  EXPECT_TRUE(wp::collect_close_target_pids(desktop_spec, {2100}, procs, 102).empty());

  // 4. Flatpak returns matching cmdline + spawned descendants, excludes protected processes
  procs.by_pid[4000] = {4000, 1, "/usr/bin/bwrap", "", "bwrap --args 12 -- org.mozilla.firefox", ""};
  procs.by_pid[4001] = {4001, 4000, "/app/lib/firefox/firefox", "", "firefox", ""};
  wp::launch_spec_t fp_spec;
  fp_spec.kind = wp::app_kind_t::flatpak;
  fp_spec.flatpak_id = "org.mozilla.firefox";
  fp_spec.spawned_pids = {4000};
  const auto fp_pids = wp::collect_close_target_pids(fp_spec, {100, 4001}, procs, 102);
  EXPECT_EQ(fp_pids, (std::vector<int> {4000, 4001}));

  // 5. Generic returns spawned PIDs and descendants, excludes protected processes
  procs.by_pid[5000] = {5000, 1, "/usr/bin/mytool", "", "mytool", ""};
  procs.by_pid[5001] = {5001, 5000, "/usr/bin/mytool-helper", "", "mytool-helper", ""};
  wp::launch_spec_t gen_spec;
  gen_spec.kind = wp::app_kind_t::generic;
  gen_spec.spawned_pids = {5000};
  const auto gen_pids = wp::collect_close_target_pids(gen_spec, {101, 5001}, procs, 102);
  EXPECT_EQ(gen_pids, (std::vector<int> {5000, 5001}));
}

TEST(SunbeamWindowPlacementTests, MinimizeOtherWindowsOnTargetBeforeLaunch) {
  wp::launch_spec_t ck3_spec;
  ck3_spec.kind = wp::app_kind_t::steam_game;
  ck3_spec.app_name = "Crusader Kings III";
  ck3_spec.target_output = "Virtual-Stream";
  ck3_spec.steam_appid = "1158310";

  wp::proc_snapshot_t procs;

  // Unrelated normal window on Virtual-Stream -> minimize
  auto other_app = make_normal_window(200, "firefox", "Mozilla Firefox");
  other_app.output_name = "Virtual-Stream";
  EXPECT_TRUE(wp::should_minimize_on_target(ck3_spec, other_app, procs));

  // Unrelated dialog on Virtual-Stream -> minimize
  auto other_dialog = make_normal_window(201, "kate", "Save File");
  other_dialog.normal_window = false;
  other_dialog.dialog = true;
  other_dialog.output_name = "Virtual-Stream";
  EXPECT_TRUE(wp::should_minimize_on_target(ck3_spec, other_dialog, procs));

  // Window on another physical monitor -> do NOT minimize
  auto on_physical = make_normal_window(202, "firefox", "Mozilla Firefox");
  on_physical.output_name = "DP-2";
  EXPECT_FALSE(wp::should_minimize_on_target(ck3_spec, on_physical, procs));

  // Excluded window (dock/panel/popup) -> do NOT minimize
  auto panel = make_normal_window(203, "plasmashell", "Panel");
  panel.output_name = "Virtual-Stream";
  panel.excluded_type = true;
  EXPECT_FALSE(wp::should_minimize_on_target(ck3_spec, panel, procs));

  // Already minimized window -> do NOT minimize
  auto already_min = make_normal_window(204, "konsole", "Terminal");
  already_min.output_name = "Virtual-Stream";
  already_min.minimized = true;
  EXPECT_FALSE(wp::should_minimize_on_target(ck3_spec, already_min, procs));

  // Non-minimizable window -> do NOT minimize
  auto unmin = make_normal_window(205, "konsole", "Terminal");
  unmin.output_name = "Virtual-Stream";
  unmin.minimizable = false;
  EXPECT_FALSE(wp::should_minimize_on_target(ck3_spec, unmin, procs));

  // Window belonging to the launching app (CK3) -> do NOT minimize
  auto ck3_win = make_normal_window(206, "steam_app_1158310", "Crusader Kings III");
  ck3_win.output_name = "Virtual-Stream";
  EXPECT_FALSE(wp::should_minimize_on_target(ck3_spec, ck3_win, procs));

  // Desktop spec -> do NOT minimize anything
  wp::launch_spec_t desktop_spec;
  desktop_spec.kind = wp::app_kind_t::desktop;
  desktop_spec.target_output = "Virtual-Stream";
  EXPECT_FALSE(wp::should_minimize_on_target(desktop_spec, other_app, procs));
}
