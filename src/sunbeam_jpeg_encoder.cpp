/**
 * @file src/sunbeam_jpeg_encoder.cpp
 * @brief Software YUYV422-to-JPEG encoder and JPEG header validation helpers.
 */

// local includes
#include "sunbeam_jpeg_encoder.h"

#ifdef __linux__
extern "C" {
  #include <libavcodec/avcodec.h>
  #include <libavutil/imgutils.h>
  #include <libavutil/opt.h>
  #include <libswscale/swscale.h>
}
#endif

namespace sunbeam::jpeg {
  bool is_valid_jpeg(const uint8_t *data, std::size_t size) {
    return data != nullptr && size >= 4 && data[0] == 0xFF && data[1] == 0xD8;
  }

  struct yuyv_to_jpeg_encoder_t::impl_t {
#ifdef __linux__
    AVCodecContext *ctx = nullptr;
    AVFrame *frame = nullptr;
    AVPacket *pkt = nullptr;
    SwsContext *sws = nullptr;
    int width = 0;
    int height = 0;
    int64_t pts = 0;

    void cleanup() {
      if (sws) {
        sws_freeContext(sws);
        sws = nullptr;
      }
      if (pkt) {
        av_packet_free(&pkt);
      }
      if (frame) {
        av_frame_free(&frame);
      }
      if (ctx) {
        avcodec_free_context(&ctx);
      }
      width = 0;
      height = 0;
      pts = 0;
    }

    ~impl_t() {
      cleanup();
    }
#endif
  };

  yuyv_to_jpeg_encoder_t::yuyv_to_jpeg_encoder_t():
      impl_(std::make_unique<impl_t>()) {}

  yuyv_to_jpeg_encoder_t::~yuyv_to_jpeg_encoder_t() = default;

  bool yuyv_to_jpeg_encoder_t::init(int width, int height) {
#ifdef __linux__
    impl_->cleanup();
    if (width <= 0 || height <= 0) {
      return false;
    }
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!codec) {
      return false;
    }
    impl_->ctx = avcodec_alloc_context3(codec);
    if (!impl_->ctx) {
      return false;
    }
    impl_->ctx->pix_fmt = AV_PIX_FMT_YUVJ420P;
    impl_->ctx->width = width;
    impl_->ctx->height = height;
    impl_->ctx->time_base = AVRational {1, 30};
    impl_->ctx->flags |= AV_CODEC_FLAG_QSCALE;
    impl_->ctx->global_quality = FF_QP2LAMBDA * 5;
    if (avcodec_open2(impl_->ctx, codec, nullptr) < 0) {
      impl_->cleanup();
      return false;
    }
    impl_->frame = av_frame_alloc();
    impl_->pkt = av_packet_alloc();
    if (!impl_->frame || !impl_->pkt) {
      impl_->cleanup();
      return false;
    }
    impl_->frame->format = impl_->ctx->pix_fmt;
    impl_->frame->width = width;
    impl_->frame->height = height;
    if (av_frame_get_buffer(impl_->frame, 32) < 0) {
      impl_->cleanup();
      return false;
    }
    impl_->sws = sws_getContext(
      width,
      height,
      AV_PIX_FMT_YUYV422,
      width,
      height,
      AV_PIX_FMT_YUVJ420P,
      SWS_BILINEAR,
      nullptr,
      nullptr,
      nullptr
    );
    if (!impl_->sws) {
      impl_->cleanup();
      return false;
    }
    impl_->width = width;
    impl_->height = height;
    return true;
#else
    (void) width;
    (void) height;
    return false;
#endif
  }

  bool yuyv_to_jpeg_encoder_t::encode(const uint8_t *yuyv, std::size_t size, std::vector<uint8_t> &out_jpeg) {
#ifdef __linux__
    if (!impl_->ctx || !impl_->sws || !impl_->frame || !impl_->pkt) {
      return false;
    }
    const std::size_t min_size = static_cast<std::size_t>(impl_->width) * static_cast<std::size_t>(impl_->height) * 2;
    if (size < min_size) {
      return false;
    }
    const uint8_t *src_data[4] = {yuyv, nullptr, nullptr, nullptr};
    int src_linesize[4] = {impl_->width * 2, 0, 0, 0};
    if (av_frame_make_writable(impl_->frame) < 0) {
      return false;
    }
    sws_scale(impl_->sws, src_data, src_linesize, 0, impl_->height, impl_->frame->data, impl_->frame->linesize);
    impl_->frame->pts = impl_->pts++;
    if (avcodec_send_frame(impl_->ctx, impl_->frame) < 0) {
      return false;
    }
    if (avcodec_receive_packet(impl_->ctx, impl_->pkt) < 0) {
      return false;
    }
    out_jpeg.assign(impl_->pkt->data, impl_->pkt->data + impl_->pkt->size);
    av_packet_unref(impl_->pkt);
    return is_valid_jpeg(out_jpeg.data(), out_jpeg.size());
#else
    (void) yuyv;
    (void) size;
    (void) out_jpeg;
    return false;
#endif
  }
}  // namespace sunbeam::jpeg
