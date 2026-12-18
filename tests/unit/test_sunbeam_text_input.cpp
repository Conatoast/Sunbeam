/**
 * @file tests/unit/test_sunbeam_text_input.cpp
 * @brief Test src/sunbeam_text_input.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

// local includes
#include <src/sunbeam_text_input.h>

using namespace std::chrono_literals;

TEST(SunbeamTextInputTests, EncodesLittleEndianPacket) {
  const auto bytes = sunbeam::text_input::encode_packet(
    sunbeam::text_input::FLAG_ACTIVE | sunbeam::text_input::FLAG_HAS_CARET_Y | sunbeam::text_input::FLAG_FROM_CLICK,
    0x1234,
    0xABCD
  );

  EXPECT_EQ(bytes[0], 0x07);
  EXPECT_EQ(bytes[1], 0x00);
  EXPECT_EQ(bytes[2], 0x34);
  EXPECT_EQ(bytes[3], 0x12);
  EXPECT_EQ(bytes[4], 0xCD);
  EXPECT_EQ(bytes[5], 0xAB);
}

TEST(SunbeamTextInputTests, NormalizesAndClampsCaretY) {
  EXPECT_EQ(sunbeam::text_input::normalize_caret_y(500, 0, 0), 0);
  EXPECT_EQ(sunbeam::text_input::normalize_caret_y(-20, 0, 1080), 0);
  EXPECT_EQ(sunbeam::text_input::normalize_caret_y(0, 0, 1080), 0);
  EXPECT_EQ(sunbeam::text_input::normalize_caret_y(540, 0, 1080), 32768);
  EXPECT_EQ(sunbeam::text_input::normalize_caret_y(1080, 0, 1080), 65535);
  EXPECT_EQ(sunbeam::text_input::normalize_caret_y(2000, 0, 1080), 65535);
  // Multi-monitor offset top=1080, height=1440 -> midpoint 1800 -> 32768
  EXPECT_EQ(sunbeam::text_input::normalize_caret_y(1800, 1080, 1440), 32768);
}

TEST(SunbeamTextInputTests, DebouncesBurstOfClicksAndIncrementsSeq) {
  sunbeam::text_input::testing::reset();
  sunbeam::text_input::testing::set_debounce_delay(30ms);
  sunbeam::text_input::set_display_bounds(0, 1000);

  std::atomic<int> probe_calls {0};
  sunbeam::text_input::testing::set_probe([&probe_calls]() {
    probe_calls.fetch_add(1);
    sunbeam::text_input::detection_result_t res;
    res.active = true;
    res.has_caret_y = true;
    res.caret_y = 500;
    return res;
  });

  std::mutex mtx;
  std::condition_variable cv;
  std::vector<sunbeam::text_input::state_t> sent;
  sunbeam::text_input::set_sender([&](const sunbeam::text_input::state_t &st) {
    {
      std::lock_guard lg {mtx};
      sent.push_back(st);
    }
    cv.notify_all();
  });

  sunbeam::text_input::start();

  const auto t0 = std::chrono::steady_clock::now();
  // Rapid burst within debounce window should coalesce into one probe/send
  for (int i = 0; i < 5; ++i) {
    sunbeam::text_input::notify_left_click_release();
  }
  const auto elapsed = std::chrono::steady_clock::now() - t0;
  EXPECT_LT(elapsed, 15ms);

  {
    std::unique_lock ul {mtx};
    ASSERT_TRUE(cv.wait_for(ul, 1s, [&] { return sent.size() >= 1; }));
    EXPECT_EQ(sent.size(), 1u);
    EXPECT_EQ(probe_calls.load(), 1);
    EXPECT_EQ(
      sent[0].flags,
      sunbeam::text_input::FLAG_ACTIVE | sunbeam::text_input::FLAG_HAS_CARET_Y | sunbeam::text_input::FLAG_FROM_CLICK
    );
    EXPECT_EQ(sent[0].caret_y_norm, 32768);
    EXPECT_EQ(sent[0].seq, 1);
  }

  // Second click after settling sends seq=2 with active=false
  sunbeam::text_input::testing::set_probe([&probe_calls]() {
    probe_calls.fetch_add(1);
    return sunbeam::text_input::detection_result_t {};
  });
  sunbeam::text_input::notify_left_click_release();

  {
    std::unique_lock ul {mtx};
    ASSERT_TRUE(cv.wait_for(ul, 1s, [&] { return sent.size() >= 2; }));
    EXPECT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[1].flags, sunbeam::text_input::FLAG_FROM_CLICK);
    EXPECT_EQ(sent[1].caret_y_norm, 0);
    EXPECT_EQ(sent[1].seq, 2);
  }

  sunbeam::text_input::testing::reset();
}
