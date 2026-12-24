/**
 * @file tests/unit/test_sunbeam_isolated_session.cpp
 * @brief Unit tests for src/sunbeam_isolated_session.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <string>

// linux input codes
#ifdef __linux__
  #include <linux/input-event-codes.h>
#endif

// local includes
#include <src/sunbeam_isolated_keymap.h>
#include <src/sunbeam_isolated_session.h>

TEST(SunbeamIsolatedSessionTests, ClampsGraceSeconds) {
  EXPECT_EQ(sunbeam::isolated_session::clamp_grace_seconds(-1), sunbeam::isolated_session::GRACE_KEEP_FOREVER);
  EXPECT_EQ(sunbeam::isolated_session::clamp_grace_seconds(-50), sunbeam::isolated_session::GRACE_KEEP_FOREVER);
  EXPECT_EQ(sunbeam::isolated_session::clamp_grace_seconds(0), 0);
  EXPECT_EQ(sunbeam::isolated_session::clamp_grace_seconds(60), 60);
  EXPECT_EQ(sunbeam::isolated_session::clamp_grace_seconds(300), 300);
  EXPECT_EQ(sunbeam::isolated_session::clamp_grace_seconds(99999), sunbeam::isolated_session::MAX_GRACE_SECONDS);
}

#ifdef __linux__
TEST(SunbeamIsolatedSessionTests, MapsVirtualKeysAndMouseButtons) {
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x41), KEY_A);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x5A), KEY_Z);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x30), KEY_0);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x39), KEY_9);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x0D), KEY_ENTER);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x1B), KEY_ESC);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x20), KEY_SPACE);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x70), KEY_F1);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x7B), KEY_F12);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0xA0), KEY_LEFTSHIFT);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0xA1), KEY_RIGHTSHIFT);
  EXPECT_EQ(sunbeam::isolated_session::map_vk_to_linux_key(0x00), 0u);

  EXPECT_EQ(sunbeam::isolated_session::map_mouse_button_to_linux(1), BTN_LEFT);
  EXPECT_EQ(sunbeam::isolated_session::map_mouse_button_to_linux(2), BTN_MIDDLE);
  EXPECT_EQ(sunbeam::isolated_session::map_mouse_button_to_linux(3), BTN_RIGHT);
  EXPECT_EQ(sunbeam::isolated_session::map_mouse_button_to_linux(4), BTN_SIDE);
  EXPECT_EQ(sunbeam::isolated_session::map_mouse_button_to_linux(5), BTN_EXTRA);
  EXPECT_FALSE(sunbeam::isolated_session::map_mouse_button_to_linux(99).has_value());
}
#endif

TEST(SunbeamIsolatedSessionTests, DecodesUtf8ToXkbKeysyms) {
  const auto ascii = sunbeam::isolated_session::utf8_to_xkb_keysyms("Hi\n\t!");
  ASSERT_EQ(ascii.size(), 5u);
  EXPECT_EQ(ascii[0], static_cast<std::uint32_t>('H'));
  EXPECT_EQ(ascii[1], static_cast<std::uint32_t>('i'));
  EXPECT_EQ(ascii[2], 0xFF0Du);
  EXPECT_EQ(ascii[3], 0xFF09u);
  EXPECT_EQ(ascii[4], static_cast<std::uint32_t>('!'));

  // "é" (U+00E9) stays direct; "€" (U+20AC) uses 0x01000000 | codepoint.
  const auto unicode = sunbeam::isolated_session::utf8_to_xkb_keysyms("\xC3\xA9\xE2\x82\xAC");
  ASSERT_EQ(unicode.size(), 2u);
  EXPECT_EQ(unicode[0], 0x00E9u);
  EXPECT_EQ(unicode[1], 0x010020ACu);
}

TEST(SunbeamIsolatedSessionTests, ComputesStableFnv1aHash) {
  EXPECT_EQ(
    sunbeam::isolated_session::fnv1a_64("hello"),
    sunbeam::isolated_session::fnv1a_64("hello")
  );
  EXPECT_NE(
    sunbeam::isolated_session::fnv1a_64("hello"),
    sunbeam::isolated_session::fnv1a_64("world")
  );
}

TEST(SunbeamIsolatedSessionTests, BuildsBrowserWrapperScripts) {
  const std::string chrome = sunbeam::isolated_session::build_browser_wrapper_script(
    "google-chrome-stable",
    "/usr/bin/google-chrome-stable",
    false,
    "/home/user/.config/sunbeam-isolated/chrome-profile",
    "/home/user/.config/sunbeam-isolated/separate-browser-profile.enabled"
  );
  EXPECT_NE(chrome.find("--user-data-dir="), std::string::npos);
  EXPECT_NE(chrome.find("--no-first-run"), std::string::npos);
  EXPECT_NE(chrome.find("/usr/bin/google-chrome-stable"), std::string::npos);

  const std::string ff = sunbeam::isolated_session::build_browser_wrapper_script(
    "firefox",
    "/usr/bin/firefox",
    true,
    "/home/user/.config/sunbeam-isolated/firefox-profile",
    "/home/user/.config/sunbeam-isolated/separate-browser-profile.enabled"
  );
  EXPECT_NE(ff.find("--no-remote --profile"), std::string::npos);
  EXPECT_NE(ff.find("/usr/bin/firefox"), std::string::npos);
}

TEST(SunbeamIsolatedSessionTests, MapsAbsoluteCoordinatesToLogicalOutput) {
  platf::touch_port_t tp {100, 50, 1920, 1080, 1920, 1080, 0, 0, "Virtual-1", 0};
  const auto mid = sunbeam::isolated_session::map_abs_to_logical(tp, 1060.0f, 590.0f, 1280, 720);
  EXPECT_NEAR(mid.first, 640.0, 0.5);
  EXPECT_NEAR(mid.second, 360.0, 0.5);

  const auto clamped = sunbeam::isolated_session::map_abs_to_logical(tp, -50.0f, 5000.0f, 1280, 720);
  EXPECT_DOUBLE_EQ(clamped.first, 0.0);
  EXPECT_DOUBLE_EQ(clamped.second, 720.0);
}

TEST(SunbeamIsolatedSessionTests, BuildsIsolatedDbusSessionConfig) {
  const std::string cfg = sunbeam::isolated_session::build_isolated_dbus_session_config(
    "/usr/share/dbus-1/session.conf",
    "/home/user/a&b<c>d/isolated-dbus-services"
  );
  const auto svc_pos = cfg.find("<servicedir>/home/user/a&amp;b&lt;c&gt;d/isolated-dbus-services</servicedir>");
  const auto inc_pos = cfg.find("<include>/usr/share/dbus-1/session.conf</include>");
  ASSERT_NE(svc_pos, std::string::npos);
  ASSERT_NE(inc_pos, std::string::npos);
  EXPECT_LT(svc_pos, inc_pos);
  EXPECT_NE(cfg.find("<deny send_destination=\"org.a11y.Bus\"/>"), std::string::npos);
  EXPECT_NE(cfg.find("<deny own=\"org.a11y.Bus\"/>"), std::string::npos);
}

TEST(SunbeamIsolatedSessionTests, IsolatedKeymapHandlesExtendedKeysAndUtf8EdgeCases) {
#ifdef __linux__
  namespace km = sunbeam::isolated_session::keymap;
  EXPECT_EQ(km::map_vk_to_linux_key(km::VK_EXT_UNDO), KEY_UNDO);
  EXPECT_EQ(km::map_vk_to_linux_key(km::VK_EXT_CUT), KEY_CUT);
  EXPECT_EQ(km::map_vk_to_linux_key(km::VK_EXT_COPY), KEY_COPY);
  EXPECT_EQ(km::map_vk_to_linux_key(km::VK_EXT_PASTE), KEY_PASTE);
  EXPECT_EQ(km::map_vk_to_linux_key(0x60), KEY_KP0);
  EXPECT_EQ(km::map_vk_to_linux_key(0x69), KEY_KP9);
  EXPECT_EQ(km::map_vk_to_linux_key(0x7C), KEY_F13);
  EXPECT_EQ(km::map_vk_to_linux_key(0x87), KEY_F24);
#endif

  // 4-byte UTF-8 emoji (U+1F600) -> 0x0101F600; invalid bytes and overlong encodings are skipped.
  const std::string mixed = std::string("\xF0\x9F\x98\x80") + "\xFF\xFE" + "\xC0\xAF" + "A";
  const auto syms = sunbeam::isolated_session::keymap::utf8_to_xkb_keysyms(mixed);
  ASSERT_EQ(syms.size(), 2u);
  EXPECT_EQ(syms[0], 0x0101F600u);
  EXPECT_EQ(syms[1], static_cast<std::uint32_t>('A'));
}
