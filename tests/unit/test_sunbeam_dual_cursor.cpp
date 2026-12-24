/**
 * @file tests/unit/test_sunbeam_dual_cursor.cpp
 * @brief Unit tests for src/sunbeam_dual_cursor.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <optional>

// local includes
#include <src/sunbeam_dual_cursor.h>

namespace {
  using sunbeam::dual_cursor::point_t;
  using sunbeam::dual_cursor::rect_t;
  using sunbeam::dual_cursor::state_t;

  rect_t stream_rect() {
    return {5120.0, 0.0, 1208.0, 1451.0};
  }
}  // namespace

TEST(SunbeamDualCursorTests, GeometryHelpersValidateCenterAndClamp) {
  EXPECT_TRUE(sunbeam::dual_cursor::is_valid_rect(stream_rect()));
  EXPECT_FALSE(sunbeam::dual_cursor::is_valid_rect({0.0, 0.0, 0.0, 100.0}));
  EXPECT_FALSE(sunbeam::dual_cursor::is_valid_rect({0.0, 0.0, 100.0, -5.0}));

  const point_t center = sunbeam::dual_cursor::rect_center({100.0, 200.0, 400.0, 300.0});
  EXPECT_DOUBLE_EQ(center.x, 300.0);
  EXPECT_DOUBLE_EQ(center.y, 350.0);

  const rect_t bounds {100.0, 50.0, 200.0, 100.0};
  const point_t inside = sunbeam::dual_cursor::clamp_point_to_rect({150.0, 80.0}, bounds);
  EXPECT_DOUBLE_EQ(inside.x, 150.0);
  EXPECT_DOUBLE_EQ(inside.y, 80.0);

  const point_t clamped_low = sunbeam::dual_cursor::clamp_point_to_rect({-20.0, 10.0}, bounds);
  EXPECT_DOUBLE_EQ(clamped_low.x, 100.0);
  EXPECT_DOUBLE_EQ(clamped_low.y, 50.0);

  const point_t clamped_high = sunbeam::dual_cursor::clamp_point_to_rect({999.0, 500.0}, bounds);
  EXPECT_DOUBLE_EQ(clamped_high.x, 300.0);
  EXPECT_DOUBLE_EQ(clamped_high.y, 150.0);

  // Invalid rect leaves point untouched.
  const point_t unchanged = sunbeam::dual_cursor::clamp_point_to_rect({42.0, -7.0}, {0.0, 0.0, 0.0, 0.0});
  EXPECT_DOUBLE_EQ(unchanged.x, 42.0);
  EXPECT_DOUBLE_EQ(unchanged.y, -7.0);
}

TEST(SunbeamDualCursorTests, FallsBackToTargetCenterWhenStreamPosUnsetAndRespectsDisabled) {
  state_t dc;
  dc.reset_session("Virtual-Stream");
  const rect_t target = stream_rect();
  const rect_t desktop {0.0, 0.0, 6328.0, 1451.0};

  // Cursor is on desk monitor, target_rect is learned, no prior stream pos yet.
  auto s1 = dc.on_kwin_cursor_moved(1000, "DP-1", {900.0, 600.0}, false, target, desktop);
  EXPECT_FALSE(s1.snap_to_desk);

  // Relative Moonbeam activity snaps into center of target_rect.
  auto snap = dc.on_stream_input(1100, std::nullopt);
  ASSERT_TRUE(snap.has_value());
  EXPECT_DOUBLE_EQ(snap->x, target.x + target.width * 0.5);
  EXPECT_DOUBLE_EQ(snap->y, target.y + target.height * 0.5);

  // When disabled, neither desk->stream nor stream->desk snaps occur.
  dc.enabled = false;
  auto s2 = dc.on_kwin_cursor_moved(1500, "DP-1", {1000.0, 600.0}, false, target, desktop);
  EXPECT_FALSE(s2.snap_to_desk);
  EXPECT_FALSE(dc.on_stream_input(1600, std::nullopt).has_value());
  auto s3 = dc.on_kwin_cursor_moved(1900, "Virtual-Stream", {5600.0, 400.0}, false, target, desktop);
  EXPECT_FALSE(s3.snap_to_desk);
  auto s4 = dc.on_kwin_cursor_moved(2000, "Virtual-Stream", {5700.0, 400.0}, false, target, desktop);
  EXPECT_FALSE(s4.snap_to_desk);
}

TEST(SunbeamDualCursorTests, RuntimeLockFreeSessionGateAndEnabledToggle) {
  const bool prev_enabled = sunbeam::dual_cursor::is_enabled();
  sunbeam::dual_cursor::clear_session();
  EXPECT_FALSE(sunbeam::dual_cursor::is_session_active());
  EXPECT_FALSE(sunbeam::dual_cursor::notify_stream_pointer_activity().has_value());

  sunbeam::dual_cursor::set_enabled(false);
  EXPECT_FALSE(sunbeam::dual_cursor::is_enabled());
  sunbeam::dual_cursor::set_enabled(true);
  EXPECT_TRUE(sunbeam::dual_cursor::is_enabled());

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  sunbeam::dual_cursor::set_session_active("Virtual-Stream");
  EXPECT_TRUE(sunbeam::dual_cursor::is_session_active());
  sunbeam::dual_cursor::notify_stream_pointer_abs(5500.0, 500.0);
  EXPECT_FALSE(sunbeam::dual_cursor::notify_stream_pointer_activity().has_value());
  sunbeam::dual_cursor::clear_session();
  EXPECT_FALSE(sunbeam::dual_cursor::is_session_active());
#endif

  sunbeam::dual_cursor::set_enabled(prev_enabled);
}
