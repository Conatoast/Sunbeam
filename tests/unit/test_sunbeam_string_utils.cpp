/**
 * @file tests/unit/test_sunbeam_string_utils.cpp
 * @brief Test src/sunbeam_string_utils.h
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <string>
#include <string_view>

// local includes
#include <src/sunbeam_string_utils.h>

namespace su = sunbeam::string_utils;

TEST(SunbeamStringUtilsTests, TrimsAsciiWhitespace) {
  EXPECT_EQ(su::trim_ascii_view(""), "");
  EXPECT_EQ(su::trim_ascii_view("   \t\r\n  "), "");
  EXPECT_EQ(su::trim_ascii_view("  hello world \t\n"), "hello world");
  EXPECT_EQ(su::trim_ascii("  foo\tbar  "), "foo\tbar");
  EXPECT_EQ(su::trim_ascii("already_trimmed"), "already_trimmed");
}

TEST(SunbeamStringUtilsTests, LowercasesAsciiSafely) {
  EXPECT_EQ(su::to_lower_ascii(""), "");
  EXPECT_EQ(su::to_lower_ascii("SunBeam-Apps_123!"), "sunbeam-apps_123!");
  EXPECT_EQ(su::to_lower_ascii("STEAM://RUNGAMEID/42"), "steam://rungameid/42");
  // Non-ASCII UTF-8 bytes must pass through without undefined behavior.
  EXPECT_EQ(su::to_lower_ascii("Caf\xC3\xA9"), "caf\xC3\xA9");
}

TEST(SunbeamStringUtilsTests, ComparesAndSearchesIgnoringAsciiCase) {
  EXPECT_TRUE(su::equals_ignore_case_ascii("True", "true"));
  EXPECT_TRUE(su::equals_ignore_case_ascii("PATH", "path"));
  EXPECT_FALSE(su::equals_ignore_case_ascii("true", "true "));
  EXPECT_FALSE(su::equals_ignore_case_ascii("abc", "abd"));

  EXPECT_TRUE(su::contains_ignore_case_ascii("KDE Plasma Wayland", "kde"));
  EXPECT_TRUE(su::contains_ignore_case_ascii("Logitech USB Webcam C920", "webcam"));
  EXPECT_TRUE(su::contains_ignore_case_ascii("CodeMirror-inputarea", "INPUTAREA"));
  EXPECT_FALSE(su::contains_ignore_case_ascii("short", "longer_needle"));
  EXPECT_FALSE(su::contains_ignore_case_ascii("anything", ""));
  EXPECT_FALSE(su::contains_ignore_case_ascii("hello world", "xyz"));
}
