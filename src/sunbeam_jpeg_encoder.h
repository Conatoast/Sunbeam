/**
 * @file src/sunbeam_jpeg_encoder.h
 * @brief Software YUYV422-to-JPEG encoder and JPEG header validation helpers.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace sunbeam::jpeg {
  /**
   * @brief Check that a buffer starts with a valid JPEG SOI marker (0xFF 0xD8).
   */
  bool is_valid_jpeg(const uint8_t *data, std::size_t size);

  /**
   * @brief Stateful FFmpeg-backed YUYV422 -> YUVJ420P -> MJPEG software encoder
   *        for V4L2 webcams that do not emit native MJPEG frames.
   */
  class yuyv_to_jpeg_encoder_t {
  public:
    yuyv_to_jpeg_encoder_t();
    ~yuyv_to_jpeg_encoder_t();

    yuyv_to_jpeg_encoder_t(const yuyv_to_jpeg_encoder_t &) = delete;
    yuyv_to_jpeg_encoder_t &operator=(const yuyv_to_jpeg_encoder_t &) = delete;

    bool init(int width, int height);
    bool encode(const uint8_t *yuyv, std::size_t size, std::vector<uint8_t> &out_jpeg);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;
  };
}  // namespace sunbeam::jpeg
