/**
 * @file src/sunbeam_async_http_stream.h
 * @brief Shared cycle-free async HTTP stream sender template for Sunbeam media endpoints
 *        (MJPEG webcam video and raw PCM microphone audio over Simple-Web-Server).
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace sunbeam::media {
  /**
   * @brief Cycle-free async HTTP chunk/frame sender backed by a pluggable mailbox and payload writer.
   *        Owned via shared_ptr by in-flight Response::send() callbacks and cleanly broken on close/error.
   */
  template<typename RespPtr, typename Subscription, typename Mailbox, typename ErrorCode = std::error_code>
  class async_http_stream_sender_t:
      public std::enable_shared_from_this<async_http_stream_sender_t<RespPtr, Subscription, Mailbox, ErrorCode>> {
  public:
    using unsubscribe_fn_t = std::function<void(const std::shared_ptr<Subscription> &)>;
    using payload_writer_fn_t = std::function<void(const RespPtr &, const std::shared_ptr<const std::vector<uint8_t>> &)>;

    async_http_stream_sender_t(
      RespPtr resp,
      unsubscribe_fn_t on_unsubscribe,
      payload_writer_fn_t write_payload
    ):
        resp_(std::move(resp)),
        on_unsubscribe_(std::move(on_unsubscribe)),
        write_payload_(std::move(write_payload)) {}

    void reserve_for_headers() {
      mailbox_.reserve_for_headers();
    }

    void set_subscription(std::shared_ptr<Subscription> sub) {
      std::lock_guard lg {state_mutex_};
      sub_ = std::move(sub);
    }

    void start_headers_raw(const std::string &header) {
      auto self = this->shared_from_this();
      std::lock_guard lg {write_mutex_};
      if (mailbox_.is_closed() || !resp_) {
        return;
      }
      resp_->close_connection_after_response = true;
      resp_->write(header.data(), static_cast<std::streamsize>(header.size()));
      resp_->send([self](const ErrorCode &ec) {
        self->on_send_complete(ec);
      });
    }

    void push_payload(std::shared_ptr<const std::vector<uint8_t>> payload) {
      if (!payload || payload->empty()) {
        return;
      }
      if (mailbox_.push(std::move(payload))) {
        auto next = mailbox_.take_next_or_idle();
        if (next && !next->empty()) {
          send_payload(next);
        }
      }
    }

    void close_and_unsub() {
      mailbox_.close();
      std::shared_ptr<Subscription> sub_copy;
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
        send_payload(next);
      } else if (next) {
        // Header sentinel popped; drain once more in case a real payload raced in.
        auto after = mailbox_.take_next_or_idle();
        if (after && !after->empty()) {
          send_payload(after);
        }
      }
    }

    void send_payload(const std::shared_ptr<const std::vector<uint8_t>> &payload) {
      if (!payload || payload->empty() || mailbox_.is_closed()) {
        return;
      }
      auto self = this->shared_from_this();
      std::lock_guard lg {write_mutex_};
      if (mailbox_.is_closed() || !resp_) {
        return;
      }
      write_payload_(resp_, payload);
      resp_->send([self](const ErrorCode &ec) {
        self->on_send_complete(ec);
      });
    }

    RespPtr resp_;
    unsubscribe_fn_t on_unsubscribe_;
    payload_writer_fn_t write_payload_;
    Mailbox mailbox_;
    std::mutex state_mutex_;
    std::shared_ptr<Subscription> sub_;
    std::mutex write_mutex_;
  };
}  // namespace sunbeam::media
