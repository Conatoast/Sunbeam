/**
 * @file tests/unit/test_sunbeam_virtual_display.cpp
 * @brief Test src/sunbeam_virtual_display.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// local includes
#include <src/sunbeam_vdisplay_backend.h>
#include <src/sunbeam_virtual_display.h>

namespace vd = sunbeam::virtual_display;

TEST(SunbeamVirtualDisplayTests, ScaleModeRoundTripsAndResolution) {
  vd::scale_mode_t parsed = vd::scale_mode_t::auto_scale;
  EXPECT_TRUE(vd::parse_scale_mode("auto", parsed));
  EXPECT_EQ(parsed, vd::scale_mode_t::auto_scale);
  EXPECT_EQ(vd::scale_mode_to_string(parsed), "auto");

  EXPECT_TRUE(vd::parse_scale_mode("100", parsed));
  EXPECT_EQ(parsed, vd::scale_mode_t::s100);
  EXPECT_EQ(vd::scale_mode_to_string(parsed), "100");

  EXPECT_TRUE(vd::parse_scale_mode("125", parsed));
  EXPECT_EQ(parsed, vd::scale_mode_t::s125);
  EXPECT_EQ(vd::scale_mode_to_string(parsed), "125");

  EXPECT_TRUE(vd::parse_scale_mode("150", parsed));
  EXPECT_EQ(parsed, vd::scale_mode_t::s150);
  EXPECT_EQ(vd::scale_mode_to_string(parsed), "150");

  EXPECT_TRUE(vd::parse_scale_mode("175", parsed));
  EXPECT_EQ(parsed, vd::scale_mode_t::s175);
  EXPECT_EQ(vd::scale_mode_to_string(parsed), "175");

  EXPECT_TRUE(vd::parse_scale_mode("200", parsed));
  EXPECT_EQ(parsed, vd::scale_mode_t::s200);
  EXPECT_EQ(vd::scale_mode_to_string(parsed), "200");

  EXPECT_FALSE(vd::parse_scale_mode("300", parsed));
  EXPECT_FALSE(vd::parse_scale_mode("", parsed));

  // Auto scale uses 1.5x when short side >= 1400, else 1.0x
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::auto_scale, 1920, 1080), 1.0);
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::auto_scale, 2316, 904), 1.0);
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::auto_scale, 1812, 2176), 1.5);
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::auto_scale, 2560, 1440), 1.5);

  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::s100, 1812, 2176), 1.0);
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::s125, 1920, 1080), 1.25);
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::s150, 1920, 1080), 1.5);
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::s175, 1920, 1080), 1.75);
  EXPECT_DOUBLE_EQ(vd::resolve_scale_factor(vd::scale_mode_t::s200, 1920, 1080), 2.0);

  EXPECT_EQ(vd::format_scale_arg(1.0), "1");
  EXPECT_EQ(vd::format_scale_arg(1.25), "1.25");
  EXPECT_EQ(vd::format_scale_arg(1.5), "1.5");
  EXPECT_EQ(vd::format_scale_arg(1.75), "1.75");
  EXPECT_EQ(vd::format_scale_arg(2.0), "2");
}

TEST(SunbeamVirtualDisplayTests, ClampsGraceSecondsAndOutputName) {
  EXPECT_EQ(vd::clamp_grace_seconds(-5), vd::GRACE_KEEP_FOREVER);
  EXPECT_EQ(vd::clamp_grace_seconds(-1), vd::GRACE_KEEP_FOREVER);
  EXPECT_EQ(vd::clamp_grace_seconds(0), 0);
  EXPECT_EQ(vd::clamp_grace_seconds(20), 20);
  EXPECT_EQ(vd::clamp_grace_seconds(300), 300);
  EXPECT_EQ(vd::clamp_grace_seconds(999), 300);

  EXPECT_EQ(vd::virtual_output_name("Stream"), "Virtual-Stream");
  EXPECT_EQ(vd::virtual_output_name("Virtual-Stream"), "Virtual-Stream");
  EXPECT_EQ(vd::virtual_output_name(""), "Virtual-Stream");
}

TEST(SunbeamVirtualDisplayTests, ParsesKscreenDoctorOutputWithAnsiEscapes) {
  const std::string sample =
    "\x1b[01;32mOutput: \x1b[0;0m1 Virtual-Stream fd5b143d-0ede-4cde-8d3b-61752b314147\n"
    "\tconnected\n"
    "\t\x1b[01;34mModes: \x1b[0;0m 1:1812x2176@60.00*!  2:2312x904@59.93  5:1920x1080@59.96  6:1808x2176@59.94 \n"
    "\x1b[01;32mOutput: \x1b[0;0m2 Virtual-Stream2 deadbeef\n"
    "\tModes:  9:1280x720@60.00*!\n"
    "\x1b[01;32mOutput: \x1b[0;0m3 DP-2 d773ac69-3a1a-4ec3-9dad-d2b5611e0b28\n"
    "\tconnected\n"
    "\tModes:  7:2560x1440@180.00*!  12:1920x1080@144.00\n";

  EXPECT_TRUE(vd::output_exists_in_kscreen(sample, "Virtual-Stream"));
  EXPECT_TRUE(vd::output_exists_in_kscreen(sample, "Virtual-Stream2"));
  EXPECT_TRUE(vd::output_exists_in_kscreen(sample, "DP-2"));
  EXPECT_FALSE(vd::output_exists_in_kscreen(sample, "Virtual-Other"));
  EXPECT_FALSE(vd::output_exists_in_kscreen(sample, "Virtual-Str"));

  // Exact match
  EXPECT_EQ(vd::parse_kscreen_mode_id(sample, "Virtual-Stream", 1812, 2176), "1");
  EXPECT_EQ(vd::parse_kscreen_mode_id(sample, "Virtual-Stream", 1920, 1080), "5");
  // CVT rounding tolerance (+/- 8px width)
  EXPECT_EQ(vd::parse_kscreen_mode_id(sample, "Virtual-Stream", 2316, 904), "2");
  // Too far away in width or wrong height
  EXPECT_EQ(vd::parse_kscreen_mode_id(sample, "Virtual-Stream", 2325, 904), "");
  EXPECT_EQ(vd::parse_kscreen_mode_id(sample, "Virtual-Stream", 1280, 720), "");
  // Separate output stays isolated
  EXPECT_EQ(vd::parse_kscreen_mode_id(sample, "Virtual-Stream2", 1280, 720), "9");
  EXPECT_EQ(vd::parse_kscreen_mode_id(sample, "DP-2", 2560, 1440), "7");
}

TEST(SunbeamVirtualDisplayTests, EffectiveOutputNameRespectsSupportAndToggle) {
  vd::testing::reset();

  // Supported + enabled -> always Virtual-Stream
  vd::testing::set_supported_override(true);
  vd::config_t cfg;
  cfg.enabled = true;
  vd::set_config(cfg);
  EXPECT_EQ(vd::effective_output_name(""), "Virtual-Stream");
  EXPECT_EQ(vd::effective_output_name("DP-2"), "Virtual-Stream");
  EXPECT_EQ(vd::effective_output_name("Virtual-Stream"), "Virtual-Stream");

  // Supported + disabled -> clear legacy Virtual-Stream, preserve explicit physical monitor
  cfg.enabled = false;
  vd::set_config(cfg);
  EXPECT_EQ(vd::effective_output_name("Virtual-Stream"), "");
  EXPECT_EQ(vd::effective_output_name("DP-2"), "DP-2");
  EXPECT_EQ(vd::effective_output_name(""), "");

  // Unsupported -> leave configured output name untouched
  vd::testing::set_supported_override(false);
  cfg.enabled = true;
  vd::set_config(cfg);
  EXPECT_EQ(vd::effective_output_name("Virtual-Stream"), "Virtual-Stream");
  EXPECT_EQ(vd::effective_output_name("DP-2"), "DP-2");

  vd::testing::reset();
}

TEST(SunbeamVirtualDisplayTests, DetectsLegacyStreamScreenCommands) {
  EXPECT_TRUE(vd::is_legacy_stream_screen_cmd("/home/conatoast/Projects/StreamScreen/stream-start.sh"));
  EXPECT_TRUE(vd::is_legacy_stream_screen_cmd("/home/conatoast/Projects/StreamScreen/stream-stop.sh"));
  EXPECT_TRUE(vd::is_legacy_stream_screen_cmd("bash stream-start.sh --foo"));
  EXPECT_FALSE(vd::is_legacy_stream_screen_cmd("setsid steam steam://open/bigpicture"));
  EXPECT_FALSE(vd::is_legacy_stream_screen_cmd(""));
}

TEST(SunbeamVirtualDisplayTests, WindowsVirtualDisplayHelpers) {
  EXPECT_EQ(vd::backend_to_string(vd::backend_t::none), "none");
  EXPECT_EQ(vd::backend_to_string(vd::backend_t::kwin), "kwin");
  EXPECT_EQ(vd::backend_to_string(vd::backend_t::sudovda), "sudovda");
  EXPECT_EQ(vd::backend_to_string(vd::backend_t::mtt_vdd), "mtt_vdd");

  EXPECT_EQ(vd::dpi_scale_percent_from_factor(1.0), 100);
  EXPECT_EQ(vd::dpi_scale_percent_from_factor(1.25), 125);
  EXPECT_EQ(vd::dpi_scale_percent_from_factor(1.5), 150);
  EXPECT_EQ(vd::dpi_scale_percent_from_factor(1.75), 175);
  EXPECT_EQ(vd::dpi_scale_percent_from_factor(2.0), 200);

  // Recommended scale is 125% (min_rel=-1 => recommended index 1).
  EXPECT_EQ(vd::compute_windows_dpi_relative_step(-1, 4, 100), -1);
  EXPECT_EQ(vd::compute_windows_dpi_relative_step(-1, 4, 125), 0);
  EXPECT_EQ(vd::compute_windows_dpi_relative_step(-1, 4, 150), 1);
  EXPECT_EQ(vd::compute_windows_dpi_relative_step(-1, 4, 200), 3);
  EXPECT_EQ(vd::compute_windows_dpi_relative_step(-1, 4, 400), 4);

  EXPECT_TRUE(vd::is_mtt_vdd_display_name("VDD by MTT", ""));
  EXPECT_TRUE(vd::is_mtt_vdd_display_name("", "Virtual Display Driver"));
  EXPECT_TRUE(vd::is_mtt_vdd_display_name("mttvdd", ""));
  EXPECT_TRUE(vd::is_mtt_vdd_display_name("", "IddSampleDriver"));
  EXPECT_FALSE(vd::is_mtt_vdd_display_name("DELL U2723QE", "Intel(R) Iris(R) Xe Graphics"));
}

TEST(SunbeamVirtualDisplayTests, ScaleWorkerSerializesAndCoalescesRapidUpdates) {
  std::promise<void> first_started;
  std::promise<void> release_first;
  auto release_future = release_first.get_future().share();

  std::mutex log_mutex;
  std::vector<std::pair<std::string, double>> applied;
  std::atomic<int> in_flight {0};
  std::atomic<int> max_in_flight {0};
  std::atomic<int> call_count {0};

  vd::scale_worker_t worker([&](const vd::scale_request_t &req) {
    const int cur = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev = max_in_flight.load(std::memory_order_acquire);
    while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {}

    if (call_count.fetch_add(1, std::memory_order_acq_rel) == 0) {
      first_started.set_value();
      release_future.wait_for(std::chrono::seconds(5));
    }

    {
      std::lock_guard lg {log_mutex};
      applied.emplace_back(req.output_name, req.scale);
    }
    in_flight.fetch_sub(1, std::memory_order_acq_rel);
  });

  // First request starts and blocks inside callback.
  worker.enqueue({"Virtual-Stream", 1.0});
  ASSERT_EQ(first_started.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

  // Rapid subsequent scale updates coalesce to the latest pending value (2.0).
  worker.enqueue({"Virtual-Stream", 1.25});
  worker.enqueue({"Virtual-Stream", 1.5});
  worker.enqueue({"Virtual-Stream", 1.75});
  worker.enqueue({"Virtual-Stream", 2.0});

  release_first.set_value();
  worker.flush();

  EXPECT_EQ(max_in_flight.load(), 1);
  ASSERT_EQ(applied.size(), 2u);
  EXPECT_EQ(applied[0].first, "Virtual-Stream");
  EXPECT_DOUBLE_EQ(applied[0].second, 1.0);
  EXPECT_EQ(applied[1].first, "Virtual-Stream");
  EXPECT_DOUBLE_EQ(applied[1].second, 2.0);

  // Verify stop() cleanly joins and a subsequent enqueue restarts the worker cleanly.
  worker.stop();
  worker.enqueue({"Virtual-Stream", 1.25});
  worker.flush();
  worker.stop();

  ASSERT_EQ(applied.size(), 3u);
  EXPECT_DOUBLE_EQ(applied[2].second, 1.25);
}
