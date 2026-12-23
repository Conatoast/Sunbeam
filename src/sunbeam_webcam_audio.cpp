/**
 * @file src/sunbeam_webcam_audio.cpp
 * @brief Lazy, refcounted Linux PipeWire/PulseAudio webcam microphone capture and PCM streaming.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
  #include <pulse/error.h>
  #include <pulse/pulseaudio.h>
  #include <pulse/simple.h>
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_webcam.h"
#include "sunbeam_webcam_audio.h"

namespace sunbeam::webcam_audio {
  namespace {
    bool contains_case_insensitive(std::string_view haystack, std::string_view needle) {
      if (needle.empty() || haystack.size() < needle.size()) {
        return false;
      }
      auto it = std::search(
        haystack.begin(),
        haystack.end(),
        needle.begin(),
        needle.end(),
        [](unsigned char a, unsigned char b) {
          return std::tolower(a) == std::tolower(b);
        }
      );
      return it != haystack.end();
    }

    struct subscriber_entry_t {
      uint64_t id = 0;
      std::function<void(std::shared_ptr<const std::vector<uint8_t>>)> on_chunk;
      std::function<void()> on_closed;
    };

    struct capture_state_t {
      std::mutex mutex;
      uint64_t next_sub_id = 1;
      std::vector<subscriber_entry_t> subscribers;
      std::string active_source;
      int active_rate = DEFAULT_SAMPLE_RATE;
      std::atomic<bool> stop_requested {false};
      std::atomic<bool> running {false};
      std::thread worker;
    };

    capture_state_t &state() {
      static capture_state_t instance;
      return instance;
    }

#ifdef __linux__
    struct source_query_result_t {
      std::string default_source;
      std::vector<audio_source_info_t> sources;
      bool server_done = false;
      bool sources_done = false;
    };

    void on_server_info(pa_context *, const pa_server_info *srv_info, void *userdata) {
      auto *res = static_cast<source_query_result_t *>(userdata);
      if (srv_info && srv_info->default_source_name) {
        res->default_source = srv_info->default_source_name;
      }
      res->server_done = true;
    }

    void on_source_info(pa_context *, const pa_source_info *src_info, int eol, void *userdata) {
      auto *res = static_cast<source_query_result_t *>(userdata);
      if (eol > 0) {
        res->sources_done = true;
        return;
      }
      if (!src_info || !src_info->name) {
        return;
      }
      if (src_info->monitor_of_sink != PA_INVALID_INDEX || is_monitor_source(src_info->name)) {
        return;
      }
      audio_source_info_t entry;
      entry.id = src_info->name;
      entry.name = (src_info->description && src_info->description[0] != '\0')
                     ? src_info->description
                     : src_info->name;
      entry.is_usb = is_usb_audio_source(entry.id, entry.name);
      res->sources.push_back(std::move(entry));
    }

    std::vector<audio_source_info_t> query_linux_sources(std::string &out_default_source) {
      out_default_source.clear();
      pa_mainloop *ml = pa_mainloop_new();
      if (!ml) {
        return {};
      }
      pa_mainloop_api *api = pa_mainloop_get_api(ml);
      pa_context *ctx = pa_context_new(api, "Sunbeam Webcam Audio Probe");
      if (!ctx) {
        pa_mainloop_free(ml);
        return {};
      }

      source_query_result_t res;
      bool failed = false;
      if (pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        failed = true;
      }

      bool queries_started = false;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
      while (!failed && std::chrono::steady_clock::now() < deadline) {
        int ret = 0;
        if (pa_mainloop_iterate(ml, 0, &ret) < 0) {
          break;
        }
        const pa_context_state_t st = pa_context_get_state(ctx);
        if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
          break;
        }
        if (st == PA_CONTEXT_READY && !queries_started) {
          queries_started = true;
          if (pa_operation *op = pa_context_get_server_info(ctx, on_server_info, &res)) {
            pa_operation_unref(op);
          } else {
            res.server_done = true;
          }
          if (pa_operation *op = pa_context_get_source_info_list(ctx, on_source_info, &res)) {
            pa_operation_unref(op);
          } else {
            res.sources_done = true;
          }
        }
        if (res.server_done && res.sources_done) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }

      pa_context_disconnect(ctx);
      pa_context_unref(ctx);
      pa_mainloop_free(ml);
      out_default_source = res.default_source;
      return res.sources;
    }

    void capture_worker(std::string source_id, int sample_rate) {
      auto &st = state();
      const std::size_t chunk_bytes = chunk_bytes_for(sample_rate);
      const pa_sample_spec ss {
        .format = PA_SAMPLE_S16LE,
        .rate = static_cast<uint32_t>(sample_rate),
        .channels = 1,
      };
      pa_buffer_attr ba {};
      ba.maxlength = static_cast<uint32_t>(chunk_bytes * 4);
      ba.tlength = static_cast<uint32_t>(-1);
      ba.prebuf = static_cast<uint32_t>(-1);
      ba.minreq = static_cast<uint32_t>(-1);
      ba.fragsize = static_cast<uint32_t>(chunk_bytes);

      int pa_err = 0;
      const char *source_ptr = source_id.empty() ? nullptr : source_id.c_str();
      pa_simple *pa = pa_simple_new(
        nullptr,
        "Sunbeam Webcam Mic",
        PA_STREAM_RECORD,
        source_ptr,
        "Webcam Microphone",
        &ss,
        nullptr,
        &ba,
        &pa_err
      );
      if (!pa) {
        BOOST_LOG(warning) << "Sunbeam webcam audio: pa_simple_new failed on source ["
                           << (source_id.empty() ? "default" : source_id) << "]: "
                           << pa_strerror(pa_err);
        std::vector<std::function<void()>> close_cbs;
        {
          std::lock_guard lg {st.mutex};
          st.running.store(false, std::memory_order_release);
          if (!st.stop_requested.load(std::memory_order_acquire)) {
            for (auto &sub : st.subscribers) {
              if (sub.on_closed) {
                close_cbs.push_back(std::move(sub.on_closed));
              }
            }
            st.subscribers.clear();
            st.active_source.clear();
          }
        }
        for (const auto &cb : close_cbs) {
          cb();
        }
        return;
      }

      BOOST_LOG(info) << "Sunbeam webcam audio: capturing ["
                      << (source_id.empty() ? "default" : source_id)
                      << "] (" << sample_rate << "Hz mono s16le, " << chunk_bytes << " B/chunk)";

      while (!st.stop_requested.load(std::memory_order_acquire)) {
        auto chunk = std::make_shared<std::vector<uint8_t>>(chunk_bytes);
        int read_err = 0;
        if (pa_simple_read(pa, chunk->data(), chunk->size(), &read_err) < 0) {
          BOOST_LOG(warning) << "Sunbeam webcam audio: pa_simple_read failed: " << pa_strerror(read_err);
          break;
        }
        if (st.stop_requested.load(std::memory_order_acquire)) {
          break;
        }

        std::vector<std::function<void(std::shared_ptr<const std::vector<uint8_t>>)>> callbacks;
        {
          std::lock_guard lg {st.mutex};
          callbacks.reserve(st.subscribers.size());
          for (const auto &sub : st.subscribers) {
            if (sub.on_chunk) {
              callbacks.push_back(sub.on_chunk);
            }
          }
        }
        if (callbacks.empty()) {
          break;
        }
        for (const auto &cb : callbacks) {
          cb(chunk);
        }
      }

      pa_simple_free(pa);
      std::vector<std::function<void()>> close_cbs;
      {
        std::lock_guard lg {st.mutex};
        st.running.store(false, std::memory_order_release);
        if (!st.stop_requested.load(std::memory_order_acquire)) {
          for (auto &sub : st.subscribers) {
            if (sub.on_closed) {
              close_cbs.push_back(std::move(sub.on_closed));
            }
          }
          st.subscribers.clear();
          st.active_source.clear();
        }
      }
      BOOST_LOG(info) << "Sunbeam webcam audio: stopped capture";
      for (const auto &cb : close_cbs) {
        cb();
      }
    }

    void stop_worker_locked(capture_state_t &st) {
      st.stop_requested.store(true, std::memory_order_release);
      if (st.worker.joinable()) {
        std::thread t = std::move(st.worker);
        if (t.get_id() == std::this_thread::get_id()) {
          t.detach();
        } else {
          st.mutex.unlock();
          t.join();
          st.mutex.lock();
        }
      }
      st.running.store(false, std::memory_order_release);
      st.active_source.clear();
    }
#endif
  }  // namespace

  int clamp_sample_rate(int rate) {
    return std::max(MIN_SAMPLE_RATE, std::min(MAX_SAMPLE_RATE, rate));
  }

  std::size_t chunk_bytes_for(int rate) {
    const int clamped = clamp_sample_rate(rate);
    const std::size_t bytes = static_cast<std::size_t>((clamped * 2 * CHUNK_MS) / 1000);
    return bytes & ~static_cast<std::size_t>(1);
  }

  bool is_monitor_source(std::string_view name) {
    constexpr std::string_view kSuffix = ".monitor";
    return name.size() >= kSuffix.size() && name.substr(name.size() - kSuffix.size()) == kSuffix;
  }

  bool is_usb_audio_source(std::string_view id, std::string_view description) {
    return contains_case_insensitive(id, "usb")
           || contains_case_insensitive(description, "usb")
           || contains_case_insensitive(description, "webcam")
           || contains_case_insensitive(description, "camera");
  }

  std::string choose_audio_source(
    std::string_view requested_id,
    std::string_view default_source,
    const std::vector<audio_source_info_t> &sources
  ) {
    if (!requested_id.empty()) {
      for (const auto &src : sources) {
        if (src.id == requested_id && !is_monitor_source(src.id)) {
          return src.id;
        }
      }
    }
    for (const auto &src : sources) {
      if (src.is_usb && !src.id.empty() && !is_monitor_source(src.id)) {
        return src.id;
      }
    }
    if (!default_source.empty() && !is_monitor_source(default_source)) {
      return std::string(default_source);
    }
    for (const auto &src : sources) {
      if (!src.id.empty() && !is_monitor_source(src.id)) {
        return src.id;
      }
    }
    return {};
  }

  stream_params_t parse_stream_params(
    const std::string &requested_source,
    std::string_view rate_arg
  ) {
    stream_params_t out;
    out.source_id = requested_source;
    out.sample_rate = DEFAULT_SAMPLE_RATE;
    if (!rate_arg.empty()) {
      try {
        out.sample_rate = clamp_sample_rate(std::stoi(std::string(rate_arg)));
      } catch (...) {
        out.sample_rate = DEFAULT_SAMPLE_RATE;
      }
    }
    return out;
  }

  std::string audio_sources_to_json(
    bool supported,
    bool enabled,
    int active_listeners,
    std::string_view default_source,
    const std::vector<audio_source_info_t> &sources
  ) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &src : sources) {
      arr.push_back({
        {"id", src.id},
        {"name", src.name},
        {"usb", src.is_usb},
      });
    }
    nlohmann::json doc = {
      {"supported", supported},
      {"enabled", enabled},
      {"activeListeners", active_listeners},
      {"defaultSource", default_source},
      {"sources", std::move(arr)},
    };
    return doc.dump();
  }

  int http_status_for(open_status_t status) {
    switch (status) {
      case open_status_t::ok:
        return 200;
      case open_status_t::unsupported:
        return 501;
      case open_status_t::disabled:
        return 403;
      case open_status_t::not_found:
        return 404;
      case open_status_t::error:
      default:
        return 500;
    }
  }

  pcm_stream_mailbox_t::pcm_stream_mailbox_t(std::size_t max_chunks):
      max_chunks_(std::max<std::size_t>(1, max_chunks)) {}

  bool pcm_stream_mailbox_t::reserve_for_headers() {
    std::lock_guard lg {mutex_};
    if (closed_) {
      return false;
    }
    sending_ = true;
    return true;
  }

  bool pcm_stream_mailbox_t::push(std::shared_ptr<const std::vector<uint8_t>> chunk) {
    std::lock_guard lg {mutex_};
    if (closed_ || !chunk || chunk->empty()) {
      return false;
    }
    while (queue_.size() >= max_chunks_) {
      queue_.pop_front();
      ++dropped_;
    }
    queue_.push_back(std::move(chunk));
    if (!sending_) {
      sending_ = true;
      return true;
    }
    return false;
  }

  std::shared_ptr<const std::vector<uint8_t>> pcm_stream_mailbox_t::take_next_or_idle() {
    std::lock_guard lg {mutex_};
    if (closed_ || queue_.empty()) {
      sending_ = false;
      return nullptr;
    }
    auto next = std::move(queue_.front());
    queue_.pop_front();
    sending_ = true;
    return next;
  }

  void pcm_stream_mailbox_t::close() {
    std::lock_guard lg {mutex_};
    closed_ = true;
    sending_ = false;
    queue_.clear();
  }

  bool pcm_stream_mailbox_t::is_closed() const {
    std::lock_guard lg {mutex_};
    return closed_;
  }

  bool pcm_stream_mailbox_t::is_sending() const {
    std::lock_guard lg {mutex_};
    return sending_;
  }

  std::size_t pcm_stream_mailbox_t::dropped_count() const {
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

  std::vector<audio_source_info_t> list_audio_sources(std::string &out_default_source) {
#ifdef __linux__
    return query_linux_sources(out_default_source);
#else
    out_default_source.clear();
    return {};
#endif
  }

  std::string list_audio_sources_json() {
    const auto cfg = sunbeam::webcam::get_config();
    std::string default_src;
    const auto sources = list_audio_sources(default_src);
    const std::string chosen = choose_audio_source("", default_src, sources);
    int listeners = 0;
    {
      std::lock_guard lg {state().mutex};
      listeners = static_cast<int>(state().subscribers.size());
    }
    return audio_sources_to_json(is_supported(), cfg.enabled, listeners, chosen, sources);
  }

  open_status_t subscribe(
    const stream_params_t &params,
    std::function<void(std::shared_ptr<const std::vector<uint8_t>>)> on_chunk,
    std::shared_ptr<audio_subscription_t> &out_sub,
    std::string &out_err,
    std::function<void()> on_closed
  ) {
#ifndef __linux__
    (void) params;
    (void) on_chunk;
    (void) out_sub;
    (void) on_closed;
    out_err = "Webcam microphone streaming is only supported on Linux hosts";
    return open_status_t::unsupported;
#else
    if (!sunbeam::webcam::get_config().enabled) {
      out_err = "Host webcam access is disabled in Sunbeam settings";
      return open_status_t::disabled;
    }

    std::string default_src;
    const auto sources = query_linux_sources(default_src);
    const std::string chosen = choose_audio_source(params.source_id, default_src, sources);
    if (chosen.empty() && sources.empty()) {
      out_err = "No microphone capture sources detected on host";
      return open_status_t::not_found;
    }

    const int rate = clamp_sample_rate(params.sample_rate);
    auto &st = state();
    std::lock_guard lg {st.mutex};

    const bool need_restart = !st.running.load(std::memory_order_acquire)
                              || st.subscribers.empty()
                              || st.active_source != chosen
                              || st.active_rate != rate;
    if (need_restart && st.worker.joinable()) {
      stop_worker_locked(st);
    }

    const uint64_t id = st.next_sub_id++;
    st.subscribers.push_back(subscriber_entry_t {id, std::move(on_chunk), std::move(on_closed)});
    st.active_source = chosen;
    st.active_rate = rate;

    if (need_restart) {
      st.stop_requested.store(false, std::memory_order_release);
      st.running.store(true, std::memory_order_release);
      st.worker = std::thread(capture_worker, chosen, rate);
    }

    auto sub = std::make_shared<audio_subscription_t>();
    sub->id = id;
    sub->source_id = chosen;
    sub->sample_rate = rate;
    out_sub = std::move(sub);
    return open_status_t::ok;
#endif
  }

  void unsubscribe(const std::shared_ptr<audio_subscription_t> &sub) {
    if (!sub) {
      return;
    }
    auto &st = state();
    std::lock_guard lg {st.mutex};
    auto &subs = st.subscribers;
    subs.erase(
      std::remove_if(subs.begin(), subs.end(), [&](const subscriber_entry_t &e) {
        return e.id == sub->id;
      }),
      subs.end()
    );
#ifdef __linux__
    if (subs.empty() && st.worker.joinable()) {
      stop_worker_locked(st);
    }
#endif
  }
}  // namespace sunbeam::webcam_audio
