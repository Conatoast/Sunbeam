/**
 * @file src/sunbeam_webcam.h
 * @brief Lazy, refcounted Linux V4L2 webcam capture and non-blocking MJPEG streaming API.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sunbeam::webcam {
  constexpr int MIN_MAX_HEIGHT = 240;
  constexpr int MAX_MAX_HEIGHT = 1080;
  constexpr int DEFAULT_MAX_HEIGHT = 720;

  constexpr int MIN_FPS = 5;
  constexpr int MAX_FPS = 30;
  constexpr int DEFAULT_FPS = 24;

  constexpr int64_t FIRST_FRAME_TIMEOUT_MS = 2500;
  constexpr int64_t FRAME_STALL_TIMEOUT_MS = 3000;
  constexpr int MAX_CAPTURE_REOPENS = 2;

  constexpr std::string_view MULTIPART_BOUNDARY = "sunbeamframe";

  struct config_t {
    bool enabled = true;
    std::string default_device;  ///< Empty = first available capture device
    int max_height = DEFAULT_MAX_HEIGHT;
    int fps = DEFAULT_FPS;
  };

  struct device_info_t {
    std::string id;
    std::string name;
    bool native_mjpeg = false;
    int max_width = 0;
    int max_height = 0;
  };

  struct resolution_t {
    int width = 0;
    int height = 0;
  };

  struct stream_params_t {
    std::string device_id;
    int max_height = DEFAULT_MAX_HEIGHT;
    int fps = DEFAULT_FPS;
  };

  enum class open_status_t {
    ok,
    unsupported,
    disabled,
    not_found,
    busy,
    error,
  };

  /**
   * @brief Pure helpers (unit-testable without real V4L2 devices).
   */
  int clamp_max_height(int max_height);
  int clamp_fps(int fps);
  config_t clamp_config(const config_t &cfg);
  bool is_valid_jpeg(const uint8_t *data, std::size_t size);
  std::string format_mjpeg_part(const uint8_t *jpeg_data, std::size_t jpeg_size);
  resolution_t choose_best_resolution(const std::vector<resolution_t> &candidates, int max_height);
  stream_params_t parse_stream_params(
    const std::string &requested_device,
    std::string_view max_height_arg,
    std::string_view fps_arg,
    const config_t &host_cfg
  );
  std::string devices_to_json(
    bool supported,
    const config_t &cfg,
    int active_viewers,
    const std::vector<device_info_t> &devices
  );
  int http_status_for(open_status_t status);
  bool should_recover_from_stall(int64_t elapsed_ms, bool received_any_frame);

  /**
   * @brief Depth-1 latest-frame mailbox used by async HTTP stream subscribers so slow clients
   *        always drop stale frames instead of building latency or blocking Boost.Asio.
   */
  class latest_frame_mailbox_t {
  public:
    /**
     * @brief Store a new frame. Returns true if the caller should immediately start sending
     *        (i.e. no send is currently in flight and the mailbox is not closed).
     */
    bool push(std::shared_ptr<const std::vector<uint8_t>> frame);

    /**
     * @brief Take the latest pending frame if one exists, otherwise clear the sending flag.
     */
    std::shared_ptr<const std::vector<uint8_t>> take_next_or_idle();

    /**
     * @brief Mark this mailbox closed and discard any pending frame.
     */
    void close();

    bool is_closed() const;
    bool is_sending() const;
    std::size_t dropped_count() const;

  private:
    mutable std::mutex mutex_;
    std::shared_ptr<const std::vector<uint8_t>> pending_;
    bool sending_ = false;
    bool closed_ = false;
    std::size_t dropped_ = 0;
  };

  /**
   * @brief Host support query (true on Linux builds).
   */
  bool is_supported();

  config_t get_config();
  void set_config(const config_t &cfg);

  /**
   * @brief Enumerate capture-capable webcam devices on this host.
   */
  std::vector<device_info_t> list_devices();

  /**
   * @brief Serialize GET /sunbeam-webcam/devices response JSON.
   */
  std::string list_devices_json();

  /**
   * @brief Capture a single JPEG snapshot (shares active session if running; otherwise opens
   *        and closes immediately so the camera LED turns back off).
   */
  bool capture_snapshot(
    const std::string &requested_device,
    int max_height,
    std::vector<uint8_t> &out_jpeg,
    std::string &out_err,
    int &out_http_status
  );

  struct stream_subscription_t {
    uint64_t id = 0;
    std::string device_id;
    latest_frame_mailbox_t mailbox;
  };

  /**
   * @brief Register an async stream subscriber and lazily start the capture thread if needed.
   *        Caller must invoke @ref unsubscribe when the HTTP connection finishes or errors.
   */
  open_status_t subscribe(
    const stream_params_t &params,
    std::function<void(std::shared_ptr<const std::vector<uint8_t>>)> on_frame,
    std::shared_ptr<stream_subscription_t> &out_sub,
    std::string &out_err,
    std::function<void()> on_closed = nullptr
  );

  /**
   * @brief Unregister a subscriber. Stops the capture thread and closes the camera immediately
   *        when the last subscriber disconnects.
   */
  void unsubscribe(const std::shared_ptr<stream_subscription_t> &sub);

  /**
   * @brief Cycle-free async MJPEG sender over Simple-Web-Server's non-blocking Response::send().
   *        Uses a depth-1 latest-frame mailbox so slow clients always drop stale frames.
   */
  template<typename RespPtr, typename ErrorCode = std::error_code>
  class mjpeg_stream_sender_t: public std::enable_shared_from_this<mjpeg_stream_sender_t<RespPtr, ErrorCode>> {
  public:
    using unsubscribe_fn_t = std::function<void(const std::shared_ptr<stream_subscription_t> &)>;

    mjpeg_stream_sender_t(RespPtr resp, unsubscribe_fn_t on_unsubscribe):
        resp_(std::move(resp)),
        on_unsubscribe_(std::move(on_unsubscribe)) {}

    void reserve_for_headers() {
      // Reserve sending state before subscribe() so no frame can overtake the HTTP headers.
      mailbox_.push(std::make_shared<std::vector<uint8_t>>());
    }

    void set_subscription(std::shared_ptr<stream_subscription_t> sub) {
      std::lock_guard lg {state_mutex_};
      sub_ = std::move(sub);
    }

    void start_headers() {
      auto self = this->shared_from_this();
      std::lock_guard lg {write_mutex_};
      if (mailbox_.is_closed() || !resp_) {
        return;
      }
      resp_->close_connection_after_response = true;
      const std::string header =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=" +
        std::string(MULTIPART_BOUNDARY) +
        "\r\n"
        "Cache-Control: no-store, no-cache, must-revalidate, max-age=0\r\n"
        "Pragma: no-cache\r\n"
        "Connection: close\r\n\r\n";
      resp_->write(header.data(), static_cast<std::streamsize>(header.size()));
      resp_->send([self](const ErrorCode &ec) {
        self->on_send_complete(ec);
      });
    }

    void on_frame(std::shared_ptr<const std::vector<uint8_t>> frame) {
      if (!frame || frame->empty()) {
        return;
      }
      if (mailbox_.push(std::move(frame))) {
        auto next = mailbox_.take_next_or_idle();
        if (next && !next->empty()) {
          send_frame(next);
        }
      }
    }

    void close_and_unsub() {
      mailbox_.close();
      std::shared_ptr<stream_subscription_t> sub_copy;
      unsubscribe_fn_t unsub_cb;
      {
        std::lock_guard lg {state_mutex_};
        sub_copy = std::move(sub_);
        unsub_cb = on_unsubscribe_;
      }
      if (sub_copy && unsub_cb) {
        unsub_cb(sub_copy);
      }
      std::lock_guard lg {write_mutex_};
      resp_.reset();
    }

    bool is_closed() const {
      return mailbox_.is_closed();
    }

    std::size_t dropped_count() const {
      return mailbox_.dropped_count();
    }

  private:
    void on_send_complete(const ErrorCode &ec) {
      if (ec) {
        close_and_unsub();
        return;
      }
      auto next = mailbox_.take_next_or_idle();
      if (next && !next->empty()) {
        send_frame(next);
      } else if (next) {
        // Header sentinel popped; drain once more in case a real frame raced in.
        auto after = mailbox_.take_next_or_idle();
        if (after && !after->empty()) {
          send_frame(after);
        }
      }
    }

    void send_frame(const std::shared_ptr<const std::vector<uint8_t>> &frame) {
      if (!frame || frame->empty() || mailbox_.is_closed()) {
        return;
      }
      const std::string part = format_mjpeg_part(frame->data(), frame->size());
      auto self = this->shared_from_this();
      std::lock_guard lg {write_mutex_};
      if (mailbox_.is_closed() || !resp_) {
        return;
      }
      resp_->write(part.data(), static_cast<std::streamsize>(part.size()));
      resp_->send([self](const ErrorCode &ec) {
        self->on_send_complete(ec);
      });
    }

    RespPtr resp_;
    unsubscribe_fn_t on_unsubscribe_;
    latest_frame_mailbox_t mailbox_;
    std::mutex state_mutex_;
    std::shared_ptr<stream_subscription_t> sub_;
    std::mutex write_mutex_;
  };

  /**
   * @brief Async, non-blocking Simple-Web-Server handler for GET /sunbeam-webcam/stream.
   *        Header-templated so sunbeam_webcam.cpp has no dependency on OpenSSL/Simple-Web-Server.
   */
  template<typename RespPtr, typename ErrorCode = std::error_code>
  void start_mjpeg_http_stream(
    RespPtr resp,
    const stream_params_t &params,
    std::function<void(RespPtr, int, std::string_view)> send_json_error
  ) {
    auto sender = std::make_shared<mjpeg_stream_sender_t<RespPtr, ErrorCode>>(
      resp,
      [](const std::shared_ptr<stream_subscription_t> &s) {
        unsubscribe(s);
      }
    );
    sender->reserve_for_headers();

    std::string err;
    std::shared_ptr<stream_subscription_t> sub;
    std::weak_ptr<mjpeg_stream_sender_t<RespPtr, ErrorCode>> weak_sender = sender;
    const open_status_t status = subscribe(
      params,
      [sender](std::shared_ptr<const std::vector<uint8_t>> frame) {
        sender->on_frame(std::move(frame));
      },
      sub,
      err,
      [weak_sender]() {
        if (auto s = weak_sender.lock()) {
          s->close_and_unsub();
        }
      }
    );
    if (status != open_status_t::ok) {
      sender->close_and_unsub();
      send_json_error(resp, http_status_for(status), err);
      return;
    }

    sender->set_subscription(std::move(sub));
    sender->start_headers();
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void reset();
  }  // namespace testing
#endif
}  // namespace sunbeam::webcam
