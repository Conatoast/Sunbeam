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

#if defined(__linux__) && defined(SUNBEAM_HAS_ATSPI)
  #include <cstdio>
  #include <cstdlib>
  #include <sys/wait.h>
  #include <thread>
  #include <unistd.h>
#endif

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

  const auto ext_bytes = sunbeam::text_input::encode_packet(
    sunbeam::text_input::FLAG_ACTIVE |
      sunbeam::text_input::FLAG_FROM_CLICK |
      sunbeam::text_input::FLAG_INDIRECT_FOCUS |
      sunbeam::text_input::FLAG_DOCUMENT_EDITOR,
    0,
    1
  );
  EXPECT_EQ(ext_bytes[0], 0x1D);
}

TEST(SunbeamTextInputTests, HitTestsPointNearRect) {
  const sunbeam::text_input::rect_t box {100, 200, 300, 40};
  EXPECT_TRUE(sunbeam::text_input::is_point_near_rect(150, 220, box));
  EXPECT_TRUE(sunbeam::text_input::is_point_near_rect(68, 168, box, 32));
  EXPECT_FALSE(sunbeam::text_input::is_point_near_rect(67, 220, box, 32));
  EXPECT_FALSE(sunbeam::text_input::is_point_near_rect(450, 220, box, 32));

  // Tiny hidden textarea (e.g. Monaco inputarea) gets at least 48px padding
  const sunbeam::text_input::rect_t tiny {500, 500, 1, 20};
  EXPECT_TRUE(sunbeam::text_input::is_point_near_rect(540, 510, tiny, 32));
  EXPECT_FALSE(sunbeam::text_input::is_point_near_rect(600, 510, tiny, 32));

  EXPECT_FALSE(sunbeam::text_input::is_point_near_rect(0, 0, sunbeam::text_input::rect_t {}));
}

TEST(SunbeamTextInputTests, ClassifiesDocumentEditorsVsCompactInputs) {
  const sunbeam::text_input::rect_t compact {100, 900, 600, 80};
  const sunbeam::text_input::rect_t tall {100, 100, 800, 700};

  // Document role or editor attribute -> document editor
  EXPECT_TRUE(sunbeam::text_input::classify_document_editor(true, false, false, false, false, false, compact, 1080));
  EXPECT_TRUE(sunbeam::text_input::classify_document_editor(false, false, false, false, true, true, compact, 1080));

  // Tall multi-line editor (>= 300px and >= 30% of display height) -> document editor
  EXPECT_TRUE(sunbeam::text_input::classify_document_editor(false, false, false, false, true, false, tall, 1080));

  // Compact multi-line chat box -> not a document editor
  EXPECT_FALSE(sunbeam::text_input::classify_document_editor(false, false, false, false, true, false, compact, 1080));

  // Single-line, password, and terminal never classify as document editor
  EXPECT_FALSE(sunbeam::text_input::classify_document_editor(true, true, false, false, false, true, tall, 1080));
  EXPECT_FALSE(sunbeam::text_input::classify_document_editor(true, false, true, false, false, true, tall, 1080));
  EXPECT_FALSE(sunbeam::text_input::classify_document_editor(true, false, false, true, false, true, tall, 1080));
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
    ASSERT_TRUE(cv.wait_for(ul, 1s, [&] {
      return sent.size() >= 1;
    }));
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
    ASSERT_TRUE(cv.wait_for(ul, 1s, [&] {
      return sent.size() >= 2;
    }));
    EXPECT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[1].flags, sunbeam::text_input::FLAG_FROM_CLICK);
    EXPECT_EQ(sent[1].caret_y_norm, 0);
    EXPECT_EQ(sent[1].seq, 2);
  }

  sunbeam::text_input::testing::reset();
}

TEST(SunbeamTextInputTests, PropagatesIndirectAndDocumentFlagsOnlyWhenActive) {
  sunbeam::text_input::testing::reset();
  sunbeam::text_input::testing::set_debounce_delay(10ms);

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

  sunbeam::text_input::testing::set_probe([]() {
    sunbeam::text_input::detection_result_t res;
    res.active = true;
    res.indirect_focus = true;
    res.document_editor = true;
    return res;
  });

  sunbeam::text_input::start();
  sunbeam::text_input::notify_left_click_release();

  {
    std::unique_lock ul {mtx};
    ASSERT_TRUE(cv.wait_for(ul, 1s, [&] {
      return sent.size() >= 1;
    }));
    EXPECT_EQ(
      sent[0].flags,
      sunbeam::text_input::FLAG_ACTIVE |
        sunbeam::text_input::FLAG_FROM_CLICK |
        sunbeam::text_input::FLAG_INDIRECT_FOCUS |
        sunbeam::text_input::FLAG_DOCUMENT_EDITOR
    );
  }

  // Inactive probe must not leak indirect/document flags
  sunbeam::text_input::testing::set_probe([]() {
    sunbeam::text_input::detection_result_t res;
    res.active = false;
    res.indirect_focus = true;
    res.document_editor = true;
    return res;
  });
  sunbeam::text_input::notify_left_click_release();

  {
    std::unique_lock ul {mtx};
    ASSERT_TRUE(cv.wait_for(ul, 1s, [&] {
      return sent.size() >= 2;
    }));
    EXPECT_EQ(sent[1].flags, sunbeam::text_input::FLAG_FROM_CLICK);
  }

  sunbeam::text_input::testing::reset();
}

TEST(SunbeamTextInputTests, NormalizesWindowLocalRectForScaledChromiumAndNativeWindows) {
  // Antigravity on 1.5x Wayland: frame is logical (1208x1407), document web and DOM nodes are physical (1812x2111)
  const sunbeam::text_input::rect_t ag_frame {0, 0, 1208, 1407};
  const sunbeam::text_input::rect_t ag_doc {0, 0, 1812, 2111};
  const sunbeam::text_input::rect_t ag_input {417, 1959, 1021, 60};
  const auto ag_local = sunbeam::text_input::normalize_window_local_rect(ag_input, ag_frame, ag_doc, 1.5);
  EXPECT_EQ(ag_local.x, 278);
  EXPECT_EQ(ag_local.y, 1306);
  EXPECT_EQ(ag_local.width, 681);
  EXPECT_EQ(ag_local.height, 40);

  // Chrome web input below toolbar: doc_rect starts at (0, 132), DOM element is in physical window space
  const sunbeam::text_input::rect_t chrome_doc {0, 132, 1812, 1978};
  const sunbeam::text_input::rect_t chrome_input {300, 600, 450, 45};
  const auto chrome_local = sunbeam::text_input::normalize_window_local_rect(chrome_input, ag_frame, chrome_doc, 1.5);
  EXPECT_EQ(chrome_local.x, 200);
  EXPECT_EQ(chrome_local.y, 400);
  EXPECT_EQ(chrome_local.width, 300);
  EXPECT_EQ(chrome_local.height, 30);

  // Chrome Aura URL bar outside DOCUMENT_WEB: already in logical coordinates
  const sunbeam::text_input::rect_t url_bar {180, 48, 800, 32};
  const auto url_local = sunbeam::text_input::normalize_window_local_rect(url_bar, ag_frame, {}, 1.5);
  EXPECT_EQ(url_local.x, 180);
  EXPECT_EQ(url_local.y, 48);
  EXPECT_EQ(url_local.width, 800);
  EXPECT_EQ(url_local.height, 32);

  // Native Qt window with non-zero frame origin
  const sunbeam::text_input::rect_t qt_frame {0, 119, 2560, 1440};
  const sunbeam::text_input::rect_t qt_input {100, 219, 400, 36};
  const auto qt_local = sunbeam::text_input::normalize_window_local_rect(qt_input, qt_frame, {}, 1.0);
  EXPECT_EQ(qt_local.x, 100);
  EXPECT_EQ(qt_local.y, 100);
  EXPECT_EQ(qt_local.width, 400);
  EXPECT_EQ(qt_local.height, 36);
}

TEST(SunbeamTextInputTests, EvaluatesLinuxProbeForIndirectSidebarClicksAndDirectComposerClicks) {
  // 1. Antigravity sidebar click with fresh AT-SPI2 refocusing the composer -> indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_has_y = true;
    in.atspi_y = 1326;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.window_local_y = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 81;
    in.kwin_pointer_y = 320;
    in.display_height = 1451;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
    EXPECT_FALSE(res.document_editor);
  }

  // 2. Antigravity direct click inside Message input -> indirect_focus=false, caret_y=1326
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_has_y = true;
    in.atspi_y = 1326;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.window_local_y = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1326;
    in.display_height = 1451;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
    EXPECT_FALSE(res.document_editor);
    EXPECT_TRUE(res.has_caret_y);
    EXPECT_EQ(res.caret_y, 1326);
    EXPECT_TRUE(res.has_display_override);
    EXPECT_EQ(res.display_top_override, 0);
    EXPECT_EQ(res.display_height_override, 1451);
  }

  // 3. Stale AT-SPI2 (>300ms), KWin says text input active, same PID, clicking non-focusable sidebar div -> indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = false;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 81;
    in.kwin_pointer_y = 320;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 4. Stale AT-SPI2 (>300ms), KWin says text input active, same PID, clicking inside already-focused composer -> indirect_focus=false
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = false;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1326;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
  }

  // 5. Fresh AT-SPI2 cross-PID mismatch -> indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 123456;
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1326;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 6. Fresh AT-SPI2 focus hop without pointer coordinates -> indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_focus_hop = true;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }
}

TEST(SunbeamTextInputTests, RejectsAdjacentSendButtonClicksNearAntigravityComposer) {
  // 1. Send button 14px below Antigravity composer with caret 42px away and fresh AT-SPI2 -> indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.local_caret_rect = {920, 1318, 2, 18};
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 945;
    in.kwin_pointer_y = 1360;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 2. Same Send button click with stale AT-SPI2 and KWin text input active -> indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = false;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.local_caret_rect = {920, 1318, 2, 18};
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 945;
    in.kwin_pointer_y = 1360;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 3. Adjacent button 12px to the right of the composer -> indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 971;
    in.kwin_pointer_y = 1326;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 4. Direct click right on the composer border (within 4px rounding pad) -> indirect_focus=false
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1348;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
  }

  // 5. Tiny hidden textarea (Monaco/VS Code) still allows 48px halo around element/caret -> indirect_focus=false
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = true;
    in.atspi_pid = 679835;
    in.local_elem_rect = {500, 500, 1, 20};
    in.local_caret_rect = {520, 504, 2, 16};
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 679835;
    in.kwin_pointer_x = 550;
    in.kwin_pointer_y = 510;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
  }
}

TEST(SunbeamTextInputTests, HandlesSleepingWindowWakeAndSilentFocusRegain) {
  // 1. Woken sleeping PID without AT-SPI2 focus event yet -> active=true, indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.kwin_text_input = true;
    in.atspi_valid = false;
    in.atspi_woke_sleeping_pid = true;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 2. Native Wayland app not on AT-SPI2 -> active=true, indirect_focus=false
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.kwin_text_input = true;
    in.atspi_valid = false;
    in.atspi_woke_sleeping_pid = false;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
  }

  // 3. Rapid switch (<300ms) from non-editable App Q to KWin-active App P with wake -> active=true, indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = true;
    in.atspi_editable = false;
    in.atspi_pid = 111;
    in.atspi_woke_sleeping_pid = true;
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 222;
    in.kwin_pointer_x = 120;
    in.kwin_pointer_y = 200;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 4a. Silent focus regain with per-PID cached rect, sidebar click -> active=true, indirect_focus=true
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = false;
    in.atspi_editable = true;
    in.atspi_pid = 222;
    in.atspi_has_y = true;
    in.atspi_y = 1326;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.window_local_y = true;
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 222;
    in.kwin_pointer_x = 81;
    in.kwin_pointer_y = 320;
    in.display_height = 1451;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 4b. Silent focus regain with per-PID cached rect, composer click -> active=true, indirect_focus=false, caret_y=1326
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = false;
    in.atspi_editable = true;
    in.atspi_pid = 222;
    in.atspi_has_y = true;
    in.atspi_y = 1326;
    in.local_elem_rect = {278, 1306, 681, 40};
    in.window_local_y = true;
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 222;
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1326;
    in.display_height = 1451;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
    EXPECT_TRUE(res.has_caret_y);
    EXPECT_EQ(res.caret_y, 1326);
  }
}

TEST(SunbeamTextInputTests, RejectsOffscreenWindowLocalRectsForPidCache) {
  // On-screen Antigravity composer inside 1208x1407 frame
  EXPECT_TRUE(sunbeam::text_input::is_rect_within_frame({349, 1306, 759, 41}, 1208, 1407));
  // Off-screen right collapsed side-question pane
  EXPECT_FALSE(sunbeam::text_input::is_rect_within_frame({1229, 1306, 259, 41}, 1208, 1407));
  // Off-screen left
  EXPECT_FALSE(sunbeam::text_input::is_rect_within_frame({-300, 1306, 259, 41}, 1208, 1407));
  // Off-screen below
  EXPECT_FALSE(sunbeam::text_input::is_rect_within_frame({349, 1407, 600, 41}, 1208, 1407));
  // Partially visible overlapping right edge
  EXPECT_TRUE(sunbeam::text_input::is_rect_within_frame({1150, 1306, 200, 41}, 1208, 1407));
  // Unknown frame bounds allow caching
  EXPECT_TRUE(sunbeam::text_input::is_rect_within_frame({1229, 1306, 259, 41}, 0, 0));
  // Invalid rect is rejected
  EXPECT_FALSE(sunbeam::text_input::is_rect_within_frame({}, 1208, 1407));
}

TEST(SunbeamTextInputTests, RejectsNoEditableFocusAndTightensAntigravityComposerPad) {
  // 1. Awake AT-SPI2 tree confirmed no focused editable node while KWin still reports text input active
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.kwin_text_input = true;
    in.atspi_valid = false;
    in.atspi_pid_no_editable_focus = true;

    const auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);
  }

  // 2. Tightened pad=2 rejects upper-edge Send button click 3px below composer while allowing border and center clicks
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = false;
    in.atspi_editable = true;
    in.atspi_pid = 1519208;
    in.local_elem_rect = {278, 1306, 601, 41};  // bottom = 1347
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 1519208;

    // Upper edge of Send/toolbar row at y=1350 (3px below composer bottom 1347)
    in.kwin_pointer_x = 863;
    in.kwin_pointer_y = 1350;
    auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);

    // Border click at y=1348 (within 2px pad)
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1348;
    res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);

    // Center click inside composer
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1326;
    res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
  }

  // 3. Live-queried Antigravity Message input rejects session-window and Send clicks, accepts direct composer click
  {
    sunbeam::text_input::linux_probe_input_t in;
    in.atspi_valid = true;
    in.atspi_fresh = false;
    in.atspi_editable = true;
    in.atspi_pid = 1519208;
    in.atspi_has_y = true;
    in.atspi_y = 1326;
    in.local_elem_rect = {278, 1306, 601, 41};
    in.window_local_y = true;
    in.kwin_text_input = true;
    in.has_kwin_pointer = true;
    in.kwin_pointer_pid = 1519208;
    in.display_height = 1451;

    // Session window click
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 600;
    auto res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);

    // Send button click
    in.kwin_pointer_x = 863;
    in.kwin_pointer_y = 1362;
    res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_TRUE(res.indirect_focus);

    // Direct composer click
    in.kwin_pointer_x = 500;
    in.kwin_pointer_y = 1326;
    res = sunbeam::text_input::evaluate_linux_probe(in);
    EXPECT_TRUE(res.active);
    EXPECT_FALSE(res.indirect_focus);
    EXPECT_TRUE(res.has_caret_y);
    EXPECT_EQ(res.caret_y, 1326);
  }
}

#if defined(__linux__) && defined(SUNBEAM_HAS_ATSPI)
TEST(SunbeamTextInputTests, UnavailableAtspiBusFallsBackWithoutAbort) {
  sunbeam::text_input::testing::reset();
  std::fflush(nullptr);

  const pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    setenv("AT_SPI_BUS_ADDRESS", "unix:path=/nonexistent/sunbeam-test-atspi-bus", 1);
    sunbeam::text_input::start();
    std::this_thread::sleep_for(150ms);
    sunbeam::text_input::stop();
    _exit(0);
  }

  int status = 0;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}
#endif
