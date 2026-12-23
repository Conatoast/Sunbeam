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
