/**
 * @file tests/unit/test_sunbeam_cursor_fx.cpp
 * @brief Test src/sunbeam_cursor_fx.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <string>

// local includes
#include <src/sunbeam_cursor_fx.h>

namespace {
  sunbeam::cursor_fx::rect_t virtual_stream_rect() {
    // Matches typical placement immediately right of two 2560x1440 monitors.
    return {5120.0, 0.0, 1208.0, 1451.0};
  }
}  // namespace

TEST(SunbeamCursorFxTests, TriggersOnCrossMonitorJumpToStreamOutput) {
  sunbeam::cursor_fx::transition_sample_t s;
  s.prev_screen = "DP-2";
  s.curr_screen = "Virtual-Stream";
  s.target_output = "Virtual-Stream";
  s.prev_pos = {1200.0, 720.0};
  s.curr_pos = {5720.0, 650.0};
  s.target_rect = virtual_stream_rect();
  s.dt_since_prev_move_ms = 12.0;
  s.ms_since_last_trigger = 1000.0;

  EXPECT_TRUE(sunbeam::cursor_fx::should_trigger_teleport_fx(s));
}

TEST(SunbeamCursorFxTests, TriggersWhenStationaryCursorNearBorderTeleports) {
  sunbeam::cursor_fx::transition_sample_t s;
  s.prev_screen = "DP-1";
  s.curr_screen = "Virtual-Stream";
  s.target_output = "Virtual-Stream";
  s.prev_pos = {5115.0, 700.0};
  s.curr_pos = {5132.0, 700.0};
  s.target_rect = virtual_stream_rect();
  s.dt_since_prev_move_ms = 500.0;
  s.ms_since_last_trigger = 1000.0;

  EXPECT_TRUE(sunbeam::cursor_fx::should_trigger_teleport_fx(s));
}

TEST(SunbeamCursorFxTests, IgnoresContinuousPhysicalEdgeCrossing) {
  sunbeam::cursor_fx::transition_sample_t s;
  s.prev_screen = "DP-1";
  s.curr_screen = "Virtual-Stream";
  s.target_output = "Virtual-Stream";
  s.prev_pos = {5110.0, 700.0};
  s.curr_pos = {5132.0, 700.0};
  s.target_rect = virtual_stream_rect();
  s.dt_since_prev_move_ms = 8.0;
  s.ms_since_last_trigger = 1000.0;

  EXPECT_DOUBLE_EQ(sunbeam::cursor_fx::distance_point_to_rect(s.prev_pos, s.target_rect), 10.0);
  EXPECT_DOUBLE_EQ(sunbeam::cursor_fx::distance_inside_rect_edge(s.curr_pos, s.target_rect), 12.0);
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_teleport_fx(s));
}

TEST(SunbeamCursorFxTests, IgnoresSameMonitorTapAndDepartureFromStreamMonitor) {
  sunbeam::cursor_fx::transition_sample_t same;
  same.prev_screen = "Virtual-Stream";
  same.curr_screen = "Virtual-Stream";
  same.target_output = "Virtual-Stream";
  same.prev_pos = {5200.0, 200.0};
  same.curr_pos = {6000.0, 1200.0};
  same.target_rect = virtual_stream_rect();
  same.dt_since_prev_move_ms = 500.0;
  same.ms_since_last_trigger = 1000.0;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_teleport_fx(same));

  sunbeam::cursor_fx::transition_sample_t leaving;
  leaving.prev_screen = "Virtual-Stream";
  leaving.curr_screen = "DP-2";
  leaving.target_output = "Virtual-Stream";
  leaving.prev_pos = {5600.0, 600.0};
  leaving.curr_pos = {800.0, 600.0};
  leaving.target_rect = virtual_stream_rect();
  leaving.dt_since_prev_move_ms = 500.0;
  leaving.ms_since_last_trigger = 1000.0;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_teleport_fx(leaving));
}

TEST(SunbeamCursorFxTests, RespectsCooldownAndEmptyOutput) {
  sunbeam::cursor_fx::transition_sample_t s;
  s.prev_screen = "DP-2";
  s.curr_screen = "Virtual-Stream";
  s.target_output = "Virtual-Stream";
  s.prev_pos = {1000.0, 500.0};
  s.curr_pos = {5700.0, 500.0};
  s.target_rect = virtual_stream_rect();
  s.dt_since_prev_move_ms = 500.0;
  s.ms_since_last_trigger = 120.0;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_teleport_fx(s));

  s.ms_since_last_trigger = 1000.0;
  s.prev_screen.clear();
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_teleport_fx(s));

  s.prev_screen = "DP-2";
  s.target_output.clear();
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_teleport_fx(s));
}

TEST(SunbeamCursorFxTests, GeneratesValidQmlWithEscapedTargetAndOverlayFlags) {
  sunbeam::cursor_fx::qml_script_params_t params;
  params.target_output = R"(Virtual-"Stream"\Main)";
  const std::string qml = sunbeam::cursor_fx::generate_kwin_qml_script(params);

  EXPECT_NE(qml.find("QtObject {"), std::string::npos);
  EXPECT_EQ(qml.find("\nItem {"), std::string::npos);
  EXPECT_NE(qml.find("import QtQuick"), std::string::npos);
  EXPECT_NE(qml.find("import QtQuick.Window"), std::string::npos);
  EXPECT_NE(qml.find("import org.kde.kwin"), std::string::npos);
  EXPECT_NE(qml.find("target: Workspace"), std::string::npos);
  EXPECT_NE(qml.find("function onCursorPosChanged()"), std::string::npos);
  EXPECT_NE(qml.find("Qt.ToolTip"), std::string::npos);
  EXPECT_NE(qml.find("Qt.BypassWindowManagerHint"), std::string::npos);
  EXPECT_NE(qml.find("Qt.FramelessWindowHint"), std::string::npos);
  EXPECT_NE(qml.find("Qt.WindowTransparentForInput"), std::string::npos);
  EXPECT_NE(qml.find("departureWindow"), std::string::npos);
  EXPECT_NE(qml.find("arrivalWindow"), std::string::npos);
  EXPECT_NE(qml.find("departureSeq"), std::string::npos);
  EXPECT_NE(qml.find("arrivalSeq"), std::string::npos);
  EXPECT_NE(qml.find("Component.onDestruction"), std::string::npos);
  EXPECT_NE(qml.find("data:image/svg+xml;utf8,"), std::string::npos);
  EXPECT_NE(qml.find("fxStyle: \"sun_to_moon\""), std::string::npos);
  EXPECT_NE(qml.find("sunCursorGhostSvg"), std::string::npos);
  EXPECT_NE(qml.find("sunCursorMistSvg"), std::string::npos);
  EXPECT_NE(qml.find("sunSmokePuffSvg"), std::string::npos);
  EXPECT_NE(qml.find("moonCursorGhostSvg"), std::string::npos);
  EXPECT_NE(qml.find("moonCursorMistSvg"), std::string::npos);
  EXPECT_NE(qml.find("moonSmokePuffSvg"), std::string::npos);
  EXPECT_EQ(qml.find("mistRingSvg"), std::string::npos);
  EXPECT_NE(qml.find(R"(targetOutput: "Virtual-\"Stream\"\\Main")"), std::string::npos);

  params.style = sunbeam::cursor_fx::style_t::moon_to_sun;
  const std::string reverse_qml = sunbeam::cursor_fx::generate_kwin_qml_script(params);
  EXPECT_NE(reverse_qml.find("fxStyle: \"moon_to_sun\""), std::string::npos);
}

TEST(SunbeamCursorFxTests, ParsesAndFormatsFxStyles) {
  EXPECT_EQ(sunbeam::cursor_fx::style_to_string(sunbeam::cursor_fx::style_t::sun_to_moon), "sun_to_moon");
  EXPECT_EQ(sunbeam::cursor_fx::style_to_string(sunbeam::cursor_fx::style_t::moon_to_sun), "moon_to_sun");

  sunbeam::cursor_fx::style_t out = sunbeam::cursor_fx::style_t::sun_to_moon;
  EXPECT_TRUE(sunbeam::cursor_fx::parse_style("moon_to_sun", out));
  EXPECT_EQ(out, sunbeam::cursor_fx::style_t::moon_to_sun);
  EXPECT_TRUE(sunbeam::cursor_fx::parse_style("sun_to_moon", out));
  EXPECT_EQ(out, sunbeam::cursor_fx::style_t::sun_to_moon);
  EXPECT_FALSE(sunbeam::cursor_fx::parse_style("rainbow", out));
  EXPECT_FALSE(sunbeam::cursor_fx::parse_style("", out));
}
