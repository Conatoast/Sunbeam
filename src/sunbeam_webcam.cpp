/**
 * @file src/sunbeam_webcam.cpp
 * @brief Lazy, refcounted Linux V4L2 webcam capture and non-blocking MJPEG streaming API.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#ifdef __linux__
  #include <fcntl.h>
  #include <linux/videodev2.h>
  #include <poll.h>
  #include <sys/ioctl.h>
  #include <sys/mman.h>
  #include <unistd.h>
#endif

// lib includes
#include <nlohmann/json.hpp>

#ifdef __linux__
extern "C" {
  #include <libavcodec/avcodec.h>
  #include <libavutil/imgutils.h>
  #include <libavutil/opt.h>
  #include <libswscale/swscale.h>
}
#endif

// local includes
#include "logging.h"
#include "sunbeam_webcam.h"

namespace fs = std::filesystem;

namespace sunbeam::webcam {
  namespace {
    struct subscriber_entry_t {
      std::shared_ptr<stream_subscription_t> handle;
      std::function<void(std::shared_ptr<const std::vector<uint8_t>>)> on_frame;
      std::function<void()> on_closed;
    };

#ifdef __linux__
    int xioctl(int fd, unsigned long request, void *arg) {
      int r;
      do {
        r = ioctl(fd, request, arg);
      } while (r == -1 && errno == EINTR);
      return r;
    }

    int parse_video_index(const std::string &path) {
      const std::string prefix = "/dev/video";
      if (path.rfind(prefix, 0) != 0) {
        return 9999;
      }
      int idx = 9999;
      const char *start = path.c_str() + prefix.size();
      const auto res = std::from_chars(start, path.c_str() + path.size(), idx);
      return (res.ec == std::errc()) ? idx : 9999;
    }

    struct v4l2_caps_info_t {
      bool capture = false;
      std::string name;
      bool has_mjpeg = false;
      bool has_yuyv = false;
      std::vector<resolution_t> mjpeg_sizes;
      std::vector<resolution_t> yuyv_sizes;
    };

    void enum_sizes_for_fmt(int fd, uint32_t pixfmt, std::vector<resolution_t> &out) {
      v4l2_frmsizeenum frm {};
      frm.pixel_format = pixfmt;
      for (frm.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &frm) == 0; ++frm.index) {
        if (frm.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
          out.push_back(resolution_t {
            .width = static_cast<int>(frm.discrete.width),
            .height = static_cast<int>(frm.discrete.height),
          });
        } else if (frm.type == V4L2_FRMSIZE_TYPE_STEPWISE || frm.type == V4L2_FRMSIZE_TYPE_CONTINUOUS) {
          out.push_back(resolution_t {
            .width = static_cast<int>(frm.stepwise.max_width),
            .height = static_cast<int>(frm.stepwise.max_height),
          });
          out.push_back(resolution_t {
            .width = std::min(1280, static_cast<int>(frm.stepwise.max_width)),
            .height = std::min(720, static_cast<int>(frm.stepwise.max_height)),
          });
          out.push_back(resolution_t {
            .width = std::min(640, static_cast<int>(frm.stepwise.max_width)),
            .height = std::min(480, static_cast<int>(frm.stepwise.max_height)),
          });
          break;
        }
      }
    }

    bool probe_v4l2_device(const std::string &path, v4l2_caps_info_t &out, int &out_errno) {
      out = {};
      out_errno = 0;
      const int fd = open(path.c_str(), O_RDWR | O_NONBLOCK);
      if (fd < 0) {
        out_errno = errno;
        return false;
      }

      v4l2_capability cap {};
      if (xioctl(fd, VIDIOC_QUERYCAP, &cap) != 0) {
        out_errno = errno;
        close(fd);
        return false;
      }

      const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
      if ((caps & V4L2_CAP_VIDEO_CAPTURE) == 0 || (caps & V4L2_CAP_STREAMING) == 0) {
        close(fd);
        return false;
      }

      out.capture = true;
      out.name = reinterpret_cast<const char *>(cap.card);

      v4l2_fmtdesc fmt {};
      fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      for (fmt.index = 0; xioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0; ++fmt.index) {
        if (fmt.pixelformat == V4L2_PIX_FMT_MJPEG) {
          out.has_mjpeg = true;
          enum_sizes_for_fmt(fd, V4L2_PIX_FMT_MJPEG, out.mjpeg_sizes);
        } else if (fmt.pixelformat == V4L2_PIX_FMT_YUYV) {
          out.has_yuyv = true;
          enum_sizes_for_fmt(fd, V4L2_PIX_FMT_YUYV, out.yuyv_sizes);
        }
      }

      close(fd);
      return out.has_mjpeg || out.has_yuyv;
    }

    class yuyv_to_jpeg_encoder_t {
    public:
      yuyv_to_jpeg_encoder_t() = default;
      ~yuyv_to_jpeg_encoder_t() {
        cleanup();
      }

      yuyv_to_jpeg_encoder_t(const yuyv_to_jpeg_encoder_t &) = delete;
      yuyv_to_jpeg_encoder_t &operator=(const yuyv_to_jpeg_encoder_t &) = delete;

      bool init(int width, int height) {
        cleanup();
        const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
        if (!codec) {
          return false;
        }
        ctx_ = avcodec_alloc_context3(codec);
        if (!ctx_) {
          return false;
        }
        ctx_->pix_fmt = AV_PIX_FMT_YUVJ420P;
        ctx_->width = width;
        ctx_->height = height;
        ctx_->time_base = AVRational {1, 30};
        ctx_->flags |= AV_CODEC_FLAG_QSCALE;
        ctx_->global_quality = FF_QP2LAMBDA * 5;
        if (avcodec_open2(ctx_, codec, nullptr) < 0) {
          cleanup();
          return false;
        }
        frame_ = av_frame_alloc();
        pkt_ = av_packet_alloc();
        if (!frame_ || !pkt_) {
          cleanup();
          return false;
        }
        frame_->format = ctx_->pix_fmt;
        frame_->width = width;
        frame_->height = height;
        if (av_frame_get_buffer(frame_, 32) < 0) {
          cleanup();
          return false;
        }
        sws_ = sws_getContext(
          width, height, AV_PIX_FMT_YUYV422,
          width, height, AV_PIX_FMT_YUVJ420P,
          SWS_BILINEAR, nullptr, nullptr, nullptr
        );
        if (!sws_) {
          cleanup();
          return false;
        }
        width_ = width;
        height_ = height;
        return true;
      }

      bool encode(const uint8_t *yuyv, std::size_t size, std::vector<uint8_t> &out_jpeg) {
        if (!ctx_ || !sws_ || !frame_ || !pkt_) {
          return false;
        }
        const std::size_t min_size = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * 2;
        if (size < min_size) {
          return false;
        }
        const uint8_t *src_data[4] = {yuyv, nullptr, nullptr, nullptr};
        int src_linesize[4] = {width_ * 2, 0, 0, 0};
        if (av_frame_make_writable(frame_) < 0) {
          return false;
        }
        sws_scale(sws_, src_data, src_linesize, 0, height_, frame_->data, frame_->linesize);
        frame_->pts = pts_++;
        if (avcodec_send_frame(ctx_, frame_) < 0) {
          return false;
        }
        if (avcodec_receive_packet(ctx_, pkt_) < 0) {
          return false;
        }
        out_jpeg.assign(pkt_->data, pkt_->data + pkt_->size);
        av_packet_unref(pkt_);
        return is_valid_jpeg(out_jpeg.data(), out_jpeg.size());
      }

    private:
      void cleanup() {
        if (sws_) {
          sws_freeContext(sws_);
          sws_ = nullptr;
        }
        if (pkt_) {
          av_packet_free(&pkt_);
        }
        if (frame_) {
          av_frame_free(&frame_);
        }
        if (ctx_) {
          avcodec_free_context(&ctx_);
        }
      }

      AVCodecContext *ctx_ = nullptr;
      AVFrame *frame_ = nullptr;
      AVPacket *pkt_ = nullptr;
      SwsContext *sws_ = nullptr;
      int width_ = 0;
      int height_ = 0;
      int64_t pts_ = 0;
    };

    struct mapped_buffer_t {
      void *start = MAP_FAILED;
      std::size_t length = 0;
    };

    struct opened_v4l2_t {
      int fd = -1;
      bool is_mjpeg = false;
      int width = 0;
      int height = 0;
      int fps = DEFAULT_FPS;
      std::vector<mapped_buffer_t> buffers;
      yuyv_to_jpeg_encoder_t encoder;

      void close_all() {
        if (fd >= 0) {
          v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
          xioctl(fd, VIDIOC_STREAMOFF, &type);
        }
        for (auto &b : buffers) {
          if (b.start != MAP_FAILED && b.start != nullptr) {
            munmap(b.start, b.length);
          }
        }
        buffers.clear();
        if (fd >= 0) {
          close(fd);
          fd = -1;
        }
      }

      ~opened_v4l2_t() {
        close_all();
      }
    };

    open_status_t open_v4l2_capture(
      const std::string &device_id,
      int max_height,
      int fps,
      opened_v4l2_t &out,
      std::string &out_err
    ) {
      v4l2_caps_info_t caps_info;
      int probe_err = 0;
      if (!probe_v4l2_device(device_id, caps_info, probe_err)) {
        if (probe_err == EBUSY) {
          out_err = "Camera is in use by another app";
          return open_status_t::busy;
        }
        if (probe_err == ENOENT) {
          out_err = "Webcam device not found";
          return open_status_t::not_found;
        }
        out_err = "Webcam does not support MJPEG or YUYV capture";
        return open_status_t::error;
      }

      const int fd = open(device_id.c_str(), O_RDWR | O_NONBLOCK);
      if (fd < 0) {
        if (errno == EBUSY) {
          out_err = "Camera is in use by another app";
          return open_status_t::busy;
        }
        if (errno == ENOENT) {
          out_err = "Webcam device not found";
          return open_status_t::not_found;
        }
        out_err = std::string("Failed to open webcam: ") + std::strerror(errno);
        return open_status_t::error;
      }

      out.fd = fd;
      const bool use_mjpeg = caps_info.has_mjpeg;
      const auto &sizes = use_mjpeg ? caps_info.mjpeg_sizes : caps_info.yuyv_sizes;
      const resolution_t chosen = choose_best_resolution(sizes, max_height);
      const int target_w = chosen.width > 0 ? chosen.width : 640;
      const int target_h = chosen.height > 0 ? chosen.height : 480;

      v4l2_format fmt {};
      fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      fmt.fmt.pix.width = static_cast<uint32_t>(target_w);
      fmt.fmt.pix.height = static_cast<uint32_t>(target_h);
      fmt.fmt.pix.pixelformat = use_mjpeg ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_YUYV;
      fmt.fmt.pix.field = V4L2_FIELD_ANY;

      if (xioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
        const int e = errno;
        out.close_all();
        if (e == EBUSY) {
          out_err = "Camera is in use by another app";
          return open_status_t::busy;
        }
        out_err = std::string("Failed to configure webcam format: ") + std::strerror(e);
        return open_status_t::error;
      }

      out.is_mjpeg = (fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_MJPEG);
      out.width = static_cast<int>(fmt.fmt.pix.width);
      out.height = static_cast<int>(fmt.fmt.pix.height);
      out.fps = clamp_fps(fps);

      if (!out.is_mjpeg) {
        if (!out.encoder.init(out.width, out.height)) {
          out.close_all();
          out_err = "Camera lacks native MJPEG and software JPEG encoder is unavailable";
          return open_status_t::error;
        }
      }

      v4l2_streamparm parm {};
      parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      parm.parm.capture.timeperframe.numerator = 1;
      parm.parm.capture.timeperframe.denominator = static_cast<uint32_t>(out.fps);
      (void) xioctl(fd, VIDIOC_S_PARM, &parm);

      v4l2_requestbuffers req {};
      req.count = 4;
      req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      req.memory = V4L2_MEMORY_MMAP;
      if (xioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count < 2) {
        const int e = errno;
        out.close_all();
        if (e == EBUSY) {
          out_err = "Camera is in use by another app";
          return open_status_t::busy;
        }
        out_err = std::string("Failed to allocate webcam buffers: ") + std::strerror(e);
        return open_status_t::error;
      }

      out.buffers.resize(req.count);
      for (uint32_t i = 0; i < req.count; ++i) {
        v4l2_buffer buf {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
          out.close_all();
          out_err = "Failed to query webcam buffer";
          return open_status_t::error;
        }
        out.buffers[i].length = buf.length;
        out.buffers[i].start = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (out.buffers[i].start == MAP_FAILED) {
          out.close_all();
          out_err = "Failed to map webcam buffer";
          return open_status_t::error;
        }
        if (xioctl(fd, VIDIOC_QBUF, &buf) != 0) {
          out.close_all();
          out_err = "Failed to queue webcam buffer";
          return open_status_t::error;
        }
      }

      v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      if (xioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        const int e = errno;
        out.close_all();
        if (e == EBUSY) {
          out_err = "Camera is in use by another app";
          return open_status_t::busy;
        }
        if (e == EIO) {
          out_err = "Transient USB I/O error starting webcam stream";
          return open_status_t::error;
        }
        out_err = std::string("Failed to start webcam stream: ") + std::strerror(e);
        return open_status_t::error;
      }

      BOOST_LOG(info) << "Sunbeam webcam: opened " << device_id << " ("
                      << out.width << "x" << out.height << " @" << out.fps << "fps "
                      << (out.is_mjpeg ? "MJPEG passthrough" : "YUYV->MJPEG") << ")";
      return open_status_t::ok;
    }

    open_status_t open_v4l2_capture_with_retry(
      const std::string &device_id,
      int max_height,
      int fps,
      opened_v4l2_t &out,
      std::string &out_err
    ) {
      open_status_t st = open_v4l2_capture(device_id, max_height, fps, out, out_err);
      if (st == open_status_t::busy || (st == open_status_t::error && out_err.find("I/O error") != std::string::npos)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        out_err.clear();
        st = open_v4l2_capture(device_id, max_height, fps, out, out_err);
      }
      return st;
    }
#endif

    struct manager_state_t {
      std::mutex lifecycle_mutex;  ///< Serializes capture thread open/join transitions without holding mutex across join().
      std::mutex mutex;
      config_t cfg {};
      uint64_t next_sub_id = 1;
      std::map<uint64_t, subscriber_entry_t> subscribers;
      std::string active_device;
      int active_max_height = DEFAULT_MAX_HEIGHT;
      int active_fps = DEFAULT_FPS;
      std::atomic<bool> running {false};
      std::atomic<bool> stop_requested {false};
      std::thread capture_thread;
      std::shared_ptr<const std::vector<uint8_t>> latest_frame;
      std::condition_variable frame_cv;
    };

    manager_state_t &manager() {
      static manager_state_t instance;
      return instance;
    }

    void join_capture_thread_serialized(manager_state_t &mgr) {
      std::thread to_join;
      {
        std::lock_guard lg {mgr.mutex};
        mgr.stop_requested.store(true, std::memory_order_release);
        if (mgr.capture_thread.joinable()) {
          to_join = std::move(mgr.capture_thread);
        }
      }
      if (to_join.joinable()) {
        if (to_join.get_id() == std::this_thread::get_id()) {
          to_join.detach();
        } else {
          to_join.join();
        }
      }
      mgr.running.store(false, std::memory_order_release);
      std::lock_guard lg {mgr.mutex};
      mgr.active_device.clear();
    }

    std::vector<std::function<void()>> drain_subscribers_locked(manager_state_t &mgr) {
      std::vector<std::function<void()>> close_cbs;
      close_cbs.reserve(mgr.subscribers.size());
      for (auto &[id, entry] : mgr.subscribers) {
        if (entry.on_closed) {
          close_cbs.push_back(std::move(entry.on_closed));
        }
      }
      mgr.subscribers.clear();
      return close_cbs;
    }

    void publish_frame(std::shared_ptr<const std::vector<uint8_t>> frame) {
      if (!frame || frame->empty()) {
        return;
      }
      std::vector<std::function<void(std::shared_ptr<const std::vector<uint8_t>>)>> callbacks;
      {
        auto &mgr = manager();
        std::lock_guard lg {mgr.mutex};
        mgr.latest_frame = frame;
        callbacks.reserve(mgr.subscribers.size());
        for (const auto &[id, entry] : mgr.subscribers) {
          callbacks.push_back(entry.on_frame);
        }
        mgr.frame_cv.notify_all();
      }
      for (const auto &cb : callbacks) {
        if (cb) {
          cb(frame);
        }
      }
    }

#ifdef __linux__
    void capture_loop(std::shared_ptr<opened_v4l2_t> dev, std::string device_id, int max_height, int fps) {
      auto &mgr = manager();
      const auto min_interval = std::chrono::microseconds(1'000'000 / std::max(1, dev->fps));
      auto next_emit = std::chrono::steady_clock::now();
      auto last_frame_at = std::chrono::steady_clock::now();
      bool received_any_frame = false;
      int reopen_attempts = 0;
      std::vector<uint8_t> encoded;

      while (!mgr.stop_requested.load(std::memory_order_acquire)) {
        pollfd pfd {};
        pfd.fd = dev->fd;
        pfd.events = POLLIN;
        const int pr = poll(&pfd, 1, 100);
        if (pr < 0) {
          if (errno == EINTR) {
            continue;
          }
          BOOST_LOG(warning) << "Sunbeam webcam: poll failed on " << device_id << ": " << std::strerror(errno);
          break;
        }
        if (pr == 0) {
          const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - last_frame_at
          ).count();
          if (should_recover_from_stall(elapsed_ms, received_any_frame)) {
            if (reopen_attempts >= MAX_CAPTURE_REOPENS) {
              BOOST_LOG(warning) << "Sunbeam webcam: giving up after " << elapsed_ms
                                 << "ms stall on " << device_id;
              break;
            }
            ++reopen_attempts;
            BOOST_LOG(warning) << "Sunbeam webcam: no frames from " << device_id
                               << " for " << elapsed_ms << "ms (reopen "
                               << reopen_attempts << "/" << MAX_CAPTURE_REOPENS << ")";
            dev->close_all();
            for (int i = 0; i < 6 && !mgr.stop_requested.load(std::memory_order_acquire); ++i) {
              std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            if (mgr.stop_requested.load(std::memory_order_acquire)) {
              break;
            }
            std::string reopen_err;
            if (open_v4l2_capture_with_retry(device_id, max_height, fps, *dev, reopen_err) != open_status_t::ok) {
              BOOST_LOG(warning) << "Sunbeam webcam: reopen failed on " << device_id << ": " << reopen_err;
              break;
            }
            last_frame_at = std::chrono::steady_clock::now();
            next_emit = last_frame_at;
            received_any_frame = false;
          }
          continue;
        }

        v4l2_buffer buf {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(dev->fd, VIDIOC_DQBUF, &buf) != 0) {
          if (errno == EAGAIN) {
            continue;
          }
          BOOST_LOG(warning) << "Sunbeam webcam: DQBUF failed on " << device_id << ": " << std::strerror(errno);
          break;
        }

        const auto now = std::chrono::steady_clock::now();
        if (buf.index < dev->buffers.size() && buf.bytesused > 0 && now >= next_emit) {
          const auto *raw = static_cast<const uint8_t *>(dev->buffers[buf.index].start);
          if (dev->is_mjpeg) {
            if (is_valid_jpeg(raw, buf.bytesused)) {
              auto frame = std::make_shared<std::vector<uint8_t>>(raw, raw + buf.bytesused);
              publish_frame(std::move(frame));
              last_frame_at = now;
              received_any_frame = true;
              reopen_attempts = 0;
              next_emit = now + min_interval;
            }
          } else {
            if (dev->encoder.encode(raw, buf.bytesused, encoded)) {
              auto frame = std::make_shared<std::vector<uint8_t>>(encoded);
              publish_frame(std::move(frame));
              last_frame_at = now;
              received_any_frame = true;
              reopen_attempts = 0;
              next_emit = now + min_interval;
            }
          }
        }

        if (xioctl(dev->fd, VIDIOC_QBUF, &buf) != 0) {
          BOOST_LOG(warning) << "Sunbeam webcam: QBUF failed on " << device_id << ": " << std::strerror(errno);
          break;
        }
      }

      dev->close_all();
      std::vector<std::function<void()>> close_cbs;
      {
        std::lock_guard lg {mgr.mutex};
        mgr.running.store(false, std::memory_order_release);
        if (!mgr.stop_requested.load(std::memory_order_acquire)) {
          close_cbs.reserve(mgr.subscribers.size());
          for (auto &[id, entry] : mgr.subscribers) {
            if (entry.on_closed) {
              close_cbs.push_back(std::move(entry.on_closed));
            }
          }
          mgr.subscribers.clear();
          mgr.active_device.clear();
          mgr.frame_cv.notify_all();
        }
      }
      BOOST_LOG(info) << "Sunbeam webcam: closed " << device_id;
      for (const auto &cb : close_cbs) {
        cb();
      }
    }
#endif

    std::string resolve_target_device(const std::string &requested, const config_t &cfg) {
      if (!requested.empty()) {
        return requested;
      }
      if (!cfg.default_device.empty()) {
        return cfg.default_device;
      }
      const auto devices = list_devices();
      return devices.empty() ? std::string {} : devices.front().id;
    }
  }  // namespace

  int clamp_max_height(int max_height) {
    return std::max(MIN_MAX_HEIGHT, std::min(MAX_MAX_HEIGHT, max_height));
  }

  int clamp_fps(int fps) {
    return std::max(MIN_FPS, std::min(MAX_FPS, fps));
  }

  config_t clamp_config(const config_t &cfg) {
    config_t out = cfg;
    out.max_height = clamp_max_height(cfg.max_height);
    out.fps = clamp_fps(cfg.fps);
    return out;
  }

  bool is_valid_jpeg(const uint8_t *data, std::size_t size) {
    return data != nullptr && size >= 4 && data[0] == 0xFF && data[1] == 0xD8;
  }

  std::string format_mjpeg_part(const uint8_t *jpeg_data, std::size_t jpeg_size) {
    std::string out;
    out.reserve(jpeg_size + 128);
    out += "--";
    out += MULTIPART_BOUNDARY;
    out += "\r\nContent-Type: image/jpeg\r\nContent-Length: ";
    out += std::to_string(jpeg_size);
    out += "\r\n\r\n";
    out.append(reinterpret_cast<const char *>(jpeg_data), jpeg_size);
    out += "\r\n";
    return out;
  }

  resolution_t choose_best_resolution(const std::vector<resolution_t> &candidates, int max_height) {
    if (candidates.empty()) {
      return resolution_t {.width = 640, .height = 480};
    }
    const int cap_h = clamp_max_height(max_height);
    resolution_t best_under {};
    resolution_t smallest {};
    for (const auto &c : candidates) {
      if (c.width <= 0 || c.height <= 0) {
        continue;
      }
      if (smallest.height == 0 || c.height < smallest.height ||
          (c.height == smallest.height && c.width > smallest.width)) {
        smallest = c;
      }
      if (c.height <= cap_h) {
        if (c.height > best_under.height ||
            (c.height == best_under.height && c.width > best_under.width)) {
          best_under = c;
        }
      }
    }
    if (best_under.height > 0) {
      return best_under;
    }
    return smallest.height > 0 ? smallest : resolution_t {.width = 640, .height = 480};
  }

  stream_params_t parse_stream_params(
    const std::string &requested_device,
    std::string_view max_height_arg,
    std::string_view fps_arg,
    const config_t &host_cfg
  ) {
    stream_params_t out;
    out.device_id = !requested_device.empty() ? requested_device : host_cfg.default_device;
    const int host_max_h = clamp_max_height(host_cfg.max_height);
    const int host_fps = clamp_fps(host_cfg.fps);

    int req_h = host_max_h;
    if (!max_height_arg.empty()) {
      int parsed = 0;
      const auto res = std::from_chars(max_height_arg.data(), max_height_arg.data() + max_height_arg.size(), parsed);
      if (res.ec == std::errc()) {
        req_h = clamp_max_height(parsed);
      }
    }
    out.max_height = std::min(req_h, host_max_h);

    int req_fps = host_fps;
    if (!fps_arg.empty()) {
      int parsed = 0;
      const auto res = std::from_chars(fps_arg.data(), fps_arg.data() + fps_arg.size(), parsed);
      if (res.ec == std::errc()) {
        req_fps = clamp_fps(parsed);
      }
    }
    out.fps = std::min(req_fps, host_fps);
    return out;
  }

  std::string devices_to_json(
    bool supported,
    const config_t &cfg,
    int active_viewers,
    const std::vector<device_info_t> &devices
  ) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &d : devices) {
      arr.push_back({
        {"id", d.id},
        {"name", d.name},
        {"nativeMjpeg", d.native_mjpeg},
        {"maxWidth", d.max_width},
        {"maxHeight", d.max_height},
      });
    }
    nlohmann::json doc = {
      {"supported", supported},
      {"enabled", cfg.enabled},
      {"defaultDevice", cfg.default_device},
      {"maxHeight", clamp_max_height(cfg.max_height)},
      {"fps", clamp_fps(cfg.fps)},
      {"activeViewers", active_viewers},
      {"devices", std::move(arr)},
    };
    return doc.dump();
  }

  int http_status_for(open_status_t status) {
    switch (status) {
      case open_status_t::ok:
        return 200;
      case open_status_t::disabled:
        return 403;
      case open_status_t::not_found:
        return 404;
      case open_status_t::busy:
        return 409;
      case open_status_t::unsupported:
        return 501;
      case open_status_t::error:
      default:
        return 500;
    }
  }

  bool should_recover_from_stall(int64_t elapsed_ms, bool received_any_frame) {
    const int64_t threshold = received_any_frame ? FRAME_STALL_TIMEOUT_MS : FIRST_FRAME_TIMEOUT_MS;
    return elapsed_ms >= threshold;
  }

  void latest_frame_mailbox_t::reserve_for_headers() {
    std::lock_guard lg {mutex_};
    if (!closed_) {
      sending_ = true;
    }
  }

  bool latest_frame_mailbox_t::push(std::shared_ptr<const std::vector<uint8_t>> frame) {
    std::lock_guard lg {mutex_};
    if (closed_) {
      return false;
    }
    if (pending_) {
      ++dropped_;
    }
    pending_ = std::move(frame);
    if (sending_) {
      return false;
    }
    sending_ = true;
    return true;
  }

  std::shared_ptr<const std::vector<uint8_t>> latest_frame_mailbox_t::take_next_or_idle() {
    std::lock_guard lg {mutex_};
    if (closed_ || !pending_) {
      sending_ = false;
      pending_.reset();
      return nullptr;
    }
    sending_ = true;
    return std::move(pending_);
  }

  void latest_frame_mailbox_t::close() {
    std::lock_guard lg {mutex_};
    closed_ = true;
    sending_ = false;
    pending_.reset();
  }

  bool latest_frame_mailbox_t::is_closed() const {
    std::lock_guard lg {mutex_};
    return closed_;
  }

  bool latest_frame_mailbox_t::is_sending() const {
    std::lock_guard lg {mutex_};
    return sending_;
  }

  std::size_t latest_frame_mailbox_t::dropped_count() const {
    std::lock_guard lg {mutex_};
    return dropped_;
  }

  bool is_supported() {
#ifdef __linux__
    return true;
#else
    return false;
#endif
  }

  config_t get_config() {
    std::lock_guard lg {manager().mutex};
    return manager().cfg;
  }

  void set_config(const config_t &cfg) {
    auto &mgr = manager();
    std::vector<std::function<void()>> close_cbs;
    bool should_stop = false;
    {
      std::lock_guard life_lg {mgr.lifecycle_mutex};
      {
        std::lock_guard lg {mgr.mutex};
        const bool disabled_now = mgr.cfg.enabled && !cfg.enabled;
        mgr.cfg = clamp_config(cfg);
        if (disabled_now) {
          close_cbs = drain_subscribers_locked(mgr);
          should_stop = true;
        }
      }
      if (should_stop) {
        join_capture_thread_serialized(mgr);
      }
    }
    for (const auto &cb : close_cbs) {
      cb();
    }
  }

  std::vector<device_info_t> list_devices() {
    std::vector<device_info_t> out;
#ifdef __linux__
    std::vector<std::string> paths;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator("/dev", ec)) {
      const std::string name = entry.path().filename().string();
      if (name.rfind("video", 0) == 0) {
        paths.push_back(entry.path().string());
      }
    }
    std::sort(paths.begin(), paths.end(), [](const std::string &a, const std::string &b) {
      return parse_video_index(a) < parse_video_index(b);
    });
    for (const auto &path : paths) {
      v4l2_caps_info_t caps_info;
      int err = 0;
      if (!probe_v4l2_device(path, caps_info, err)) {
        continue;
      }
      const auto &sizes = caps_info.has_mjpeg ? caps_info.mjpeg_sizes : caps_info.yuyv_sizes;
      const resolution_t max_res = choose_best_resolution(sizes, MAX_MAX_HEIGHT);
      out.push_back(device_info_t {
        .id = path,
        .name = caps_info.name.empty() ? path : caps_info.name,
        .native_mjpeg = caps_info.has_mjpeg,
        .max_width = max_res.width,
        .max_height = max_res.height,
      });
    }
#endif
    return out;
  }

  std::string list_devices_json() {
    config_t cfg;
    int viewers = 0;
    {
      auto &mgr = manager();
      std::lock_guard lg {mgr.mutex};
      cfg = mgr.cfg;
      viewers = static_cast<int>(mgr.subscribers.size());
    }
    return devices_to_json(is_supported(), cfg, viewers, list_devices());
  }

  open_status_t subscribe(
    const stream_params_t &params,
    std::function<void(std::shared_ptr<const std::vector<uint8_t>>)> on_frame,
    std::shared_ptr<stream_subscription_t> &out_sub,
    std::string &out_err,
    std::function<void()> on_closed
  ) {
    out_sub.reset();
    out_err.clear();
#ifndef __linux__
    (void) params;
    (void) on_frame;
    (void) on_closed;
    out_err = "Webcam streaming is currently supported on Linux hosts";
    return open_status_t::unsupported;
#else
    auto &mgr = manager();
    config_t cfg;
    {
      std::lock_guard lg {mgr.mutex};
      cfg = mgr.cfg;
    }
    if (!cfg.enabled) {
      out_err = "Webcam streaming is disabled on the host";
      return open_status_t::disabled;
    }
    const std::string target_device = resolve_target_device(params.device_id, cfg);
    if (target_device.empty()) {
      out_err = "No webcam found on host";
      return open_status_t::not_found;
    }

    const int eff_h = std::min(clamp_max_height(params.max_height), clamp_max_height(cfg.max_height));
    const int eff_fps = std::min(clamp_fps(params.fps), clamp_fps(cfg.fps));

    std::vector<std::function<void()>> replaced_close_cbs;
    {
      std::lock_guard life_lg {mgr.lifecycle_mutex};
      bool need_open = false;
      bool switching_device = false;
      {
        std::lock_guard lg {mgr.mutex};
        if (!mgr.cfg.enabled) {
          out_err = "Webcam streaming is disabled on the host";
          return open_status_t::disabled;
        }
        switching_device = !mgr.active_device.empty() && mgr.active_device != target_device;
        need_open = !mgr.running.load(std::memory_order_acquire) ||
                    switching_device ||
                    mgr.subscribers.empty();
        if (switching_device && !mgr.subscribers.empty()) {
          replaced_close_cbs = drain_subscribers_locked(mgr);
        }
      }
      if (need_open) {
        join_capture_thread_serialized(mgr);
        auto dev = std::make_shared<opened_v4l2_t>();
        const open_status_t st = open_v4l2_capture_with_retry(target_device, eff_h, eff_fps, *dev, out_err);
        if (st != open_status_t::ok) {
          for (const auto &cb : replaced_close_cbs) {
            cb();
          }
          return st;
        }
        std::lock_guard lg {mgr.mutex};
        mgr.active_device = target_device;
        mgr.active_max_height = eff_h;
        mgr.active_fps = eff_fps;
        mgr.latest_frame.reset();
        mgr.stop_requested.store(false, std::memory_order_release);
        mgr.running.store(true, std::memory_order_release);
        mgr.capture_thread = std::thread([dev, target_device, eff_h, eff_fps]() {
          capture_loop(dev, target_device, eff_h, eff_fps);
        });
      }

      std::lock_guard lg {mgr.mutex};
      auto sub = std::make_shared<stream_subscription_t>();
      sub->id = mgr.next_sub_id++;
      sub->device_id = mgr.active_device;
      mgr.subscribers[sub->id] = subscriber_entry_t {
        .handle = sub,
        .on_frame = std::move(on_frame),
        .on_closed = std::move(on_closed),
      };
      out_sub = sub;
    }
    for (const auto &cb : replaced_close_cbs) {
      cb();
    }
    return open_status_t::ok;
#endif
  }

  void unsubscribe(const std::shared_ptr<stream_subscription_t> &sub) {
    if (!sub) {
      return;
    }
    auto &mgr = manager();
    std::lock_guard life_lg {mgr.lifecycle_mutex};
    bool should_stop = false;
    {
      std::lock_guard lg {mgr.mutex};
      mgr.subscribers.erase(sub->id);
      should_stop = mgr.subscribers.empty();
    }
    if (should_stop) {
      join_capture_thread_serialized(mgr);
    }
  }

  bool capture_snapshot(
    const std::string &requested_device,
    int max_height,
    std::vector<uint8_t> &out_jpeg,
    std::string &out_err,
    int &out_http_status
  ) {
    out_jpeg.clear();
    out_err.clear();
    out_http_status = 500;
    const config_t cfg = get_config();
    stream_params_t params;
    params.device_id = requested_device;
    params.max_height = clamp_max_height(max_height > 0 ? max_height : cfg.max_height);
    params.fps = cfg.fps;

    std::mutex snap_mu;
    std::condition_variable snap_cv;
    std::shared_ptr<const std::vector<uint8_t>> captured;

    std::shared_ptr<stream_subscription_t> sub;
    const open_status_t st = subscribe(
      params,
      [&](std::shared_ptr<const std::vector<uint8_t>> frame) {
        std::lock_guard lg {snap_mu};
        if (!captured) {
          captured = std::move(frame);
          snap_cv.notify_all();
        }
      },
      sub,
      out_err
    );
    if (st != open_status_t::ok) {
      out_http_status = http_status_for(st);
      return false;
    }

    {
      std::unique_lock lk {snap_mu};
      snap_cv.wait_for(lk, std::chrono::seconds(3), [&]() { return captured != nullptr; });
    }
    unsubscribe(sub);
    if (!captured || captured->empty()) {
      out_err = "Timed out waiting for webcam frame";
      out_http_status = 504;
      return false;
    }
    out_jpeg = *captured;
    out_http_status = 200;
    return true;
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void reset() {
      auto &mgr = manager();
      std::vector<std::function<void()>> close_cbs;
      {
        std::lock_guard life_lg {mgr.lifecycle_mutex};
        {
          std::lock_guard lg {mgr.mutex};
          close_cbs = drain_subscribers_locked(mgr);
        }
        join_capture_thread_serialized(mgr);
        std::lock_guard lg {mgr.mutex};
        mgr.cfg = config_t {};
        mgr.latest_frame.reset();
      }
      for (const auto &cb : close_cbs) {
        cb();
      }
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::webcam
