/**
 * @file tests/unit/test_sunbeam_webcam.cpp
 * @brief Test pure logic and mailbox semantics of src/sunbeam_webcam.* without opening real cameras.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/sunbeam_webcam.h>

TEST(SunbeamWebcamTests, ClampsConfigAndParsesStreamParams) {
  sunbeam::webcam::config_t raw;
  raw.enabled = true;
  raw.default_device = "/dev/video0";
  raw.max_height = 4000;
  raw.fps = 120;

  const auto clamped = sunbeam::webcam::clamp_config(raw);
  EXPECT_EQ(clamped.max_height, sunbeam::webcam::MAX_MAX_HEIGHT);
  EXPECT_EQ(clamped.fps, sunbeam::webcam::MAX_FPS);
  EXPECT_EQ(sunbeam::webcam::clamp_max_height(10), sunbeam::webcam::MIN_MAX_HEIGHT);
  EXPECT_EQ(sunbeam::webcam::clamp_fps(1), sunbeam::webcam::MIN_FPS);

  sunbeam::webcam::config_t host;
  host.default_device = "/dev/video0";
  host.max_height = 720;
  host.fps = 24;

  const auto p1 = sunbeam::webcam::parse_stream_params("", "1080", "30", host);
  EXPECT_EQ(p1.device_id, "/dev/video0");
  EXPECT_EQ(p1.max_height, 720);  // capped by host
  EXPECT_EQ(p1.fps, 24);          // capped by host

  const auto p2 = sunbeam::webcam::parse_stream_params("/dev/video2", "480", "15", host);
  EXPECT_EQ(p2.device_id, "/dev/video2");
  EXPECT_EQ(p2.max_height, 480);
  EXPECT_EQ(p2.fps, 15);

  const auto p3 = sunbeam::webcam::parse_stream_params("", "bad", "nope", host);
  EXPECT_EQ(p3.max_height, 720);
  EXPECT_EQ(p3.fps, 24);
}

TEST(SunbeamWebcamTests, ChoosesBestResolutionUnderCap) {
  const std::vector<sunbeam::webcam::resolution_t> sizes = {
    {320, 240},
    {640, 480},
    {1280, 720},
    {1920, 1080},
  };

  auto r720 = sunbeam::webcam::choose_best_resolution(sizes, 720);
  EXPECT_EQ(r720.width, 1280);
  EXPECT_EQ(r720.height, 720);

  auto r480 = sunbeam::webcam::choose_best_resolution(sizes, 480);
  EXPECT_EQ(r480.width, 640);
  EXPECT_EQ(r480.height, 480);

  auto r240 = sunbeam::webcam::choose_best_resolution({{1280, 720}, {640, 480}}, 240);
  EXPECT_EQ(r240.width, 640);
  EXPECT_EQ(r240.height, 480);
}

TEST(SunbeamWebcamTests, ValidatesJpegAndFormatsMultipartPart) {
  const std::vector<uint8_t> good_jpeg = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10};
  const std::vector<uint8_t> bad_jpeg = {0x00, 0x01, 0x02, 0x03};
  EXPECT_TRUE(sunbeam::webcam::is_valid_jpeg(good_jpeg.data(), good_jpeg.size()));
  EXPECT_FALSE(sunbeam::webcam::is_valid_jpeg(bad_jpeg.data(), bad_jpeg.size()));
  EXPECT_FALSE(sunbeam::webcam::is_valid_jpeg(nullptr, 10));

  const std::string part = sunbeam::webcam::format_mjpeg_part(good_jpeg.data(), good_jpeg.size());
  EXPECT_NE(part.find("--sunbeamframe\r\n"), std::string::npos);
  EXPECT_NE(part.find("Content-Type: image/jpeg\r\n"), std::string::npos);
  EXPECT_NE(part.find("Content-Length: 6\r\n\r\n"), std::string::npos);
  EXPECT_EQ(part.substr(part.size() - 2), "\r\n");
}

TEST(SunbeamWebcamTests, MailboxDropsStaleFramesWhileSending) {
  sunbeam::webcam::latest_frame_mailbox_t mb;
  auto f1 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {0xFF, 0xD8, 1, 1});
  auto f2 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {0xFF, 0xD8, 2, 2});
  auto f3 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {0xFF, 0xD8, 3, 3});

  EXPECT_TRUE(mb.push(f1));
  EXPECT_TRUE(mb.is_sending());

  auto got1 = mb.take_next_or_idle();
  ASSERT_NE(got1, nullptr);
  EXPECT_EQ((*got1)[2], 1);
  EXPECT_TRUE(mb.is_sending());

  // While f1 is in flight, f2 arrives and then f3 overwrites f2 (depth-1 drop).
  EXPECT_FALSE(mb.push(f2));
  EXPECT_FALSE(mb.push(f3));
  EXPECT_EQ(mb.dropped_count(), 1u);

  auto got3 = mb.take_next_or_idle();
  ASSERT_NE(got3, nullptr);
  EXPECT_EQ((*got3)[2], 3);

  // Nothing queued now -> returns null and transitions to idle.
  EXPECT_EQ(mb.take_next_or_idle(), nullptr);
  EXPECT_FALSE(mb.is_sending());

  mb.close();
  EXPECT_TRUE(mb.is_closed());
  EXPECT_FALSE(mb.push(f1));
}

TEST(SunbeamWebcamTests, SerializesDevicesJsonAndHttpStatus) {
  sunbeam::webcam::config_t cfg;
  cfg.enabled = true;
  cfg.default_device = "/dev/video0";
  cfg.max_height = 720;
  cfg.fps = 24;

  const std::vector<sunbeam::webcam::device_info_t> devices = {
    {.id = "/dev/video0", .name = "Webcam C270", .native_mjpeg = true, .max_width = 1280, .max_height = 720},
  };
  const auto doc = nlohmann::json::parse(sunbeam::webcam::devices_to_json(true, cfg, 1, devices));
  EXPECT_TRUE(doc.at("supported").get<bool>());
  EXPECT_TRUE(doc.at("enabled").get<bool>());
  EXPECT_EQ(doc.at("activeViewers").get<int>(), 1);
  ASSERT_EQ(doc.at("devices").size(), 1u);
  EXPECT_EQ(doc.at("devices")[0].at("id").get<std::string>(), "/dev/video0");
  EXPECT_TRUE(doc.at("devices")[0].at("nativeMjpeg").get<bool>());

  EXPECT_EQ(sunbeam::webcam::http_status_for(sunbeam::webcam::open_status_t::busy), 409);
  EXPECT_EQ(sunbeam::webcam::http_status_for(sunbeam::webcam::open_status_t::disabled), 403);
  EXPECT_EQ(sunbeam::webcam::http_status_for(sunbeam::webcam::open_status_t::not_found), 404);
}

TEST(SunbeamWebcamTests, SenderFlushesFramesAfterHeaderCompletesBeforeFirstFrame) {
  struct mock_resp_t {
    bool close_connection_after_response = false;
    std::string pending_buf;
    std::vector<std::string> sent_chunks;
    std::vector<std::function<void(const std::error_code &)>> callbacks;

    void write(const char *data, std::streamsize n) {
      pending_buf.append(data, static_cast<std::size_t>(n));
    }

    void send(std::function<void(const std::error_code &)> cb) {
      sent_chunks.push_back(std::move(pending_buf));
      pending_buf.clear();
      callbacks.push_back(std::move(cb));
    }

    void complete_next(const std::error_code &ec = {}) {
      ASSERT_FALSE(callbacks.empty());
      auto cb = std::move(callbacks.front());
      callbacks.erase(callbacks.begin());
      cb(ec);
    }
  };

  auto resp = std::make_shared<mock_resp_t>();
  std::weak_ptr<mock_resp_t> weak_resp = resp;
  int unsub_count = 0;

  auto sender = std::make_shared<sunbeam::webcam::mjpeg_stream_sender_t<std::shared_ptr<mock_resp_t>>>(
    resp,
    [&](const std::shared_ptr<sunbeam::webcam::stream_subscription_t> &) {
      ++unsub_count;
    }
  );
  sender->reserve_for_headers();
  auto sub = std::make_shared<sunbeam::webcam::stream_subscription_t>();
  sub->id = 42;
  sender->set_subscription(sub);
  sender->start_headers();

  // Header flushes BEFORE any frame arrives from the camera.
  ASSERT_EQ(resp->sent_chunks.size(), 1u);
  EXPECT_NE(resp->sent_chunks[0].find("200 OK"), std::string::npos);
  resp->complete_next();

  // Now frame 1 arrives — sender MUST still have a valid completion path and flush immediately.
  auto f1 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {0xFF, 0xD8, 1, 0xFF, 0xD9});
  auto f2 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {0xFF, 0xD8, 2, 0xFF, 0xD9});
  auto f3 = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t> {0xFF, 0xD8, 3, 0xFF, 0xD9});
  sender->on_frame(f1);
  ASSERT_EQ(resp->sent_chunks.size(), 2u);
  EXPECT_NE(resp->sent_chunks[1].find("Content-Length: 5\r\n\r\n"), std::string::npos);
  EXPECT_EQ(static_cast<uint8_t>(resp->sent_chunks[1][resp->sent_chunks[1].size() - 5]), 1u);

  // While frame 1 send is in flight, frames 2 & 3 arrive: frame 2 is dropped, frame 3 queues.
  sender->on_frame(f2);
  sender->on_frame(f3);
  EXPECT_EQ(resp->sent_chunks.size(), 2u);
  EXPECT_EQ(sender->dropped_count(), 1u);

  // Completing frame 1 flushes frame 3.
  resp->complete_next();
  ASSERT_EQ(resp->sent_chunks.size(), 3u);
  EXPECT_EQ(static_cast<uint8_t>(resp->sent_chunks[2][resp->sent_chunks[2].size() - 5]), 3u);

  // Simulated disconnect error unsubscribes and releases RespPtr with no reference cycle.
  resp->complete_next(std::make_error_code(std::errc::broken_pipe));
  EXPECT_TRUE(sender->is_closed());
  EXPECT_EQ(unsub_count, 1);

  sender.reset();
  resp.reset();
  EXPECT_TRUE(weak_resp.expired());
}

TEST(SunbeamWebcamTests, StallWatchdogDistinguishesFirstFrameAndMidStream) {
  EXPECT_FALSE(sunbeam::webcam::should_recover_from_stall(2499, false));
  EXPECT_TRUE(sunbeam::webcam::should_recover_from_stall(2500, false));
  EXPECT_FALSE(sunbeam::webcam::should_recover_from_stall(2999, true));
  EXPECT_TRUE(sunbeam::webcam::should_recover_from_stall(3000, true));
}

TEST(SunbeamWebcamTests, CloseAndUnsubReleasesSenderBeforeAnyFrameArrives) {
  struct mock_resp_t {
    bool close_connection_after_response = false;
    void write(const char *, std::streamsize) {}
    void send(std::function<void(const std::error_code &)>) {}
  };
  auto resp = std::make_shared<mock_resp_t>();
  int unsub_count = 0;
  auto sender = std::make_shared<sunbeam::webcam::mjpeg_stream_sender_t<std::shared_ptr<mock_resp_t>>>(
    resp,
    [&](const std::shared_ptr<sunbeam::webcam::stream_subscription_t> &) {
      ++unsub_count;
    }
  );
  sender->reserve_for_headers();
  auto sub = std::make_shared<sunbeam::webcam::stream_subscription_t>();
  sub->id = 77;
  sender->set_subscription(sub);
  sender->start_headers();

  // Capture exited unexpectedly before any frame arrived -> close_and_unsub fires cleanly once.
  sender->close_and_unsub();
  sender->close_and_unsub();
  EXPECT_TRUE(sender->is_closed());
  EXPECT_EQ(unsub_count, 1);
}

TEST(SunbeamWebcamTests, PreformattedMultipartBufferFansOutZeroCopyToAllSubscribers) {
  sunbeam::webcam::testing::reset();

  const std::vector<uint8_t> jpeg = {0xFF, 0xD8, 0xFF, 0xE0, 0x11, 0x22, 0xFF, 0xD9};
  const std::string expected_str = sunbeam::webcam::format_mjpeg_part(jpeg.data(), jpeg.size());
  const auto buf = sunbeam::webcam::format_mjpeg_part_buffer(jpeg.data(), jpeg.size());
  ASSERT_NE(buf, nullptr);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buf->data()), buf->size()), expected_str);

  std::shared_ptr<const std::vector<uint8_t>> part1;
  std::shared_ptr<const std::vector<uint8_t>> part2;
  std::shared_ptr<const std::vector<uint8_t>> part3;
  std::shared_ptr<const std::vector<uint8_t>> raw_frame;

  sunbeam::webcam::testing::add_test_subscriber(true, [&](std::shared_ptr<const std::vector<uint8_t>> p) {
    part1 = std::move(p);
  });
  sunbeam::webcam::testing::add_test_subscriber(true, [&](std::shared_ptr<const std::vector<uint8_t>> p) {
    part2 = std::move(p);
  });
  sunbeam::webcam::testing::add_test_subscriber(true, [&](std::shared_ptr<const std::vector<uint8_t>> p) {
    part3 = std::move(p);
  });
  sunbeam::webcam::testing::add_test_subscriber(false, [&](std::shared_ptr<const std::vector<uint8_t>> f) {
    raw_frame = std::move(f);
  });

  sunbeam::webcam::testing::publish_test_frame(jpeg);

  ASSERT_NE(part1, nullptr);
  ASSERT_NE(part2, nullptr);
  ASSERT_NE(part3, nullptr);
  ASSERT_NE(raw_frame, nullptr);

  // All multipart subscribers share the EXACT same pre-formatted buffer instance.
  EXPECT_EQ(part1.get(), part2.get());
  EXPECT_EQ(part2.get(), part3.get());
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(part1->data()), part1->size()), expected_str);

  // Raw subscribers (e.g. capture_snapshot) still receive raw JPEG bytes.
  EXPECT_EQ(*raw_frame, jpeg);

  // Verify preformatted mjpeg_stream_sender_t writes the pre-formatted part without double-wrapping.
  struct mock_resp_t {
    bool close_connection_after_response = false;
    std::string pending;
    std::vector<std::string> chunks;
    std::vector<std::function<void(const std::error_code &)>> cbs;
    void write(const char *d, std::streamsize n) {
      pending.append(d, static_cast<std::size_t>(n));
    }
    void send(std::function<void(const std::error_code &)> cb) {
      chunks.push_back(std::move(pending));
      pending.clear();
      cbs.push_back(std::move(cb));
    }
  };
  auto resp = std::make_shared<mock_resp_t>();
  auto sender = std::make_shared<sunbeam::webcam::mjpeg_stream_sender_t<std::shared_ptr<mock_resp_t>>>(
    resp,
    [](const std::shared_ptr<sunbeam::webcam::stream_subscription_t> &) {},
    /*preformatted=*/true
  );
  sender->reserve_for_headers();
  sender->start_headers();
  ASSERT_EQ(resp->cbs.size(), 1u);
  resp->cbs.front()({});
  resp->cbs.erase(resp->cbs.begin());

  sender->on_frame(part1);
  ASSERT_EQ(resp->chunks.size(), 2u);
  EXPECT_EQ(resp->chunks[1], expected_str);

  sunbeam::webcam::testing::reset();
}
