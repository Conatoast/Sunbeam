/**
 * @file tests/unit/test_sunbeam_settings.cpp
 * @brief Test src/sunbeam_settings.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <string>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/sunbeam_cursor_fx.h>
#include <src/sunbeam_settings.h>
#include <src/sunbeam_virtual_display.h>

using namespace std::chrono_literals;

namespace {
  std::chrono::steady_clock::time_point g_fake_now {};

  std::chrono::steady_clock::time_point fake_clock() {
    return g_fake_now;
  }
}  // namespace

TEST(SunbeamSettingsTests, DefaultsToDisabledAndSerializesSchema) {
  sunbeam::settings::testing::reset();
  EXPECT_FALSE(sunbeam::settings::text_input_diagnostics_enabled());

  const auto st = sunbeam::settings::get_diagnostics_state();
  EXPECT_FALSE(st.text_input_logging);
  EXPECT_EQ(st.remaining_seconds, 0);

  const auto json = nlohmann::json::parse(sunbeam::settings::status_json());
  EXPECT_TRUE(json.at("sunbeam").get<bool>());
  EXPECT_EQ(json.at("schemaVersion").get<int>(), 1);
  EXPECT_FALSE(json.at("diagnostics").at("textInputLogging").get<bool>());
  EXPECT_EQ(json.at("diagnostics").at("remainingSeconds").get<int>(), 0);
  EXPECT_EQ(
    json.at("diagnostics").at("defaultTimeoutMinutes").get<int>(),
    sunbeam::settings::DEFAULT_DIAGNOSTICS_TIMEOUT_MINUTES
  );
  EXPECT_TRUE(json.at("effects").at("cursorTeleport").get<bool>());
  EXPECT_TRUE(json.at("effects").at("windowTeleport").get<bool>());
  EXPECT_EQ(json.at("effects").at("cursorTeleportStyle").get<std::string>(), "sun_to_moon");
  EXPECT_EQ(json.at("effects").at("windowTeleportStyle").get<std::string>(), "curl_dust");
  EXPECT_EQ(json.at("effects").at("windowParticleDensity").get<std::string>(), "medium");
  EXPECT_EQ(json.at("effects").at("windowParticleDensityPercent").get<int>(), 150);
  EXPECT_EQ(json.at("effects").at("windowParticleSizePercent").get<int>(), 70);
  EXPECT_TRUE(json.contains("virtualDisplay"));
  EXPECT_TRUE(json.at("virtualDisplay").at("enabled").get<bool>());
  EXPECT_EQ(json.at("virtualDisplay").at("outputName").get<std::string>(), "Virtual-Stream");
  EXPECT_EQ(json.at("virtualDisplay").at("scaleMode").get<std::string>(), "auto");
  EXPECT_EQ(json.at("virtualDisplay").at("graceSeconds").get<int>(), 20);
  EXPECT_TRUE(json.contains("webcam"));
  EXPECT_TRUE(json.at("webcam").at("enabled").get<bool>());
  EXPECT_EQ(json.at("webcam").at("maxHeight").get<int>(), 720);
  EXPECT_EQ(json.at("webcam").at("fps").get<int>(), 24);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, PatchesWebcamSettingsAndPersists) {
  sunbeam::settings::testing::reset();
  const std::filesystem::path tmp_path = std::filesystem::temp_directory_path() / "sunbeam_webcam_settings_test.json";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"webcam":{"enabled":false,"defaultDevice":"/dev/video0","maxHeight":480,"fps":15}})",
    out,
    err
  )) << err;
  auto doc = nlohmann::json::parse(out);
  EXPECT_FALSE(doc.at("webcam").at("enabled").get<bool>());
  EXPECT_EQ(doc.at("webcam").at("defaultDevice").get<std::string>(), "/dev/video0");
  EXPECT_EQ(doc.at("webcam").at("maxHeight").get<int>(), 480);
  EXPECT_EQ(doc.at("webcam").at("fps").get<int>(), 15);

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"webcam":{"enabled":"yes"}})", out, err));
  EXPECT_FALSE(err.empty());

  sunbeam::settings::testing::reset();
  sunbeam::settings::testing::set_settings_path_override(tmp_path);
  sunbeam::settings::init();
  const auto loaded = sunbeam::settings::webcam_config();
  EXPECT_FALSE(loaded.enabled);
  EXPECT_EQ(loaded.default_device, "/dev/video0");
  EXPECT_EQ(loaded.max_height, 480);
  EXPECT_EQ(loaded.fps, 15);

  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, AppliesPatchAndAutoExpiresAfterTimeout) {
  sunbeam::settings::testing::reset();
  g_fake_now = std::chrono::steady_clock::time_point {1000s};
  sunbeam::settings::testing::set_clock(fake_clock);

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"diagnostics":{"textInputLogging":true,"timeoutMinutes":10}})",
    out,
    err
  )) << err;
  EXPECT_TRUE(err.empty());
  EXPECT_TRUE(sunbeam::settings::text_input_diagnostics_enabled());

  auto json = nlohmann::json::parse(out);
  EXPECT_TRUE(json.at("diagnostics").at("textInputLogging").get<bool>());
  EXPECT_EQ(json.at("diagnostics").at("remainingSeconds").get<int>(), 600);

  g_fake_now += 5min;
  EXPECT_TRUE(sunbeam::settings::text_input_diagnostics_enabled());
  EXPECT_EQ(sunbeam::settings::get_diagnostics_state().remaining_seconds, 300);

  g_fake_now += 5min + 1s;
  EXPECT_FALSE(sunbeam::settings::text_input_diagnostics_enabled());
  EXPECT_EQ(sunbeam::settings::get_diagnostics_state().remaining_seconds, 0);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, ZeroTimeoutStaysEnabledUntilExplicitlyDisabled) {
  sunbeam::settings::testing::reset();
  g_fake_now = std::chrono::steady_clock::time_point {2000s};
  sunbeam::settings::testing::set_clock(fake_clock);

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"diagnostics":{"textInputLogging":true,"timeoutMinutes":0}})",
    out,
    err
  )) << err;

  g_fake_now += 5h;
  EXPECT_TRUE(sunbeam::settings::text_input_diagnostics_enabled());
  EXPECT_EQ(sunbeam::settings::get_diagnostics_state().remaining_seconds, 0);

  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"diagnostics":{"textInputLogging":false}})",
    out,
    err
  )) << err;
  EXPECT_FALSE(sunbeam::settings::text_input_diagnostics_enabled());
  EXPECT_EQ(sunbeam::settings::get_diagnostics_state().remaining_seconds, 0);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, RejectsInvalidJsonAndBadFieldTypes) {
  sunbeam::settings::testing::reset();
  std::string out;
  std::string err;

  EXPECT_FALSE(sunbeam::settings::apply_patch_json("{not json", out, err));
  EXPECT_FALSE(err.empty());

  EXPECT_FALSE(sunbeam::settings::apply_patch_json("[]", out, err));
  EXPECT_FALSE(err.empty());

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"diagnostics":"yes"})", out, err));
  EXPECT_FALSE(err.empty());

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"diagnostics":{"textInputLogging":"true"}})", out, err));
  EXPECT_FALSE(err.empty());

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"diagnostics":{"timeoutMinutes":1.5}})", out, err));
  EXPECT_FALSE(err.empty());

  EXPECT_FALSE(sunbeam::settings::text_input_diagnostics_enabled());
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, PatchesCursorTeleportEffectAndValidatesTypes) {
  sunbeam::settings::testing::reset();
  EXPECT_TRUE(sunbeam::settings::cursor_teleport_fx_enabled());

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"cursorTeleport":false}})",
    out,
    err
  )) << err;
  EXPECT_TRUE(err.empty());
  EXPECT_FALSE(sunbeam::settings::cursor_teleport_fx_enabled());
  EXPECT_FALSE(nlohmann::json::parse(out).at("effects").at("cursorTeleport").get<bool>());

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":"bad"})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::cursor_teleport_fx_enabled());

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"cursorTeleport":1}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::cursor_teleport_fx_enabled());

  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"cursorTeleport":true}})",
    out,
    err
  )) << err;
  EXPECT_TRUE(sunbeam::settings::cursor_teleport_fx_enabled());
  EXPECT_TRUE(nlohmann::json::parse(out).at("effects").at("cursorTeleport").get<bool>());

  // Style toggle + validation + persistence round-trip
  const std::filesystem::path tmp_path = std::filesystem::temp_directory_path() / "sunbeam_settings_test.json";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);

  EXPECT_EQ(sunbeam::settings::cursor_teleport_style(), sunbeam::cursor_fx::style_t::sun_to_moon);
  EXPECT_EQ(sunbeam::cursor_fx::get_style(), sunbeam::cursor_fx::style_t::sun_to_moon);

  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"cursorTeleportStyle":"moon_to_sun","cursorTeleport":false}})",
    out,
    err
  )) << err;
  EXPECT_EQ(sunbeam::settings::cursor_teleport_style(), sunbeam::cursor_fx::style_t::moon_to_sun);
  EXPECT_EQ(sunbeam::cursor_fx::get_style(), sunbeam::cursor_fx::style_t::moon_to_sun);
  EXPECT_FALSE(sunbeam::settings::cursor_teleport_fx_enabled());
  EXPECT_EQ(nlohmann::json::parse(out).at("effects").at("cursorTeleportStyle").get<std::string>(), "moon_to_sun");

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"cursorTeleportStyle":"rainbow"}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"cursorTeleportStyle":123}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_EQ(sunbeam::settings::cursor_teleport_style(), sunbeam::cursor_fx::style_t::moon_to_sun);

  // Simulate process restart by resetting memory state and calling init() against the same temp file.
  sunbeam::settings::testing::reset();
  EXPECT_EQ(sunbeam::settings::cursor_teleport_style(), sunbeam::cursor_fx::style_t::sun_to_moon);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);
  sunbeam::settings::init();
  EXPECT_EQ(sunbeam::settings::cursor_teleport_style(), sunbeam::cursor_fx::style_t::moon_to_sun);
  EXPECT_EQ(sunbeam::cursor_fx::get_style(), sunbeam::cursor_fx::style_t::moon_to_sun);
  EXPECT_FALSE(sunbeam::settings::cursor_teleport_fx_enabled());

  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, PatchesWindowTeleportEffectAndPersists) {
  sunbeam::settings::testing::reset();
  EXPECT_TRUE(sunbeam::settings::window_teleport_fx_enabled());
  EXPECT_TRUE(sunbeam::cursor_fx::is_window_enabled());

  const std::filesystem::path tmp_path = std::filesystem::temp_directory_path() / "sunbeam_window_fx_settings_test.json";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"windowTeleport":false}})",
    out,
    err
  )) << err;
  EXPECT_FALSE(sunbeam::settings::window_teleport_fx_enabled());
  EXPECT_FALSE(sunbeam::cursor_fx::is_window_enabled());
  EXPECT_FALSE(nlohmann::json::parse(out).at("effects").at("windowTeleport").get<bool>());

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"windowTeleport":"yes"}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::window_teleport_fx_enabled());

  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"windowTeleportStyle":"wind_powder","windowParticleDensity":"high"}})",
    out,
    err
  )) << err;
  EXPECT_EQ(sunbeam::settings::window_teleport_style(), sunbeam::cursor_fx::window_style_t::wind_powder);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_style(), sunbeam::cursor_fx::window_style_t::wind_powder);
  EXPECT_EQ(sunbeam::settings::window_particle_density(), sunbeam::cursor_fx::particle_density_t::high);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_density(), sunbeam::cursor_fx::particle_density_t::high);
  EXPECT_EQ(sunbeam::settings::window_particle_density_percent(), 230);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_density_percent(), 230);

  // Continuous percent fields override legacy bucket and clamp out-of-range ints
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"windowParticleDensity":"low","windowParticleDensityPercent":275,"windowParticleSizePercent":55}})",
    out,
    err
  )) << err;
  EXPECT_EQ(sunbeam::settings::window_particle_density_percent(), 275);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_density_percent(), 275);
  EXPECT_EQ(sunbeam::settings::window_particle_size_percent(), 55);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_particle_size_percent(), 55);
  EXPECT_EQ(sunbeam::settings::window_particle_density(), sunbeam::cursor_fx::particle_density_t::high);
  EXPECT_EQ(nlohmann::json::parse(out).at("effects").at("windowParticleDensityPercent").get<int>(), 275);
  EXPECT_EQ(nlohmann::json::parse(out).at("effects").at("windowParticleSizePercent").get<int>(), 55);

  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"windowParticleDensityPercent":999,"windowParticleSizePercent":10}})",
    out,
    err
  )) << err;
  EXPECT_EQ(sunbeam::settings::window_particle_density_percent(), 300);
  EXPECT_EQ(sunbeam::settings::window_particle_size_percent(), 35);

  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"windowTeleportStyle":"ribbon"}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"windowTeleportStyle":42}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"windowParticleDensity":"extreme"}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"windowParticleDensity":3}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"windowParticleDensityPercent":120.5}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"windowParticleSizePercent":"small"}})", out, err));
  EXPECT_FALSE(err.empty());
  EXPECT_EQ(sunbeam::settings::window_teleport_style(), sunbeam::cursor_fx::window_style_t::wind_powder);
  EXPECT_EQ(sunbeam::settings::window_particle_density_percent(), 300);
  EXPECT_EQ(sunbeam::settings::window_particle_size_percent(), 35);

  // Restore realistic values to test persistence round-trip
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"windowParticleDensityPercent":210,"windowParticleSizePercent":65}})",
    out,
    err
  )) << err;

  // Persistence round-trip
  sunbeam::settings::testing::reset();
  EXPECT_TRUE(sunbeam::settings::window_teleport_fx_enabled());
  EXPECT_TRUE(sunbeam::cursor_fx::is_window_enabled());
  EXPECT_EQ(sunbeam::settings::window_teleport_style(), sunbeam::cursor_fx::window_style_t::curl_dust);
  EXPECT_EQ(sunbeam::settings::window_particle_density(), sunbeam::cursor_fx::particle_density_t::medium);
  EXPECT_EQ(sunbeam::settings::window_particle_density_percent(), 150);
  EXPECT_EQ(sunbeam::settings::window_particle_size_percent(), 70);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);
  sunbeam::settings::init();
  EXPECT_FALSE(sunbeam::settings::window_teleport_fx_enabled());
  EXPECT_FALSE(sunbeam::cursor_fx::is_window_enabled());
  EXPECT_EQ(sunbeam::settings::window_teleport_style(), sunbeam::cursor_fx::window_style_t::wind_powder);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_style(), sunbeam::cursor_fx::window_style_t::wind_powder);
  EXPECT_EQ(sunbeam::settings::window_particle_density_percent(), 210);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_density_percent(), 210);
  EXPECT_EQ(sunbeam::settings::window_particle_size_percent(), 65);
  EXPECT_EQ(sunbeam::cursor_fx::get_window_particle_size_percent(), 65);

  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, PatchesVirtualDisplayPersistsAndNotifies) {
  sunbeam::settings::testing::reset();
  sunbeam::virtual_display::testing::set_supported_override(true);
  sunbeam::virtual_display::testing::set_active_override(true);

  const std::filesystem::path tmp_path = std::filesystem::temp_directory_path() / "sunbeam_vd_settings_test.json";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);

  int notifications = 0;
  sunbeam::settings::set_on_change_callback([&notifications]() {
    ++notifications;
  });

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"virtualDisplay":{"enabled":false,"scaleMode":"175","graceSeconds":60}})",
    out,
    err
  )) << err;
  EXPECT_GE(notifications, 1);

  const auto json = nlohmann::json::parse(out);
  EXPECT_TRUE(json.at("virtualDisplay").at("supported").get<bool>());
  EXPECT_TRUE(json.at("virtualDisplay").at("active").get<bool>());
  EXPECT_FALSE(json.at("virtualDisplay").at("enabled").get<bool>());
  EXPECT_EQ(json.at("virtualDisplay").at("scaleMode").get<std::string>(), "175");
  EXPECT_EQ(json.at("virtualDisplay").at("graceSeconds").get<int>(), 60);

  // Validation errors leave existing values intact
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"virtualDisplay":"bad"})", out, err));
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"virtualDisplay":{"enabled":"yes"}})", out, err));
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"virtualDisplay":{"scaleMode":"999"}})", out, err));
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"virtualDisplay":{"graceSeconds":12.5}})", out, err));
  EXPECT_FALSE(sunbeam::settings::virtual_display_enabled());
  EXPECT_EQ(sunbeam::settings::virtual_display_scale_mode(), sunbeam::virtual_display::scale_mode_t::s175);
  EXPECT_EQ(sunbeam::settings::virtual_display_grace_seconds(), 60);

  // Negative grace normalizes to -1 (keep forever)
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"virtualDisplay":{"graceSeconds":-9}})",
    out,
    err
  )) << err;
  EXPECT_EQ(sunbeam::settings::virtual_display_grace_seconds(), sunbeam::virtual_display::GRACE_KEEP_FOREVER);

  // Persistence round-trip
  sunbeam::settings::testing::reset();
  sunbeam::settings::testing::set_settings_path_override(tmp_path);
  sunbeam::settings::init();
  EXPECT_FALSE(sunbeam::settings::virtual_display_enabled());
  EXPECT_EQ(sunbeam::settings::virtual_display_scale_mode(), sunbeam::virtual_display::scale_mode_t::s175);
  EXPECT_EQ(sunbeam::settings::virtual_display_grace_seconds(), sunbeam::virtual_display::GRACE_KEEP_FOREVER);

  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, PatchesDualCursorMemoryAndIsolatedDesktopAndPersists) {
  sunbeam::settings::testing::reset();
  sunbeam::isolated_session::testing::set_supported_override(true);
  sunbeam::isolated_session::testing::set_running_override(true);

  const std::filesystem::path tmp_path = std::filesystem::temp_directory_path() / "sunbeam_iso_settings_test.json";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({"effects":{"dualCursorMemory":false},"isolatedDesktop":{"graceSeconds":300,"clipboardSync":false,"separateBrowserProfile":false,"scaleMode":"150"}})",
    out,
    err
  )) << err;

  const auto json = nlohmann::json::parse(out);
  EXPECT_FALSE(json.at("effects").at("dualCursorMemory").get<bool>());
  EXPECT_FALSE(sunbeam::cursor_fx::is_dual_cursor_enabled());
  EXPECT_TRUE(json.at("isolatedDesktop").at("supported").get<bool>());
  EXPECT_TRUE(json.at("isolatedDesktop").at("running").get<bool>());
  EXPECT_EQ(json.at("isolatedDesktop").at("graceSeconds").get<int>(), 300);
  EXPECT_FALSE(json.at("isolatedDesktop").at("clipboardSync").get<bool>());
  EXPECT_FALSE(json.at("isolatedDesktop").at("separateBrowserProfile").get<bool>());
  EXPECT_EQ(json.at("isolatedDesktop").at("scaleMode").get<std::string>(), "150");

  // Validation rejects bad types
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"effects":{"dualCursorMemory":"nope"}})", out, err));
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"isolatedDesktop":{"clipboardSync":1}})", out, err));
  EXPECT_FALSE(sunbeam::settings::apply_patch_json(R"({"isolatedDesktop":{"scaleMode":"bad"}})", out, err));

  // Persistence round-trip
  sunbeam::settings::testing::reset();
  sunbeam::settings::testing::set_settings_path_override(tmp_path);
  sunbeam::settings::init();
  EXPECT_FALSE(sunbeam::settings::dual_cursor_memory_enabled());
  EXPECT_FALSE(sunbeam::cursor_fx::is_dual_cursor_enabled());
  const auto cfg = sunbeam::settings::isolated_desktop_config();
  EXPECT_EQ(cfg.grace_seconds, 300);
  EXPECT_FALSE(cfg.clipboard_sync);
  EXPECT_FALSE(cfg.separate_browser_profile);
  EXPECT_EQ(cfg.scale_mode, sunbeam::virtual_display::scale_mode_t::s150);

  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::reset();
}

TEST(SunbeamSettingsTests, MultiSectionPatchNotifiesOnceAndPersistsAtomically) {
  sunbeam::settings::testing::reset();
  const std::filesystem::path tmp_path = std::filesystem::temp_directory_path() / "sunbeam_batched_patch_test.json";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::set_settings_path_override(tmp_path);

  int notify_count = 0;
  sunbeam::settings::set_on_change_callback([&]() {
    ++notify_count;
  });

  std::string out;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(
    R"({
      "effects": {
        "cursorTeleport": false,
        "windowTeleport": false,
        "dualCursorMemory": false,
        "cursorTeleportStyle": "moon_to_sun",
        "windowTeleportStyle": "wind_powder",
        "windowParticleDensityPercent": 225,
        "windowParticleSizePercent": 120
      },
      "virtualDisplay": {"enabled": false, "scaleMode": "150", "graceSeconds": 60},
      "isolatedDesktop": {"graceSeconds": 120, "clipboardSync": false, "separateBrowserProfile": false, "scaleMode": "125"},
      "monitorMover": {"enabled": false, "systemMenuCompanion": false},
      "webcam": {"enabled": false, "defaultDevice": "/dev/video2", "maxHeight": 480, "fps": 15}
    })",
    out,
    err
  )) << err;

  // Previously triggered up to 13 notifications and 11 disk writes; now fires exactly once.
  EXPECT_EQ(notify_count, 1);

  // Verify persisted file contains all 5 updated sections
  sunbeam::settings::testing::reset();
  sunbeam::settings::testing::set_settings_path_override(tmp_path);
  sunbeam::settings::init();
  EXPECT_FALSE(sunbeam::settings::cursor_teleport_fx_enabled());
  EXPECT_FALSE(sunbeam::settings::window_teleport_fx_enabled());
  EXPECT_FALSE(sunbeam::settings::dual_cursor_memory_enabled());
  EXPECT_EQ(sunbeam::settings::window_particle_density_percent(), 225);
  EXPECT_EQ(sunbeam::settings::window_particle_size_percent(), 120);
  EXPECT_FALSE(sunbeam::settings::virtual_display_enabled());
  EXPECT_EQ(sunbeam::settings::virtual_display_grace_seconds(), 60);
  EXPECT_EQ(sunbeam::settings::isolated_desktop_config().grace_seconds, 120);
  EXPECT_FALSE(sunbeam::settings::monitor_mover_enabled());
  EXPECT_FALSE(sunbeam::settings::monitor_mover_system_menu_companion());
  EXPECT_FALSE(sunbeam::settings::webcam_config().enabled);
  EXPECT_EQ(sunbeam::settings::webcam_config().default_device, "/dev/video2");

  std::filesystem::remove(tmp_path, ec);
  sunbeam::settings::testing::reset();
}
