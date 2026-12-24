/**
 * @file tests/unit/test_sunbeam_talkback.cpp
 * @brief Test pure helpers and bounded PCM queue in src/sunbeam_talkback.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/sunbeam_talkback.h>

TEST(SunbeamTalkbackTests, ClampsFormatAndValidatesChunks) {
  EXPECT_EQ(sunbeam::talkback::clamp_sample_rate(1000), sunbeam::talkback::MIN_SAMPLE_RATE);
  EXPECT_EQ(sunbeam::talkback::clamp_sample_rate(96000), sunbeam::talkback::MAX_SAMPLE_RATE);
  EXPECT_EQ(sunbeam::talkback::clamp_sample_rate(24000), 24000);
  EXPECT_EQ(sunbeam::talkback::clamp_channels(0), 1);
  EXPECT_EQ(sunbeam::talkback::clamp_channels(8), 2);

  std::string err;
  int status = 200;
  EXPECT_FALSE(sunbeam::talkback::validate_pcm_chunk(0, 1, err, status));
  EXPECT_EQ(status, 400);
  EXPECT_FALSE(sunbeam::talkback::validate_pcm_chunk(3, 1, err, status));
  EXPECT_EQ(status, 400);
  EXPECT_FALSE(sunbeam::talkback::validate_pcm_chunk(sunbeam::talkback::MAX_CHUNK_BYTES + 2, 1, err, status));
  EXPECT_EQ(status, 400);
  EXPECT_TRUE(sunbeam::talkback::validate_pcm_chunk(2880, 1, err, status));
}

TEST(SunbeamTalkbackTests, ChoosesPhysicalSinkAndSkipsSunshineVirtualSinks) {
  const std::vector<std::string> sinks = {
    "sink-sunshine-stereo",
    "alsa_output.pci-0000_01_00.1.hdmi-stereo",
    "alsa_output.pci-0000_00_1f.3.analog-stereo",
  };

  EXPECT_TRUE(sunbeam::talkback::is_sunshine_virtual_sink("sink-sunshine-stereo"));
  EXPECT_FALSE(sunbeam::talkback::is_sunshine_virtual_sink("alsa_output.pci-0000_00_1f.3.analog-stereo"));

  // Keeps explicit physical default sink.
  EXPECT_EQ(
    sunbeam::talkback::choose_playback_sink("alsa_output.pci-0000_01_00.1.hdmi-stereo", sinks),
    "alsa_output.pci-0000_01_00.1.hdmi-stereo"
  );

  // Skips Sunshine virtual sink and prefers analog speakers over HDMI.
  EXPECT_EQ(
    sunbeam::talkback::choose_playback_sink("sink-sunshine-stereo", sinks),
    "alsa_output.pci-0000_00_1f.3.analog-stereo"
  );

  // Empty default falls back cleanly to analog.
  EXPECT_EQ(
    sunbeam::talkback::choose_playback_sink("", sinks),
    "alsa_output.pci-0000_00_1f.3.analog-stereo"
  );

  // Only virtual sinks available -> returns empty string (PulseAudio default).
  EXPECT_EQ(
    sunbeam::talkback::choose_playback_sink("sink-sunshine-stereo", {"sink-sunshine-stereo"}),
    ""
  );
}

TEST(SunbeamTalkbackTests, PcmQueueDropsOldestChunksWhenBounded) {
  sunbeam::talkback::pcm_queue_t q(1024);
  q.push(std::vector<uint8_t>(600, 1));
  q.push(std::vector<uint8_t>(600, 2));
  EXPECT_EQ(q.dropped_chunks(), 1u);
  EXPECT_EQ(q.queued_bytes(), 600u);

  std::vector<uint8_t> out;
  ASSERT_TRUE(q.pop_wait(std::chrono::milliseconds(50), out));
  EXPECT_EQ(out.size(), 600u);
  EXPECT_EQ(out[0], 2u);
  EXPECT_FALSE(q.pop_wait(std::chrono::milliseconds(10), out));

  q.push(std::vector<uint8_t>(200, 3));
  q.signal_stop();
  EXPECT_FALSE(q.pop_wait(std::chrono::milliseconds(10), out));
  EXPECT_EQ(q.queued_bytes(), 0u);
}

TEST(SunbeamTalkbackTests, StatusJsonHasExpectedSchema) {
  const auto doc = nlohmann::json::parse(sunbeam::talkback::status_json());
  EXPECT_TRUE(doc.contains("supported"));
  EXPECT_TRUE(doc.contains("active"));
  EXPECT_TRUE(doc.contains("sink"));
}

TEST(SunbeamTalkbackTests, DoesNotKillStartingWorkerBeforePulseOpens) {
  using sunbeam::talkback::should_restart_worker;
  using sunbeam::talkback::worker_state_t;

  // Idle or exited worker must start/reap
  EXPECT_TRUE(should_restart_worker(worker_state_t::idle, false));
  EXPECT_TRUE(should_restart_worker(worker_state_t::exited, false));

  // Starting or running worker with matching format must NOT be killed & respawned
  EXPECT_FALSE(should_restart_worker(worker_state_t::starting, false));
  EXPECT_FALSE(should_restart_worker(worker_state_t::running, false));

  // Format change always triggers a clean restart
  EXPECT_TRUE(should_restart_worker(worker_state_t::starting, true));
  EXPECT_TRUE(should_restart_worker(worker_state_t::running, true));
}
