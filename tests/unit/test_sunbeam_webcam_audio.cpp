/**
 * @file tests/unit/test_sunbeam_webcam_audio.cpp
 * @brief Test pure helpers, bounded FIFO mailbox, and async sender in src/sunbeam_webcam_audio.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/sunbeam_webcam_audio.h>

namespace {
  struct fake_response_t {
    bool close_connection_after_response = false;
    std::string written;
    std::vector<std::function<void(const std::error_code &)>> pending_callbacks;

    void write(const char *data, std::streamsize size) {
      written.append(data, static_cast<std::size_t>(size));
    }

    void send(std::function<void(const std::error_code &)> cb) {
      pending_callbacks.push_back(std::move(cb));
    }

    void finish_next(const std::error_code &ec = {}) {
      ASSERT_FALSE(pending_callbacks.empty());
      auto cb = std::move(pending_callbacks.front());
      pending_callbacks.erase(pending_callbacks.begin());
      cb(ec);
    }
  };
}  // namespace

TEST(SunbeamWebcamAudioTests, ClampsRateAndComputesChunkBytes) {
  EXPECT_EQ(sunbeam::webcam_audio::clamp_sample_rate(8000), sunbeam::webcam_audio::MIN_SAMPLE_RATE);
  EXPECT_EQ(sunbeam::webcam_audio::clamp_sample_rate(96000), sunbeam::webcam_audio::MAX_SAMPLE_RATE);
  EXPECT_EQ(sunbeam::webcam_audio::clamp_sample_rate(24000), 24000);
  EXPECT_EQ(sunbeam::webcam_audio::chunk_bytes_for(24000), 960u);
  EXPECT_EQ(sunbeam::webcam_audio::chunk_bytes_for(16000), 640u);

  const auto p1 = sunbeam::webcam_audio::parse_stream_params("mic-1", "48000");
  EXPECT_EQ(p1.source_id, "mic-1");
  EXPECT_EQ(p1.sample_rate, 48000);

  const auto p2 = sunbeam::webcam_audio::parse_stream_params("", "invalid");
  EXPECT_EQ(p2.sample_rate, sunbeam::webcam_audio::DEFAULT_SAMPLE_RATE);
}

TEST(SunbeamWebcamAudioTests, ChoosesUsbWebcamSourceAndSkipsMonitors) {
  const std::vector<sunbeam::webcam_audio::audio_source_info_t> sources = {
    {"alsa_output.pci-0000_00_1f.3.analog-stereo.monitor", "Monitor of Built-in Audio", false},
    {"alsa_input.pci-0000_00_1f.3.analog-stereo", "Built-in Audio Analog Stereo", false},
    {"alsa_input.usb-046d_0825_2D55CA80-02.mono-fallback", "Webcam C270 Mono", true},
  };

  EXPECT_TRUE(sunbeam::webcam_audio::is_monitor_source("sink-sunshine-stereo.monitor"));
  EXPECT_FALSE(sunbeam::webcam_audio::is_monitor_source("alsa_input.usb-046d_0825_2D55CA80-02.mono-fallback"));
  EXPECT_TRUE(sunbeam::webcam_audio::is_usb_audio_source(
    "alsa_input.usb-046d_0825_2D55CA80-02.mono-fallback", "Webcam C270 Mono"
  ));

  // Prefers USB webcam mic even if analog mic is the default source.
  EXPECT_EQ(
    sunbeam::webcam_audio::choose_audio_source("", "alsa_input.pci-0000_00_1f.3.analog-stereo", sources),
    "alsa_input.usb-046d_0825_2D55CA80-02.mono-fallback"
  );

  // Honors explicit requested non-monitor source.
  EXPECT_EQ(
    sunbeam::webcam_audio::choose_audio_source("alsa_input.pci-0000_00_1f.3.analog-stereo", "", sources),
    "alsa_input.pci-0000_00_1f.3.analog-stereo"
  );

  // Refuses explicit monitor source and falls back to USB webcam mic.
  EXPECT_EQ(
    sunbeam::webcam_audio::choose_audio_source(
      "alsa_output.pci-0000_00_1f.3.analog-stereo.monitor", "", sources
    ),
    "alsa_input.usb-046d_0825_2D55CA80-02.mono-fallback"
  );

  // Only monitor sources -> returns empty.
  EXPECT_EQ(
    sunbeam::webcam_audio::choose_audio_source("", "sink-sunshine-stereo.monitor", {sources[0]}),
    ""
  );
}

TEST(SunbeamWebcamAudioTests, SourcesJsonHasExpectedSchema) {
  const std::vector<sunbeam::webcam_audio::audio_source_info_t> sources = {
    {"alsa_input.usb-test", "USB Webcam Mic", true},
  };
  const auto doc = nlohmann::json::parse(
    sunbeam::webcam_audio::audio_sources_to_json(true, true, 1, "alsa_input.usb-test", sources)
  );
  EXPECT_TRUE(doc["supported"].get<bool>());
  EXPECT_TRUE(doc["enabled"].get<bool>());
  EXPECT_EQ(doc["activeListeners"].get<int>(), 1);
  EXPECT_EQ(doc["defaultSource"].get<std::string>(), "alsa_input.usb-test");
  ASSERT_EQ(doc["sources"].size(), 1u);
  EXPECT_EQ(doc["sources"][0]["id"].get<std::string>(), "alsa_input.usb-test");
  EXPECT_TRUE(doc["sources"][0]["usb"].get<bool>());
}

TEST(SunbeamWebcamAudioTests, BoundedFifoDropsOldestAndGoesIdle) {
  sunbeam::webcam_audio::pcm_stream_mailbox_t mb(2);
  auto c1 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {1, 2});
  auto c2 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {3, 4});
  auto c3 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {5, 6});
  auto c4 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {7, 8});

  EXPECT_TRUE(mb.push(c1));
  EXPECT_TRUE(mb.is_sending());
  auto got1 = mb.take_next_or_idle();
  ASSERT_NE(got1, nullptr);
  EXPECT_EQ((*got1)[0], 1);

  EXPECT_FALSE(mb.push(c2));
  EXPECT_FALSE(mb.push(c3));
  EXPECT_FALSE(mb.push(c4));  // drops c2
  EXPECT_EQ(mb.dropped_count(), 1u);

  auto got3 = mb.take_next_or_idle();
  ASSERT_NE(got3, nullptr);
  EXPECT_EQ((*got3)[0], 5);
  auto got4 = mb.take_next_or_idle();
  ASSERT_NE(got4, nullptr);
  EXPECT_EQ((*got4)[0], 7);
  EXPECT_EQ(mb.take_next_or_idle(), nullptr);
  EXPECT_FALSE(mb.is_sending());
}

TEST(SunbeamWebcamAudioTests, SenderFlushesChunksAfterHeaderCompletesBeforeFirstChunk) {
  auto resp = std::make_shared<fake_response_t>();
  bool unsubscribed = false;
  auto sender = std::make_shared<sunbeam::webcam_audio::pcm_stream_sender_t<std::shared_ptr<fake_response_t>, std::error_code>>(
    resp,
    [&](const std::shared_ptr<sunbeam::webcam_audio::audio_subscription_t> &) {
      unsubscribed = true;
    }
  );
  sender->reserve_for_headers();
  auto sub = std::make_shared<sunbeam::webcam_audio::audio_subscription_t>();
  sub->id = 42;
  sub->source_id = "usb-mic";
  sub->sample_rate = 24000;
  sender->set_subscription(sub);
  sender->start_headers(24000, "usb-mic");

  EXPECT_NE(resp->written.find("X-Sunbeam-Audio-Rate: 24000\r\n"), std::string::npos);
  // Header finishes sending BEFORE the first audio chunk arrives.
  resp->finish_next();
  EXPECT_TRUE(resp->pending_callbacks.empty());

  auto chunk = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {'P', 'C', 'M', '1'});
  sender->on_chunk(chunk);
  ASSERT_EQ(resp->pending_callbacks.size(), 1u);
  EXPECT_NE(resp->written.find("PCM1"), std::string::npos);

  resp->finish_next(std::make_error_code(std::errc::broken_pipe));
  EXPECT_TRUE(unsubscribed);
  EXPECT_TRUE(sender->is_closed());
}
