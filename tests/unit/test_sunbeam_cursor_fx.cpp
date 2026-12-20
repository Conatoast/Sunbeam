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

TEST(SunbeamCursorFxTests, IgnoresSameMonitorTapAndTriggersBidirectionalDeparture) {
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

  // Bidirectional jump from Virtual-Stream back to DP-2 triggers from_stream poof.
  sunbeam::cursor_fx::transition_sample_t leaving;
  leaving.prev_screen = "Virtual-Stream";
  leaving.curr_screen = "DP-2";
  leaving.target_output = "Virtual-Stream";
  leaving.prev_pos = {5600.0, 600.0};
  leaving.curr_pos = {800.0, 600.0};
  leaving.target_rect = virtual_stream_rect();
  leaving.dt_since_prev_move_ms = 500.0;
  leaving.ms_since_last_trigger = 1000.0;
  EXPECT_EQ(
    sunbeam::cursor_fx::evaluate_cursor_teleport_fx(leaving),
    sunbeam::cursor_fx::cursor_direction_t::from_stream
  );
  EXPECT_TRUE(sunbeam::cursor_fx::should_trigger_teleport_fx(leaving));

  // Continuous physical edge crossing leaving Virtual-Stream is ignored.
  sunbeam::cursor_fx::transition_sample_t leaving_edge;
  leaving_edge.prev_screen = "Virtual-Stream";
  leaving_edge.curr_screen = "DP-1";
  leaving_edge.target_output = "Virtual-Stream";
  leaving_edge.prev_pos = {5132.0, 700.0};
  leaving_edge.curr_pos = {5110.0, 700.0};
  leaving_edge.target_rect = virtual_stream_rect();
  leaving_edge.dt_since_prev_move_ms = 8.0;
  leaving_edge.ms_since_last_trigger = 1000.0;
  EXPECT_EQ(
    sunbeam::cursor_fx::evaluate_cursor_teleport_fx(leaving_edge),
    sunbeam::cursor_fx::cursor_direction_t::none
  );
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_teleport_fx(leaving_edge));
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

  // Window particle styles
  EXPECT_EQ(sunbeam::cursor_fx::window_style_to_string(sunbeam::cursor_fx::window_style_t::curl_dust), "curl_dust");
  EXPECT_EQ(sunbeam::cursor_fx::window_style_to_string(sunbeam::cursor_fx::window_style_t::wind_powder), "wind_powder");
  sunbeam::cursor_fx::window_style_t win_out = sunbeam::cursor_fx::window_style_t::curl_dust;
  EXPECT_TRUE(sunbeam::cursor_fx::parse_window_style("wind_powder", win_out));
  EXPECT_EQ(win_out, sunbeam::cursor_fx::window_style_t::wind_powder);
  EXPECT_TRUE(sunbeam::cursor_fx::parse_window_style("curl_dust", win_out));
  EXPECT_EQ(win_out, sunbeam::cursor_fx::window_style_t::curl_dust);
  EXPECT_FALSE(sunbeam::cursor_fx::parse_window_style("silk_wisp", win_out));
  EXPECT_FALSE(sunbeam::cursor_fx::parse_window_style("", win_out));

  // Window particle density levels & scale factors
  EXPECT_EQ(sunbeam::cursor_fx::particle_density_to_string(sunbeam::cursor_fx::particle_density_t::low), "low");
  EXPECT_EQ(sunbeam::cursor_fx::particle_density_to_string(sunbeam::cursor_fx::particle_density_t::medium), "medium");
  EXPECT_EQ(sunbeam::cursor_fx::particle_density_to_string(sunbeam::cursor_fx::particle_density_t::high), "high");
  sunbeam::cursor_fx::particle_density_t den_out = sunbeam::cursor_fx::particle_density_t::medium;
  EXPECT_TRUE(sunbeam::cursor_fx::parse_particle_density("low", den_out));
  EXPECT_EQ(den_out, sunbeam::cursor_fx::particle_density_t::low);
  EXPECT_TRUE(sunbeam::cursor_fx::parse_particle_density("high", den_out));
  EXPECT_EQ(den_out, sunbeam::cursor_fx::particle_density_t::high);
  EXPECT_TRUE(sunbeam::cursor_fx::parse_particle_density("medium", den_out));
  EXPECT_EQ(den_out, sunbeam::cursor_fx::particle_density_t::medium);
  EXPECT_FALSE(sunbeam::cursor_fx::parse_particle_density("ultra", den_out));
  EXPECT_DOUBLE_EQ(sunbeam::cursor_fx::particle_density_scale(sunbeam::cursor_fx::particle_density_t::low), 0.55);
  EXPECT_DOUBLE_EQ(sunbeam::cursor_fx::particle_density_scale(sunbeam::cursor_fx::particle_density_t::medium), 1.0);
  EXPECT_DOUBLE_EQ(sunbeam::cursor_fx::particle_density_scale(sunbeam::cursor_fx::particle_density_t::high), 1.55);

  // Continuous density & particle size percentage helpers
  EXPECT_EQ(sunbeam::cursor_fx::clamp_window_density_percent(10), 25);
  EXPECT_EQ(sunbeam::cursor_fx::clamp_window_density_percent(150), 150);
  EXPECT_EQ(sunbeam::cursor_fx::clamp_window_density_percent(500), 300);
  EXPECT_EQ(sunbeam::cursor_fx::clamp_window_particle_size_percent(5), 35);
  EXPECT_EQ(sunbeam::cursor_fx::clamp_window_particle_size_percent(70), 70);
  EXPECT_EQ(sunbeam::cursor_fx::clamp_window_particle_size_percent(999), 200);
  EXPECT_EQ(sunbeam::cursor_fx::density_percent_from_bucket(sunbeam::cursor_fx::particle_density_t::low), 60);
  EXPECT_EQ(sunbeam::cursor_fx::density_percent_from_bucket(sunbeam::cursor_fx::particle_density_t::medium), 150);
  EXPECT_EQ(sunbeam::cursor_fx::density_percent_from_bucket(sunbeam::cursor_fx::particle_density_t::high), 230);
  EXPECT_EQ(sunbeam::cursor_fx::density_bucket_from_percent(60), sunbeam::cursor_fx::particle_density_t::low);
  EXPECT_EQ(sunbeam::cursor_fx::density_bucket_from_percent(150), sunbeam::cursor_fx::particle_density_t::medium);
  EXPECT_EQ(sunbeam::cursor_fx::density_bucket_from_percent(230), sunbeam::cursor_fx::particle_density_t::high);
  EXPECT_DOUBLE_EQ(sunbeam::cursor_fx::window_density_scale_from_percent(150), 1.5);
  EXPECT_DOUBLE_EQ(sunbeam::cursor_fx::window_particle_size_scale_from_percent(70), 0.7);
}

TEST(SunbeamCursorFxTests, ClassifiesWindowDirectionsAndMirrorsPalettes) {
  using sunbeam::cursor_fx::style_t;
  using sunbeam::cursor_fx::window_direction_t;

  EXPECT_EQ(
    sunbeam::cursor_fx::classify_window_direction("DP-2", "Virtual-Stream", "Virtual-Stream"),
    window_direction_t::to_stream
  );
  EXPECT_EQ(
    sunbeam::cursor_fx::classify_window_direction("Virtual-Stream", "DP-1", "Virtual-Stream"),
    window_direction_t::from_stream
  );
  EXPECT_EQ(
    sunbeam::cursor_fx::classify_window_direction("DP-2", "DP-1", "Virtual-Stream"),
    window_direction_t::none
  );
  EXPECT_EQ(
    sunbeam::cursor_fx::classify_window_direction("Virtual-Stream", "Virtual-Stream", "Virtual-Stream"),
    window_direction_t::none
  );
  EXPECT_EQ(
    sunbeam::cursor_fx::classify_window_direction("", "Virtual-Stream", "Virtual-Stream"),
    window_direction_t::none
  );
  EXPECT_EQ(
    sunbeam::cursor_fx::classify_window_direction("DP-2", "", "Virtual-Stream"),
    window_direction_t::none
  );
  EXPECT_EQ(
    sunbeam::cursor_fx::classify_window_direction("DP-2", "Virtual-Stream", ""),
    window_direction_t::none
  );

  // sun_to_moon: PC side is gold (true), stream side is purple (false).
  EXPECT_TRUE(sunbeam::cursor_fx::use_sun_palette(style_t::sun_to_moon, false));
  EXPECT_FALSE(sunbeam::cursor_fx::use_sun_palette(style_t::sun_to_moon, true));
  // moon_to_sun: PC side is purple (false), stream side is gold (true).
  EXPECT_FALSE(sunbeam::cursor_fx::use_sun_palette(style_t::moon_to_sun, false));
  EXPECT_TRUE(sunbeam::cursor_fx::use_sun_palette(style_t::moon_to_sun, true));
}

TEST(SunbeamCursorFxTests, TriggersWindowTeleportBothDirectionsAndSkipsDrags) {
  auto make_valid = []() {
    sunbeam::cursor_fx::window_transition_sample_t s;
    s.prev_screen = "DP-2";
    s.curr_screen = "Virtual-Stream";
    s.target_output = "Virtual-Stream";
    s.prev_rect = {100.0, 120.0, 1200.0, 800.0};
    s.curr_rect = {5180.0, 60.0, 1080.0, 900.0};
    s.normal_or_dialog = true;
    s.excluded_window = false;
    s.interactive_move = false;
    s.interactive_resize = false;
    s.minimized = false;
    s.ms_since_interactive_move = 1000.0;
    s.ms_since_last_trigger = 1000.0;
    return s;
  };

  auto to_stream = make_valid();
  EXPECT_TRUE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(to_stream));

  auto from_stream = make_valid();
  from_stream.prev_screen = "Virtual-Stream";
  from_stream.curr_screen = "DP-1";
  EXPECT_TRUE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(from_stream));

  auto pc_to_pc = make_valid();
  pc_to_pc.prev_screen = "DP-2";
  pc_to_pc.curr_screen = "DP-1";
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(pc_to_pc));

  auto same_screen = make_valid();
  same_screen.prev_screen = "DP-2";
  same_screen.curr_screen = "DP-2";
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(same_screen));

  auto dragging = make_valid();
  dragging.interactive_move = true;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(dragging));

  auto resizing = make_valid();
  resizing.interactive_resize = true;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(resizing));

  auto just_dragged = make_valid();
  just_dragged.ms_since_interactive_move = 180.0;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(just_dragged));

  auto minimized = make_valid();
  minimized.minimized = true;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(minimized));

  auto excluded = make_valid();
  excluded.excluded_window = true;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(excluded));

  auto special = make_valid();
  special.normal_or_dialog = false;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(special));

  auto tiny_prev = make_valid();
  tiny_prev.prev_rect.width = 24.0;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(tiny_prev));

  auto tiny_curr = make_valid();
  tiny_curr.curr_rect.height = 16.0;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(tiny_curr));

  auto cooling = make_valid();
  cooling.ms_since_last_trigger = 200.0;
  EXPECT_FALSE(sunbeam::cursor_fx::should_trigger_window_teleport_fx(cooling));
}

TEST(SunbeamCursorFxTests, GeneratesWindowTeleportOverlayAndFeatureFlags) {
  sunbeam::cursor_fx::qml_script_params_t params;
  params.target_output = "Virtual-Stream";
  params.cursor_enabled = false;
  params.window_enabled = true;
  const std::string qml = sunbeam::cursor_fx::generate_kwin_qml_script(params);

  EXPECT_NE(qml.find("cursorEnabled: false"), std::string::npos);
  EXPECT_NE(qml.find("windowEnabled: true"), std::string::npos);
  EXPECT_NE(qml.find("windowDepartureWindow"), std::string::npos);
  EXPECT_NE(qml.find("windowArrivalWindow"), std::string::npos);
  EXPECT_NE(qml.find("windowArrivalDelayTimer"), std::string::npos);
  EXPECT_NE(qml.find("function onWindowAdded(w)"), std::string::npos);
  EXPECT_NE(qml.find("function onWindowRemoved(w)"), std::string::npos);
  EXPECT_NE(qml.find("enumerateWindows"), std::string::npos);
  EXPECT_NE(qml.find("Workspace.stackingOrder"), std::string::npos);
  EXPECT_NE(qml.find("Workspace.windows"), std::string::npos);
  EXPECT_NE(qml.find("typeof Workspace.windowList === \"function\""), std::string::npos);
  EXPECT_NE(qml.find("w.minimizedChanged.connect"), std::string::npos);
  EXPECT_NE(qml.find("w.outputChanged.connect"), std::string::npos);
  EXPECT_NE(qml.find("useSunPalette"), std::string::npos);
  EXPECT_NE(qml.find("import QtQuick.Effects"), std::string::npos);
  EXPECT_NE(qml.find("MultiEffect"), std::string::npos);
  EXPECT_NE(qml.find("depGlowEffect"), std::string::npos);
  EXPECT_NE(qml.find("arrGlowEffect"), std::string::npos);
  EXPECT_EQ(qml.find("import QtQuick.Particles"), std::string::npos);
  EXPECT_EQ(qml.find("TrailEmitter"), std::string::npos);
  EXPECT_EQ(qml.find("depTrailCanvas"), std::string::npos);
  EXPECT_EQ(qml.find("depGrainCanvas"), std::string::npos);
  EXPECT_EQ(qml.find("lineCap = \"round\""), std::string::npos);
  EXPECT_NE(qml.find("depCanvas"), std::string::npos);
  EXPECT_NE(qml.find("arrCanvas"), std::string::npos);
  EXPECT_NE(qml.find("paintPending"), std::string::npos);
  EXPECT_NE(qml.find("lineCap = \"butt\""), std::string::npos);
  EXPECT_NE(qml.find("buildCurlField"), std::string::npos);
  EXPECT_NE(qml.find("fbm2"), std::string::npos);
  EXPECT_NE(qml.find("sampleWindowPoint"), std::string::npos);
  EXPECT_NE(qml.find("destination-out"), std::string::npos);
  EXPECT_NE(qml.find("source-over"), std::string::npos);
  EXPECT_NE(qml.find("windowFxStyle: \"curl_dust\""), std::string::npos);
  EXPECT_NE(qml.find("windowDensityScale: 1.5"), std::string::npos);
  EXPECT_NE(qml.find("windowParticleSizeScale: 0.7"), std::string::npos);
  EXPECT_NE(qml.find("#6c38ce"), std::string::npos);
  EXPECT_NE(qml.find("easeOutQuart"), std::string::npos);
  EXPECT_NE(qml.find("untrackAllWindows()"), std::string::npos);
  EXPECT_EQ(qml.find("var wins = Workspace.windowList();"), std::string::npos);
  EXPECT_EQ(qml.find("__CURSOR_ENABLED__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_ENABLED__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_FX_STYLE__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_DENSITY_SCALE__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_PARTICLE_SIZE_SCALE__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_DEPARTURE_MS__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_ARRIVAL_DELAY_MS__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_ARRIVAL_MS__"), std::string::npos);
  EXPECT_EQ(qml.find("__WINDOW_COOLDOWN_MS__"), std::string::npos);
  EXPECT_NE(qml.find("function playCursorPoof("), std::string::npos);
  EXPECT_NE(qml.find("dualCursorEnabled:"), std::string::npos);
  EXPECT_NE(qml.find("ReportCursor"), std::string::npos);
  EXPECT_EQ(qml.find("__DUAL_CURSOR_ENABLED__"), std::string::npos);
  EXPECT_EQ(qml.find("__DBUS_SERVICE__"), std::string::npos);

  params.window_style = sunbeam::cursor_fx::window_style_t::wind_powder;
  params.window_density_percent = 260;
  params.window_particle_size_percent = 55;
  const std::string wind_qml = sunbeam::cursor_fx::generate_kwin_qml_script(params);
  EXPECT_NE(wind_qml.find("windowFxStyle: \"wind_powder\""), std::string::npos);
  EXPECT_NE(wind_qml.find("windowDensityScale: 2.6"), std::string::npos);
  EXPECT_NE(wind_qml.find("windowParticleSizeScale: 0.55"), std::string::npos);
}

TEST(SunbeamCursorFxTests, DualCursorStateSnapsDeskAndStreamWithoutBreakingEdgeDrag) {
  sunbeam::cursor_fx::dual_cursor_state_t dc;
  dc.reset_session("Virtual-Stream");
  const sunbeam::cursor_fx::rect_t target = virtual_stream_rect();
  const sunbeam::cursor_fx::rect_t desktop {0.0, 0.0, 6328.0, 1451.0};

  // User moves physical mouse on DP-1.
  auto s1 = dc.on_kwin_cursor_moved(1000, "DP-1", {1200.0, 700.0}, false, target, desktop);
  EXPECT_FALSE(s1.snap_to_desk);

  // Moonbeam taps inside Virtual-Stream.
  EXPECT_FALSE(dc.on_stream_input(1100, sunbeam::cursor_fx::point_t {5600.0, 400.0}).has_value());
  auto s2 = dc.on_kwin_cursor_moved(1120, "Virtual-Stream", {5600.0, 400.0}, false, target, desktop);
  EXPECT_FALSE(s2.snap_to_desk);

  // Motion within STREAM_INPUT_HOLD_MS does not snap back.
  auto s3 = dc.on_kwin_cursor_moved(1200, "Virtual-Stream", {5650.0, 400.0}, false, target, desktop);
  EXPECT_FALSE(s3.snap_to_desk);

  // After hold expires, physical desk mouse moves >= 12px -> snaps back to DP-1!
  auto s4 = dc.on_kwin_cursor_moved(1500, "Virtual-Stream", {5680.0, 400.0}, false, target, desktop);
  EXPECT_TRUE(s4.snap_to_desk);
  EXPECT_DOUBLE_EQ(s4.to.x, 1200.0);
  EXPECT_DOUBLE_EQ(s4.to.y, 700.0);
  EXPECT_DOUBLE_EQ(s4.from.x, 5650.0);

  // Inside suppress window, echo moves do not re-trigger.
  auto s5 = dc.on_kwin_cursor_moved(1550, "Virtual-Stream", {5700.0, 400.0}, false, target, desktop);
  EXPECT_FALSE(s5.snap_to_desk);

  // After suppress window, cursor on DP-1 updates desk position, then Moonbeam relative activity snaps to saved stream pos.
  auto s6 = dc.on_kwin_cursor_moved(1800, "DP-1", {1300.0, 750.0}, false, target, desktop);
  EXPECT_FALSE(s6.snap_to_desk);
  auto back = dc.on_stream_input(1900, std::nullopt);
  ASSERT_TRUE(back.has_value());
  EXPECT_DOUBLE_EQ(back->x, 5650.0);
  EXPECT_DOUBLE_EQ(back->y, 400.0);

  // Intentional physical edge crossing onto Virtual-Stream must NOT snap back.
  auto s7 = dc.on_kwin_cursor_moved(2200, "DP-1", {5110.0, 700.0}, false, target, desktop);
  EXPECT_FALSE(s7.snap_to_desk);
  auto s8 = dc.on_kwin_cursor_moved(2210, "Virtual-Stream", {5130.0, 700.0}, true, target, desktop);
  EXPECT_FALSE(s8.snap_to_desk);
  auto s9 = dc.on_kwin_cursor_moved(2500, "Virtual-Stream", {5300.0, 700.0}, false, target, desktop);
  EXPECT_FALSE(s9.snap_to_desk);
}
