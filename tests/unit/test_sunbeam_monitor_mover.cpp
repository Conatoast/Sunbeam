/**
 * @file tests/unit/test_sunbeam_monitor_mover.cpp
 * @brief Test src/sunbeam_monitor_mover.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <vector>

// local includes
#include <src/sunbeam_monitor_mover.h>

namespace mm = sunbeam::monitor_mover;

TEST(SunbeamMonitorMoverTests, SortsMonitorsAndFormatsLabels) {
  std::vector<mm::monitor_info_t> mons {
    {
      .device_name = R"(\\.\DISPLAY2)",
      .friendly_name = "Sunbeam",
      .bounds = {1920, 0, 3732, 2176},
      .work_area = {1920, 0, 3732, 2176},
      .is_primary = false,
      .is_virtual_stream = true,
    },
    {
      .device_name = R"(\\.\DISPLAY3)",
      .friendly_name = "DELL U2723QE",
      .bounds = {-2560, 0, 0, 1440},
      .work_area = {-2560, 0, 0, 1400},
      .is_primary = false,
      .is_virtual_stream = false,
    },
    {
      .device_name = R"(\\.\DISPLAY1)",
      .friendly_name = "Laptop Panel",
      .bounds = {0, 0, 1920, 1080},
      .work_area = {0, 0, 1920, 1040},
      .is_primary = true,
      .is_virtual_stream = false,
    },
  };

  mm::sort_monitors(mons);
  ASSERT_EQ(mons.size(), 3u);
  EXPECT_EQ(mons[0].device_name, R"(\\.\DISPLAY3)");
  EXPECT_EQ(mons[1].device_name, R"(\\.\DISPLAY1)");
  EXPECT_EQ(mons[2].device_name, R"(\\.\DISPLAY2)");

  EXPECT_EQ(mm::format_monitor_label(1, mons[0]), "Monitor 1 (DELL U2723QE)");
  EXPECT_EQ(mm::format_monitor_label(2, mons[1]), "Monitor 2 (Primary)");
  EXPECT_EQ(mm::format_monitor_label(3, mons[2]), "Monitor 3 (Sunbeam Stream)");
}

TEST(SunbeamMonitorMoverTests, FormatsWindowMenuLabelsCleanly) {
  EXPECT_EQ(mm::format_window_menu_label("  Visual Studio\tCode  ", 44), "Visual Studio Code");
  EXPECT_EQ(
    mm::format_window_menu_label("A very long browser tab title that definitely overflows", 20),
    "A very long brows..."
  );
}

TEST(SunbeamMonitorMoverTests, ComputesTargetRectWithClampingForFoldScreens) {
  const mm::rect_t laptop_work {0, 0, 1920, 1040};
  const mm::rect_t fold_cover {1920, 0, 1920 + 904, 2316};
  const mm::rect_t fold_inner {1920, 0, 1920 + 1812, 2176};
  const mm::rect_t left_mon {-2560, 0, 0, 1400};

  // Wide 1600x900 laptop window onto Fold4 cover (904px wide) clamps width and keeps onscreen.
  const mm::rect_t win_wide {200, 100, 1800, 1000};
  const auto on_cover = mm::compute_target_rect(win_wide, laptop_work, fold_cover);
  EXPECT_EQ(on_cover.width(), 904);
  EXPECT_EQ(on_cover.height(), 900);
  EXPECT_GE(on_cover.left, fold_cover.left);
  EXPECT_LE(on_cover.right, fold_cover.right);
  EXPECT_GE(on_cover.top, fold_cover.top);
  EXPECT_LE(on_cover.bottom, fold_cover.bottom);

  // Same window onto Fold4 inner (1812x2176) keeps full 1600x900 size and stays onscreen.
  const auto on_inner = mm::compute_target_rect(win_wide, laptop_work, fold_inner);
  EXPECT_EQ(on_inner.width(), 1600);
  EXPECT_EQ(on_inner.height(), 900);
  EXPECT_GE(on_inner.left, fold_inner.left);
  EXPECT_LE(on_inner.right, fold_inner.right);
  EXPECT_GE(on_inner.top, fold_inner.top);
  EXPECT_LE(on_inner.bottom, fold_inner.bottom);

  // Moving to negative-coordinate monitor preserves valid coordinates.
  const auto on_left = mm::compute_target_rect(mm::rect_t {100, 100, 900, 700}, laptop_work, left_mon);
  EXPECT_EQ(on_left.width(), 800);
  EXPECT_EQ(on_left.height(), 600);
  EXPECT_GE(on_left.left, left_mon.left);
  EXPECT_LE(on_left.right, left_mon.right);
}

TEST(SunbeamMonitorMoverTests, ChoosesStreamDisplayOrCyclesMonitors) {
  std::vector<mm::monitor_info_t> with_stream {
    {.device_name = "D1", .is_primary = true},
    {.device_name = "D2"},
    {.device_name = "D3", .is_virtual_stream = true},
  };
  EXPECT_EQ(mm::choose_quick_toggle_monitor(with_stream, "D1"), "D3");
  EXPECT_EQ(mm::choose_quick_toggle_monitor(with_stream, "D2"), "D3");
  EXPECT_EQ(mm::choose_quick_toggle_monitor(with_stream, "D3"), "D1");

  std::vector<mm::monitor_info_t> no_stream {
    {.device_name = "D1", .is_primary = true},
    {.device_name = "D2"},
  };
  EXPECT_EQ(mm::choose_quick_toggle_monitor(no_stream, "D1"), "D2");
  EXPECT_EQ(mm::choose_quick_toggle_monitor(no_stream, "D2"), "D1");

  std::vector<mm::monitor_info_t> single {{.device_name = "D1", .is_primary = true}};
  EXPECT_EQ(mm::choose_quick_toggle_monitor(single, "D1"), "");
}

TEST(SunbeamMonitorMoverTests, FiltersSystemWindowClasses) {
  EXPECT_FALSE(mm::is_eligible_window_class("Progman"));
  EXPECT_FALSE(mm::is_eligible_window_class("WorkerW"));
  EXPECT_FALSE(mm::is_eligible_window_class("Shell_TrayWnd"));
  EXPECT_FALSE(mm::is_eligible_window_class("#32768"));
  EXPECT_FALSE(mm::is_eligible_window_class("SunbeamMonitorMoverCompanion"));
  EXPECT_FALSE(mm::is_eligible_window_class(""));
  EXPECT_TRUE(mm::is_eligible_window_class("Chrome_WidgetWin_1"));
  EXPECT_TRUE(mm::is_eligible_window_class("CabinetWClass"));
}
