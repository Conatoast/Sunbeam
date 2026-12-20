/**
 * @file tests/unit/test_sunbeam_tray.cpp
 * @brief Test src/sunbeam_tray.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/sunbeam_tray.h>
#include <src/sunbeam_update.h>

namespace {
  struct temp_state_dir_t {
    std::filesystem::path path;

    temp_state_dir_t() {
      path = std::filesystem::temp_directory_path() / "sunbeam_tray_test_dir";
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
      std::filesystem::create_directories(path, ec);
    }

    ~temp_state_dir_t() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  };

  void write_bytes(const std::filesystem::path &p, const std::string &data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << data;
  }

  std::string read_text(const std::filesystem::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }

  void dummy_open_cb([[maybe_unused]] struct tray_menu *item) {}

  void dummy_restart_cb([[maybe_unused]] struct tray_menu *item) {}

  void dummy_quit_cb([[maybe_unused]] struct tray_menu *item) {}

  void dummy_reset_cb([[maybe_unused]] struct tray_menu *item) {}

  void dummy_custom_cb([[maybe_unused]] struct tray_menu *item) {}
}  // namespace

TEST(SunbeamTrayTests, BrandingConstantsUseSunbeamIdentity) {
  EXPECT_STREQ(sunbeam::tray::APP_NAME, "Sunbeam");
  EXPECT_STREQ(sunbeam::tray::APP_ID, "sunbeam");
  EXPECT_STREQ(sunbeam::tray::DESKTOP_FILE, "sunbeam.desktop");
}

TEST(SunbeamTrayTests, TrayIconsExistAndAreValidPng) {
  const std::array<const char *, 4> icon_paths {
    sunbeam::tray::ICON_IDLE,
    sunbeam::tray::ICON_LOCKED,
    sunbeam::tray::ICON_PLAYING,
    sunbeam::tray::ICON_PAUSING,
  };
  constexpr std::string_view png_magic {"\x89PNG\r\n\x1a\n", 8};

  for (const char *path : icon_paths) {
    ASSERT_NE(path, nullptr);
    const std::filesystem::path fs_path {path};
    EXPECT_TRUE(std::filesystem::is_regular_file(fs_path)) << "Missing icon: " << path;
    const std::string content = read_text(fs_path);
    ASSERT_GE(content.size(), png_magic.size()) << "Truncated icon: " << path;
    EXPECT_EQ(std::string_view {content}.substr(0, png_magic.size()), png_magic) << "Invalid PNG header: " << path;
  }
}

TEST(SunbeamTrayTests, FormatsVersionLabelCleanly) {
  EXPECT_EQ(sunbeam::tray::format_version_label(""), "Sunbeam");
  EXPECT_EQ(sunbeam::tray::format_version_label("0.0.0"), "Sunbeam");
  EXPECT_EQ(sunbeam::tray::format_version_label("0.1.0"), "Sunbeam v0.1.0");
  EXPECT_EQ(sunbeam::tray::format_version_label("0.1.0-beta.2"), "Sunbeam v0.1.0-beta.2");

  temp_state_dir_t dir;
  sunbeam::update::testing::reset();
  sunbeam::update::testing::set_state_dir_override(dir.path);

  const auto bin = dir.path / "sunbeam";
  write_bytes(bin, "binary-data");
  const std::string sha = sunbeam::update::sha256_file(bin);
  sunbeam::update::testing::set_running_sha256(sha);

  nlohmann::json manifest = {
    {"version", "0.2.0-beta.1"},
    {"commit", "abc1234"},
    {"notes", "notes"},
    {"binaryPath", bin.string()},
    {"sha256", sha},
    {"stagedAt", "2026-12-18T00:00:00Z"},
  };
  write_bytes(dir.path / "staged-update.json", manifest.dump());

  EXPECT_EQ(sunbeam::tray::current_version_label(), "Sunbeam v0.2.0-beta.1");
  sunbeam::update::testing::reset();
}

#if defined(SUNSHINE_TRAY) && SUNSHINE_TRAY >= 1
TEST(SunbeamTrayTests, BuildsCoreSunbeamMenuWithoutDonate) {
  sunbeam::tray::clear_menu_extensions();

  const sunbeam::tray::core_callbacks_t callbacks {
    .open_ui = dummy_open_cb,
    .restart = dummy_restart_cb,
    .quit = dummy_quit_cb,
  };
  const auto spec = sunbeam::tray::build_menu_spec(callbacks, "Sunbeam v0.1.0-beta.2");

  ASSERT_EQ(spec.size(), 6u);
  EXPECT_EQ(spec[0].text, "Open Sunbeam");
  EXPECT_EQ(spec[0].cb, dummy_open_cb);
  EXPECT_FALSE(spec[0].disabled);

  EXPECT_EQ(spec[1].text, "-");

  EXPECT_EQ(spec[2].text, "Sunbeam v0.1.0-beta.2");
  EXPECT_TRUE(spec[2].disabled);
  EXPECT_EQ(spec[2].cb, nullptr);

  EXPECT_EQ(spec[3].text, "-");

  EXPECT_EQ(spec[4].text, "Restart");
  EXPECT_EQ(spec[4].cb, dummy_restart_cb);

  EXPECT_EQ(spec[5].text, "Quit");
  EXPECT_EQ(spec[5].cb, dummy_quit_cb);

  for (const auto &item : spec) {
    EXPECT_NE(item.text, "Donate");
  }
}

TEST(SunbeamTrayTests, SupportsOptionalPlatformItemsAndNestedExtensions) {
  sunbeam::tray::clear_menu_extensions();

  std::array<struct tray_menu, 2> external_sub {
    {
      {.text = "External Item", .disabled = 1},
      {.text = nullptr},
    },
  };

  int toggle_ctx = 42;
  sunbeam::tray::register_menu_extension(nullptr);
  sunbeam::tray::register_menu_extension([&toggle_ctx](std::vector<sunbeam::tray::menu_item_t> &items) {
    items.push_back(sunbeam::tray::menu_item_t::toggle("Low Latency Mode", true, dummy_custom_cb, &toggle_ctx));
    items.push_back(sunbeam::tray::menu_item_t::submenu_item("Tools", {
                                                                        sunbeam::tray::menu_item_t::action("Copy URL", dummy_custom_cb),
                                                                        sunbeam::tray::menu_item_t::separator(),
                                                                        sunbeam::tray::menu_item_t::info("Ready"),
                                                                      }));
  });

  const sunbeam::tray::core_callbacks_t callbacks {
    .open_ui = dummy_open_cb,
    .reset_display = dummy_reset_cb,
    .restart = dummy_restart_cb,
    .quit = dummy_quit_cb,
    .virtualhid_submenu = external_sub.data(),
  };

  const struct tray_menu *root = sunbeam::tray::rebuild_tray_menu(callbacks);
  ASSERT_NE(root, nullptr);

  EXPECT_STREQ(root[0].text, "Open Sunbeam");
  EXPECT_STREQ(root[1].text, "-");
  EXPECT_EQ(std::string_view {root[2].text}.rfind("Sunbeam", 0), 0u);
  EXPECT_EQ(root[2].disabled, 1);

  EXPECT_STREQ(root[3].text, "Low Latency Mode");
  EXPECT_EQ(root[3].checkbox, 1);
  EXPECT_EQ(root[3].checked, 1);
  EXPECT_EQ(root[3].cb, dummy_custom_cb);
  EXPECT_EQ(root[3].context, &toggle_ctx);

  EXPECT_STREQ(root[4].text, "Tools");
  ASSERT_NE(root[4].submenu, nullptr);
  EXPECT_STREQ(root[4].submenu[0].text, "Copy URL");
  EXPECT_EQ(root[4].submenu[0].cb, dummy_custom_cb);
  EXPECT_STREQ(root[4].submenu[1].text, "-");
  EXPECT_STREQ(root[4].submenu[2].text, "Ready");
  EXPECT_EQ(root[4].submenu[2].disabled, 1);
  EXPECT_EQ(root[4].submenu[3].text, nullptr);

  EXPECT_STREQ(root[5].text, "-");
  EXPECT_STREQ(root[6].text, "Virtual HID Broker");
  EXPECT_EQ(root[6].submenu, external_sub.data());
  EXPECT_STREQ(root[7].text, "-");
  EXPECT_STREQ(root[8].text, "Reset Display Device Config");
  EXPECT_EQ(root[8].cb, dummy_reset_cb);
  EXPECT_STREQ(root[9].text, "Restart");
  EXPECT_EQ(root[9].cb, dummy_restart_cb);
  EXPECT_STREQ(root[10].text, "Quit");
  EXPECT_EQ(root[10].cb, dummy_quit_cb);
  EXPECT_EQ(root[11].text, nullptr);

  sunbeam::tray::clear_menu_extensions();
  const auto restored = sunbeam::tray::build_menu_spec(
    sunbeam::tray::core_callbacks_t {.open_ui = dummy_open_cb, .restart = dummy_restart_cb, .quit = dummy_quit_cb},
    "Sunbeam v0.1.0"
  );
  EXPECT_EQ(restored.size(), 6u);
}

TEST(SunbeamTrayTests, MenuStorageMaintainsPointerStabilityAcrossManyItems) {
  sunbeam::tray::menu_storage_t storage;
  EXPECT_EQ(storage.root(), nullptr);

  std::vector<sunbeam::tray::menu_item_t> items;
  for (int i = 0; i < 64; ++i) {
    items.push_back(sunbeam::tray::menu_item_t::submenu_item("Group " + std::to_string(i), {
                                                                                             sunbeam::tray::menu_item_t::action("Action A " + std::to_string(i), dummy_custom_cb),
                                                                                             sunbeam::tray::menu_item_t::action("Action B " + std::to_string(i), dummy_custom_cb),
                                                                                           }));
  }

  const struct tray_menu *compiled = storage.compile(items);
  ASSERT_NE(compiled, nullptr);
  EXPECT_EQ(storage.root(), compiled);
  EXPECT_EQ(static_cast<const sunbeam::tray::menu_storage_t &>(storage).root(), compiled);

  for (int i = 0; i < 64; ++i) {
    const std::string expected_group = "Group " + std::to_string(i);
    const std::string expected_a = "Action A " + std::to_string(i);
    const std::string expected_b = "Action B " + std::to_string(i);
    EXPECT_STREQ(compiled[i].text, expected_group.c_str());
    ASSERT_NE(compiled[i].submenu, nullptr);
    EXPECT_STREQ(compiled[i].submenu[0].text, expected_a.c_str());
    EXPECT_STREQ(compiled[i].submenu[1].text, expected_b.c_str());
    EXPECT_EQ(compiled[i].submenu[2].text, nullptr);
  }
  EXPECT_EQ(compiled[64].text, nullptr);
}
#endif
