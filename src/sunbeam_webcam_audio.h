/**
 * @file src/sunbeam_webcam_audio.h
 * @brief Lazy, refcounted Linux PipeWire/PulseAudio webcam microphone capture and non-blocking PCM streaming API.
 */
#pragma once

// standard includes
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sunbeam::webcam_audio {
  constexpr int MIN_SAMPLE_RATE = 16000;
  constexpr int MAX_SAMPLE_RATE = 48000;
  constexpr int DEFAULT_SAMPLE_RATE = 24000;
  constexpr int CHUNK_MS = 20;
  constexpr std::size_t MAX_PENDING_CHUNKS = 8;  ///< ~160 ms bounded FIFO

  struct audio_source_info_t {
    std::string id;
    std::string name;
    bool is_usb = false;
  };

  struct stream_params_t {
    std::string source_id;
    int sample_rate = DEFAULT_SAMPLE_RATE;
  };

  enum class open_status_t {
    ok,
    unsupported,
    disabled,
    not_found,
    error,
  };

  /**
   * @brief Pure helpers (unit-testable without real PulseAudio devices).
   */
  int clamp_sample_rate(int rate);
  std::size_t chunk_bytes_for(int rate);
  bool is_monitor_source(std::string_view name);
  bool is_usb_audio_source(std::string_view id, std::string_view description);
  std::string choose_audio_source(
    std::string_view requested_id,
    std::string_view default_source,
    const std::vector<audio_source_info_t> &sources
  );
  stream_params_t parse_stream_params(
    const std::string &requested_source,
    std::string_view rate_arg
  );
  std::string audio_sources_to_json(
    bool supported,
    bool enabled,
    int active_listeners,
    std::string_view default_source,
    const std::vector<audio_source_info_t> &sources
  );
  int http_status_for(open_status_t status);

  /**
   * @brief Bounded FIFO queue for async PCM HTTP streaming so slow clients drop oldest chunks
   *        instead of building latency or blocking Boost.Asio.
   */
  class pcm_stream_mailbox_t {
  public:
    explicit pcm_stream_mailbox_t(std::size_t max_chunks = MAX_PENDING_CHUNKS);

    bool reserve_for_headers();
    bool push(std::shared_ptr<const std::vector<uint8_t>> chunk);
    std::shared_ptr<const std::vector<uint8_t>> take_next_or_idle();
    void close();

    bool is_closed() const;
    bool is_sending() const;
    std::size_t dropped_count() const;

  private:
    mutable std::mutex mutex_;
    std::deque<std::shared_ptr<const std::vector<uint8_t>>> queue_;
    std::size_t max_chunks_;
    bool sending_ = false;
    bool closed_ = false;
    std::size_t dropped_ = 0;
  };

  struct audio_subscription_t {
    uint64_t id = 0;
    std::string source_id;
    int sample_rate = DEFAULT_SAMPLE_RATE;
  };

  /**
   * @brief Host support query (true on Linux builds).
   */
  bool is_supported();

  /**
   * @brief Enumerate non-monitor microphone capture sources on this host.
   */
  std::vector<audio_source_info_t> list_audio_sources(std::string &out_default_source);

  /**
   * @brief Serialize GET /sunbeam-webcam/audio-sources response JSON.
   */
  std::string list_audio_sources_json();

  /**
   * @brief Register an async PCM subscriber and lazily start capture if needed.
   *        Caller must invoke @ref unsubscribe when the HTTP connection finishes or errors.
   */
  open_status_t subscribe(
    const stream_params_t &params,
    std::function<void(std::shared_ptr<const std::vector<uint8_t>>)> on_chunk,
    std::shared_ptr<audio_subscription_t> &out_sub,
    std::string &out_err,
    std::function<void()> on_closed = nullptr
  );

  /**
   * @brief Unregister a subscriber. Stops capture immediately when the last listener leaves.
   */
  void unsubscribe(const std::shared_ptr<audio_subscription_t> &sub);

  /**
   * @brief Cycle-free async PCM sender over Simple-Web-Server's non-blocking Response::send().
   */
  template<typename RespPtr, typename ErrorCode = std::error_code>
  class pcm_stream_sender_t: public std::enable_shared_from_this<pcm_stream_sender_t<RespPtr, ErrorCode>> {
  public:
    using unsubscribe_fn_t = std::function<void(const std::shared_ptr<audio_subscription_t> &)>;

    pcm_stream_sender_t(RespPtr resp, unsubscribe_fn_t on_unsubscribe):
        resp_(std::move(resp)),
        on_unsubscribe_(std::move(on_unsubscribe)) {}

    void reserve_for_headers() {
      mailbox_.reserve_for_headers();
    }

    void set_subscription(std::shared_ptr<audio_subscription_t> sub) {
      std::lock_guard lg {state_mutex_};
      sub_ = std::move(sub);
    }

    void start_headers(int sample_rate, const std::string &source_id) {
      auto self = this->shared_from_this();
      std::lock_guard lg {write_mutex_};
      if (mailbox_.is_closed() || !resp_) {
        return;
      }
      resp_->close_connection_after_response = true;
      const std::string header =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "X-Sunbeam-Audio-Rate: " +
        std::to_string(sample_rate) +
        "\r\n"
        "X-Sunbeam-Audio-Channels: 1\r\n"
        "X-Sunbeam-Audio-Format: s16le\r\n"
        "X-Sunbeam-Audio-Source: " +
        source_id +
        "\r\n"
        "Cache-Control: no-store, no-cache, must-revalidate, max-age=0\r\n"
        "Pragma: no-cache\r\n"
        "Connection: close\r\n\r\n";
      resp_->write(header.data(), static_cast<std::streamsize>(header.size()));
      resp_->send([self](const ErrorCode &ec) {
        self->on_send_complete(ec);
      });
    }

    void on_chunk(std::shared_ptr<const std::vector<uint8_t>> chunk) {
      if (!chunk || chunk->empty()) {
        return;
      }
      if (mailbox_.push(std::move(chunk))) {
        auto next = mailbox_.take_next_or_idle();
        if (next && !next->empty()) {
          send_chunk(next);
        }
      }
    }

    void close_and_unsub() {
      mailbox_.close();
      std::shared_ptr<audio_subscription_t> sub_copy;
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
        send_chunk(next);
      }
    }

    void send_chunk(const std::shared_ptr<const std::vector<uint8_t>> &chunk) {
      if (!chunk || chunk->empty() || mailbox_.is_closed()) {
        return;
      }
      auto self = this->shared_from_this();
      std::lock_guard lg {write_mutex_};
      if (mailbox_.is_closed() || !resp_) {
        return;
      }
      resp_->write(reinterpret_cast<const char *>(chunk->data()), static_cast<std::streamsize>(chunk->size()));
      resp_->send([self](const ErrorCode &ec) {
        self->on_send_complete(ec);
      });
    }

    RespPtr resp_;
    unsubscribe_fn_t on_unsubscribe_;
    pcm_stream_mailbox_t mailbox_;
    std::mutex state_mutex_;
    std::shared_ptr<audio_subscription_t> sub_;
    std::mutex write_mutex_;
  };

  /**
   * @brief Async, non-blocking Simple-Web-Server handler for GET /sunbeam-webcam/audio.
   *        Header-templated so sunbeam_webcam_audio.cpp has no dependency on OpenSSL/Simple-Web-Server.
   */
  template<typename RespPtr, typename ErrorCode = std::error_code>
  void start_pcm_http_stream(
    RespPtr resp,
    const stream_params_t &params,
    std::function<void(RespPtr, int, std::string_view)> send_json_error
  ) {
    auto sender = std::make_shared<pcm_stream_sender_t<RespPtr, ErrorCode>>(
      resp,
      [](const std::shared_ptr<audio_subscription_t> &s) {
        unsubscribe(s);
      }
    );
    sender->reserve_for_headers();

    std::string err;
    std::shared_ptr<audio_subscription_t> sub;
    std::weak_ptr<pcm_stream_sender_t<RespPtr, ErrorCode>> weak_sender = sender;
    const open_status_t status = subscribe(
      params,
      [sender](std::shared_ptr<const std::vector<uint8_t>> chunk) {
        sender->on_chunk(std::move(chunk));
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

    const int active_rate = sub ? sub->sample_rate : clamp_sample_rate(params.sample_rate);
    const std::string active_source = sub ? sub->source_id : params.source_id;
    sender->set_subscription(std::move(sub));
    sender->start_headers(active_rate, active_source);
  }
}  // namespace sunbeam::webcam_audio
