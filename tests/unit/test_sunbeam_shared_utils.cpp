/**
 * @file tests/unit/test_sunbeam_shared_utils.cpp
 * @brief Unit tests for shared Sunbeam C++ infrastructure primitives:
 *        sunbeam_grace_timer, sunbeam_steam_manifest, sunbeam_kscreen, sunbeam_process_util.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

// local includes
#include <src/sunbeam_grace_timer.h>
#include <src/sunbeam_kscreen.h>
#include <src/sunbeam_process_util.h>
#include <src/sunbeam_steam_manifest.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

TEST(SunbeamSharedUtilsTests, GraceTimerFiresAfterShortDelay) {
  sunbeam::grace_timer_t timer;
  EXPECT_FALSE(timer.is_armed());

  std::mutex mtx;
  std::condition_variable cv;
  int fired_count = 0;

  timer.schedule(40ms, [&]() {
    {
      std::lock_guard lg {mtx};
      ++fired_count;
    }
    cv.notify_all();
  });
  EXPECT_TRUE(timer.is_armed());

  std::unique_lock lk {mtx};
  ASSERT_TRUE(cv.wait_for(lk, 1000ms, [&]() {
    return fired_count == 1;
  }));
  EXPECT_EQ(fired_count, 1);
  EXPECT_FALSE(timer.is_armed());
}

TEST(SunbeamSharedUtilsTests, GraceTimerCancelsCleanlyBeforeFiring) {
  sunbeam::grace_timer_t timer;
  std::atomic<int> fired {0};

  timer.schedule(60ms, [&]() {
    fired.fetch_add(1, std::memory_order_relaxed);
  });
  EXPECT_TRUE(timer.is_armed());

  timer.cancel();
  EXPECT_FALSE(timer.is_armed());

  std::this_thread::sleep_for(120ms);
  EXPECT_EQ(fired.load(std::memory_order_relaxed), 0);
}

TEST(SunbeamSharedUtilsTests, GraceTimerReschedulesAndAllowsCancelInsideCallback) {
  sunbeam::grace_timer_t timer;
  std::atomic<int> first_fired {0};
  std::atomic<int> second_fired {0};
  std::mutex mtx;
  std::condition_variable cv;

  timer.schedule(50ms, [&]() {
    first_fired.fetch_add(1, std::memory_order_relaxed);
  });
  EXPECT_TRUE(timer.is_armed());

  timer.schedule(60ms, [&]() {
    timer.cancel();  // Must not deadlock when invoked from inside callback
    EXPECT_FALSE(timer.is_armed());
    second_fired.fetch_add(1, std::memory_order_relaxed);
    cv.notify_all();
  });

  std::unique_lock lk {mtx};
  ASSERT_TRUE(cv.wait_for(lk, 1000ms, [&]() {
    return second_fired.load(std::memory_order_relaxed) == 1;
  }));
  std::this_thread::sleep_for(40ms);
  EXPECT_EQ(first_fired.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(second_fired.load(std::memory_order_relaxed), 1);
}

TEST(SunbeamSharedUtilsTests, GraceTimerDestroysSafelyWhileArmed) {
  std::atomic<int> fired {0};
  const auto start = std::chrono::steady_clock::now();
  {
    sunbeam::grace_timer_t timer;
    timer.schedule(std::chrono::seconds(30), [&]() {
      fired.fetch_add(1, std::memory_order_relaxed);
    });
    EXPECT_TRUE(timer.is_armed());
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_LT(elapsed, 1000ms);
  EXPECT_EQ(fired.load(std::memory_order_relaxed), 0);
}

TEST(SunbeamSharedUtilsTests, SteamManifestParsesVdfAndAcf) {
  // Single line VDF key-value parsing
  const auto kv = sunbeam::steam_manifest::parse_vdf_kv("  \"path\" \t \"/mnt/games/SteamLibrary\"");
  ASSERT_TRUE(kv.has_value());
  EXPECT_EQ(kv->first, "path");
  EXPECT_EQ(kv->second, "/mnt/games/SteamLibrary");

  const auto escaped = sunbeam::steam_manifest::parse_vdf_kv("\"name\"\t\"Hero\\\"s \\\\Quest\"");
  ASSERT_TRUE(escaped.has_value());
  EXPECT_EQ(escaped->first, "name");
  EXPECT_EQ(escaped->second, "Hero\"s \\Quest");

  EXPECT_FALSE(sunbeam::steam_manifest::parse_vdf_kv("{").has_value());
  EXPECT_FALSE(sunbeam::steam_manifest::parse_vdf_kv("\"only_key\"").has_value());
  EXPECT_FALSE(sunbeam::steam_manifest::parse_vdf_kv("\"unterminated").has_value());

  // libraryfolders.vdf parsing
  const std::string vdf = R"(
"libraryfolders"
{
  "0"
  {
    "path" "/home/user/.local/share/Steam"
    "label" ""
  }
  "1"
  {
    "Path" "/mnt/nvme/SteamLibrary"
  }
}
)";
  const auto libs = sunbeam::steam_manifest::parse_library_folders_vdf(vdf);
  ASSERT_EQ(libs.size(), 2u);
  EXPECT_EQ(libs[0], fs::path("/home/user/.local/share/Steam"));
  EXPECT_EQ(libs[1], fs::path("/mnt/nvme/SteamLibrary"));

  // appmanifest_*.acf parsing
  const std::string acf = R"(
"AppState"
{
  "appid" "1091500"
  "Universe" "1"
  "name" "Cyberpunk 2077"
  "installdir" "Cyberpunk 2077"
}
)";
  const auto manifest = sunbeam::steam_manifest::parse_app_manifest_acf(acf);
  ASSERT_TRUE(manifest.has_value());
  EXPECT_EQ(manifest->appid, "1091500");
  EXPECT_EQ(manifest->name, "Cyberpunk 2077");
  EXPECT_EQ(manifest->install_dir, "Cyberpunk 2077");

  EXPECT_FALSE(sunbeam::steam_manifest::parse_app_manifest_acf("\"AppState\"\n{\n}\n").has_value());

  // Filesystem library discovery + manifest resolution across secondary library
  const fs::path tmp_root = fs::temp_directory_path() / "sunbeam_shared_utils_steam_test";
  std::error_code ec;
  fs::remove_all(tmp_root, ec);
  const fs::path primary = tmp_root / "primary";
  const fs::path secondary = tmp_root / "secondary";
  fs::create_directories(primary / "steamapps", ec);
  fs::create_directories(secondary / "steamapps", ec);
  ASSERT_FALSE(ec);

  {
    std::ofstream vdf_out(primary / "steamapps" / "libraryfolders.vdf");
    vdf_out << "\"libraryfolders\"\n{\n  \"0\"\n  {\n    \"path\" \"" << secondary.string() << "\"\n  }\n}\n";
  }
  {
    std::ofstream acf_out(secondary / "steamapps" / "appmanifest_4242.acf");
    acf_out << "\"AppState\"\n{\n  \"appid\" \"4242\"\n  \"name\" \"Test Space Game\"\n  \"installdir\" \"TestSpaceGame\"\n}\n";
  }

  const auto found_libs = sunbeam::steam_manifest::find_steam_library_paths(primary);
  EXPECT_EQ(found_libs.size(), 2u);

  const auto resolved = sunbeam::steam_manifest::resolve_app_manifest("4242", {primary});
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(resolved->appid, "4242");
  EXPECT_EQ(resolved->name, "Test Space Game");
  EXPECT_EQ(resolved->install_dir, "TestSpaceGame");

  EXPECT_FALSE(sunbeam::steam_manifest::resolve_app_manifest("999999", {primary}).has_value());
  fs::remove_all(tmp_root, ec);
}

TEST(SunbeamSharedUtilsTests, KscreenParsesOutputsModesAndFormatsArgs) {
  const std::string sample =
    "\x1b[01;32mOutput: \x1b[0;0m1 DP-1 aaaa\n"
    "\tconnected\n"
    "\tModes:  1:2560x1440@144.00*!\n"
    "\x1b[01;32mOutput: \x1b[0;0m2 Virtual-Stream bbbb\n"
    "\tconnected\n"
    "\t\x1b[01;34mModes: \x1b[0;0m 3:1920x1080@60.00*!  4:2312x904@59.93\n";

  EXPECT_EQ(sunbeam::kscreen::strip_ansi_escapes("\x1b[01;32mHello\x1b[0;0m"), "Hello");
  EXPECT_TRUE(sunbeam::kscreen::output_exists(sample, "DP-1"));
  EXPECT_TRUE(sunbeam::kscreen::output_exists(sample, "Virtual-Stream"));
  EXPECT_FALSE(sunbeam::kscreen::output_exists(sample, "Virtual-Str"));

  EXPECT_EQ(sunbeam::kscreen::parse_mode_id(sample, "Virtual-Stream", 1920, 1080), "3");
  EXPECT_EQ(sunbeam::kscreen::parse_mode_id(sample, "Virtual-Stream", 2316, 904), "4");  // +/-8px CVT tolerance
  EXPECT_EQ(sunbeam::kscreen::parse_mode_id(sample, "Virtual-Stream", 1280, 720), "");

  EXPECT_EQ(sunbeam::kscreen::find_first_virtual_output(sample), "Virtual-Stream");
  EXPECT_EQ(sunbeam::kscreen::find_first_virtual_output("Output: 1 DP-1 aaaa\n", "Virtual-1"), "Virtual-1");

  EXPECT_EQ(sunbeam::kscreen::format_scale_arg(1.0), "1");
  EXPECT_EQ(sunbeam::kscreen::format_scale_arg(1.25), "1.25");
  EXPECT_EQ(sunbeam::kscreen::format_scale_arg(1.5), "1.5");
  EXPECT_EQ(sunbeam::kscreen::format_scale_arg(2.0), "2");

  EXPECT_EQ(
    sunbeam::kscreen::build_add_custom_mode_arg("Virtual-Stream", 1812, 2176),
    "output.Virtual-Stream.addCustomMode.1812.2176.60000.full"
  );
  EXPECT_EQ(sunbeam::kscreen::build_mode_arg("Virtual-Stream", "4"), "output.Virtual-Stream.mode.4");
  EXPECT_EQ(sunbeam::kscreen::build_scale_arg("Virtual-Stream", 1.5), "output.Virtual-Stream.scale.1.5");
}

#ifdef __linux__
TEST(SunbeamSharedUtilsTests, ProcessUtilExecutesTrivialPosixCommands) {
  const auto empty_res = sunbeam::process_util::run_exec_capture({});
  EXPECT_EQ(empty_res.exit_code, -1);

  const auto true_res = sunbeam::process_util::run_exec_capture({"/bin/true"});
  EXPECT_EQ(true_res.exit_code, 0);
  EXPECT_FALSE(true_res.timed_out);
  EXPECT_TRUE(true_res.output.empty());

  const auto false_res = sunbeam::process_util::run_exec_capture({"/bin/false"});
  EXPECT_EQ(false_res.exit_code, 1);
  EXPECT_FALSE(false_res.timed_out);

  const auto echo_res = sunbeam::process_util::run_exec_capture({"/bin/echo", "hello sunbeam"});
  EXPECT_EQ(echo_res.exit_code, 0);
  EXPECT_FALSE(echo_res.timed_out);
  EXPECT_EQ(echo_res.output, "hello sunbeam\n");

  const auto env_res = sunbeam::process_util::run_exec_capture(
    {"/bin/sh", "-c", "printf '%s' \"$SUNBEAM_TEST_ENV_KEY\""},
    {{"SUNBEAM_TEST_ENV_KEY", "sunbeam_ok"}}
  );
  EXPECT_EQ(env_res.exit_code, 0);
  EXPECT_EQ(env_res.output, "sunbeam_ok");

  const auto start = std::chrono::steady_clock::now();
  const auto timeout_res = sunbeam::process_util::run_exec_capture({"/bin/sleep", "5"}, {}, 60);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_TRUE(timeout_res.timed_out);
  EXPECT_EQ(timeout_res.exit_code, -1);
  EXPECT_LT(elapsed, 1500ms);

  EXPECT_TRUE(sunbeam::process_util::run_exec_quiet({"/bin/true"}));
  EXPECT_FALSE(sunbeam::process_util::run_exec_quiet({"/bin/false"}));
}
#endif
