/**
 * @file tests/unit/test_sunbeam_wire_contracts.cpp
 * @brief Verifies Sunbeam C++ JSON serializers and patch handlers match the shared golden wire contracts
 *        consumed by Moonbeam (tests/fixtures/sunbeam_contracts/*.json).
 */

#include "../tests_common.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "src/sunbeam_apps.h"
#include "src/sunbeam_settings.h"
#include "src/sunbeam_talkback.h"
#include "src/sunbeam_update.h"
#include "src/sunbeam_webcam.h"
#include "src/sunbeam_webcam_audio.h"

namespace {
  namespace fs = std::filesystem;

  nlohmann::json load_contract_fixture(const char *filename) {
    const fs::path path = fs::path(SUNSHINE_SOURCE_DIR) / "tests" / "fixtures" / "sunbeam_contracts" / filename;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      ADD_FAILURE() << "Missing wire contract fixture: " << path;
      return {};
    }
    const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto parsed = nlohmann::json::parse(raw, nullptr, false);
    if (parsed.is_discarded()) {
      ADD_FAILURE() << "Invalid JSON in fixture: " << path;
      return {};
    }
    return parsed;
  }

  bool json_types_compatible(const nlohmann::json &expected, const nlohmann::json &actual) {
    if (expected.is_number() && actual.is_number()) {
      return true;
    }
    return expected.type() == actual.type();
  }

  void expect_same_schema(
    const nlohmann::json &expected,
    const nlohmann::json &actual,
    const std::string &path = "$"
  ) {
    ASSERT_TRUE(json_types_compatible(expected, actual))
      << "Type mismatch at " << path << ": expected " << expected.type_name()
      << ", got " << actual.type_name();

    if (expected.is_object()) {
      for (const auto &[key, val] : expected.items()) {
        ASSERT_TRUE(actual.contains(key)) << "Missing key " << path << "." << key;
        expect_same_schema(val, actual.at(key), path + "." + key);
      }
      for (const auto &[key, _] : actual.items()) {
        EXPECT_TRUE(expected.contains(key)) << "Unexpected extra key " << path << "." << key;
      }
    } else if (expected.is_array() && !expected.empty() && !actual.empty()) {
      expect_same_schema(expected.at(0), actual.at(0), path + "[0]");
    }
  }
}  // namespace

TEST(SunbeamWireContractTests, SettingsStatusAndPatchMatchGoldenContract) {
  sunbeam::settings::testing::reset();
  const nlohmann::json fixture = load_contract_fixture("sunbeam_settings_v1.json");
  ASSERT_TRUE(fixture.is_object());

  const nlohmann::json live = nlohmann::json::parse(sunbeam::settings::status_json());
  expect_same_schema(fixture, live);
  EXPECT_TRUE(live.at("sunbeam").get<bool>());
  EXPECT_EQ(live.at("schemaVersion").get<int>(), 1);

  // Patch Sunbeam settings using the exact camelCase fields from the golden contract.
  nlohmann::json patch = {
    {"effects", {
                  {"cursorTeleport", false},
                  {"windowTeleport", true},
                  {"dualCursorMemory", false},
                  {"cursorTeleportStyle", "moon_to_sun"},
                  {"windowTeleportStyle", "wind_powder"},
                  {"windowParticleDensity", "high"},
                  {"windowParticleDensityPercent", 215},
                  {"windowParticleSizePercent", 85},
                }},
    {"virtualDisplay", {
                         {"enabled", true},
                         {"scaleMode", "150"},
                         {"graceSeconds", 60},
                       }},
    {"isolatedDesktop", {
                          {"graceSeconds", 300},
                          {"clipboardSync", true},
                          {"separateBrowserProfile", false},
                          {"scaleMode", "125"},
                        }},
    {"webcam", {
                 {"enabled", true},
                 {"defaultDevice", "/dev/video0"},
                 {"maxHeight", 720},
                 {"fps", 24},
               }},
  };
  std::string out_json;
  std::string err;
  ASSERT_TRUE(sunbeam::settings::apply_patch_json(patch.dump(), out_json, err)) << err;
  const nlohmann::json updated = nlohmann::json::parse(out_json);
  expect_same_schema(fixture, updated);
  EXPECT_EQ(updated["effects"]["cursorTeleportStyle"], "moon_to_sun");
  EXPECT_EQ(updated["effects"]["windowTeleportStyle"], "wind_powder");
  EXPECT_EQ(updated["effects"]["windowParticleDensityPercent"], 215);
  EXPECT_EQ(updated["effects"]["windowParticleSizePercent"], 85);
  EXPECT_EQ(updated["virtualDisplay"]["scaleMode"], "150");
  EXPECT_EQ(updated["isolatedDesktop"]["scaleMode"], "125");
  EXPECT_EQ(updated["webcam"]["defaultDevice"], "/dev/video0");

  sunbeam::settings::testing::reset();
}

TEST(SunbeamWireContractTests, UpdateStatusMatchesGoldenContract) {
  const nlohmann::json fixture = load_contract_fixture("sunbeam_update_status_staged.json");
  ASSERT_TRUE(fixture.is_object());

  const nlohmann::json live = nlohmann::json::parse(sunbeam::update::status_json());
  expect_same_schema(fixture, live);
  EXPECT_TRUE(live.at("sunbeam").get<bool>());
}

TEST(SunbeamWireContractTests, WebcamDevicesJsonMatchesGoldenContract) {
  const nlohmann::json fixture = load_contract_fixture("sunbeam_webcam_devices.json");
  ASSERT_TRUE(fixture.is_object());

  sunbeam::webcam::config_t cfg {};
  cfg.enabled = true;
  cfg.default_device = "/dev/video0";
  cfg.max_height = 720;
  cfg.fps = 24;
  std::vector<sunbeam::webcam::device_info_t> devices = {
    {"/dev/video0", "Logitech BRIO 4K", true, 1920, 1080},
    {"/dev/video2", "USB 2.0 Desk Camera", false, 1280, 720},
  };
  const nlohmann::json actual = nlohmann::json::parse(
    sunbeam::webcam::devices_to_json(true, cfg, 1, devices)
  );
  EXPECT_EQ(actual, fixture);
}

TEST(SunbeamWireContractTests, WebcamAudioSourcesJsonMatchesGoldenContract) {
  const nlohmann::json fixture = load_contract_fixture("sunbeam_webcam_audio_sources.json");
  ASSERT_TRUE(fixture.is_object());

  std::vector<sunbeam::webcam_audio::audio_source_info_t> sources = {
    {"alsa_input.usb-Logitech_BRIO_12345678-03.mono-fallback", "Logitech BRIO Microphone", true},
    {"alsa_input.pci-0000_0b_00.4.analog-stereo", "Built-in Audio Analog Stereo", false},
  };
  const nlohmann::json actual = nlohmann::json::parse(
    sunbeam::webcam_audio::audio_sources_to_json(
      true,
      true,
      1,
      "alsa_input.usb-Logitech_BRIO_12345678-03.mono-fallback",
      sources
    )
  );
  EXPECT_EQ(actual, fixture);
}

TEST(SunbeamWireContractTests, TalkbackStatusMatchesGoldenContract) {
  const nlohmann::json fixture = load_contract_fixture("sunbeam_talkback_status.json");
  ASSERT_TRUE(fixture.is_object());

  const nlohmann::json live = nlohmann::json::parse(sunbeam::talkback::status_json());
  expect_same_schema(fixture, live);
}

TEST(SunbeamWireContractTests, AppsListMatchesGoldenContractEnvelopeAndEntryKeys) {
  const nlohmann::json fixture = load_contract_fixture("sunbeam_apps_list.json");
  ASSERT_TRUE(fixture.is_object());

  const fs::path tmp = fs::temp_directory_path() / "sunbeam_wire_contract_apps.json";
  std::error_code ec;
  fs::remove(tmp, ec);

  {
    nlohmann::json seed = {
      {"env", nlohmann::json::object()},
      {"apps", nlohmann::json::array({
                 {
                   {"name", "Desktop"},
                   {"image-path", "desktop.png"},
                   {"prep-cmd", nlohmann::json::array({
                                  {{"do", "true"}, {"undo", "true"}, {"elevated", false}},
                                })},
                   {"exclude-global-prep-cmd", false},
                   {"auto-detach", true},
                   {"wait-all", true},
                 },
               })},
    };
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << seed.dump(2);
  }

  const nlohmann::json live = nlohmann::json::parse(sunbeam::apps::list_apps_json(tmp.string()));
  fs::remove(tmp, ec);

  expect_same_schema(fixture, live);
  EXPECT_TRUE(live.at("sunbeam").get<bool>());
  EXPECT_EQ(live.at("schemaVersion").get<int>(), 1);
  ASSERT_EQ(live.at("apps").size(), 1U);
  EXPECT_EQ(live["apps"][0]["name"], "Desktop");
  EXPECT_EQ(live["apps"][0]["index"], 0);
}
