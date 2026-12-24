/**
 * @file tests/unit/test_sunbeam_perf.cpp
 * @brief Hot-path throughput & cache regression tests for Sunbeam's P0/P1/P2 optimizations.
 */

#include "../tests_common.h"

#include <chrono>
#include <cstdint>
#include <vector>

#include "src/sunbeam_dual_cursor.h"
#include "src/sunbeam_proc_tree.h"
#include "src/sunbeam_text_input.h"
#include "src/sunbeam_webcam.h"

TEST(SunbeamPerfTests, LockFreePointerHotPathSustainsHighRate) {
  constexpr int kIterations = 100000;
  sunbeam::dual_cursor::clear_session();

  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < kIterations; ++i) {
    sunbeam::text_input::notify_pointer_abs(i % 1920, i % 1080);
    sunbeam::dual_cursor::notify_stream_pointer_abs(i % 1920, i % 1080);
  }
  const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::steady_clock::now() - start
  ).count();

  // 200,000 lock-free pointer notifications should complete in well under 250 ms even on throttled/CI hosts.
  EXPECT_LT(elapsed_us, 250000) << "Lock-free pointer hot path took " << elapsed_us << " us";
}

TEST(SunbeamPerfTests, LazyProcTreeCacheAvoidsRedundantLookups) {
  int read_calls = 0;
  sunbeam::proc_tree::proc_cache_t cache(
    std::chrono::milliseconds(500),
    [&read_calls](const int pid) -> std::optional<sunbeam::proc_tree::proc_entry_t> {
      ++read_calls;
      if (pid == 4200) {
        return sunbeam::proc_tree::proc_entry_t {4200, 1000, "/opt/game/bin", "", "game", ""};
      }
      if (pid == 1000) {
        return sunbeam::proc_tree::proc_entry_t {1000, 1, "/usr/bin/steam", "", "steam", ""};
      }
      return std::nullopt;
    }
  );

  const auto now = std::chrono::steady_clock::now();
  for (int i = 0; i < 1000; ++i) {
    EXPECT_TRUE(cache.has_ancestor_matching(
      4200,
      [](const sunbeam::proc_tree::proc_entry_t &e) {
        return e.exe == "/usr/bin/steam";
      },
      now
    ));
  }
  // Only 2 PID reads (4200 and 1000) across 1,000 ancestor walks.
  EXPECT_EQ(read_calls, 2);
}

TEST(SunbeamPerfTests, PreformattedMultipartBufferIsValidAndReusable) {
  std::vector<uint8_t> jpeg(32 * 1024, 0xAB);
  jpeg[0] = 0xFF;
  jpeg[1] = 0xD8;
  jpeg[jpeg.size() - 2] = 0xFF;
  jpeg[jpeg.size() - 1] = 0xD9;

  auto shared_part = sunbeam::webcam::format_mjpeg_part_buffer(jpeg.data(), jpeg.size());
  ASSERT_NE(shared_part, nullptr);
  EXPECT_GT(shared_part->size(), jpeg.size());
  // Verify multiple mailboxes receive the exact same underlying buffer pointer (zero extra copies).
  sunbeam::webcam::latest_frame_mailbox_t mb1;
  sunbeam::webcam::latest_frame_mailbox_t mb2;
  mb1.push(shared_part);
  mb2.push(shared_part);
  auto out1 = mb1.take_next_or_idle();
  auto out2 = mb2.take_next_or_idle();
  EXPECT_EQ(out1.get(), shared_part.get());
  EXPECT_EQ(out2.get(), shared_part.get());
}
