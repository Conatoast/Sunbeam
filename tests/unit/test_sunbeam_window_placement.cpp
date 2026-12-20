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
    "\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" + steam_root.path.string() + "\"\n\t}\n"
    "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" + second_lib.path.string() + "\"\n\t}\n"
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
}
