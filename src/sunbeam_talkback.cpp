/**
 * @file src/sunbeam_talkback.cpp
 * @brief Low-latency Phone Mic -> PC Speaker PulseAudio talkback receiver for Sunbeam.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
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
#include "sunbeam_pulse_probe.h"
#include "sunbeam_talkback.h"

namespace sunbeam::talkback {
  namespace {
    struct talkback_state_t {
      std::mutex lifecycle_mutex;  ///< Serializes worker start/stop transitions without holding state mutex across join().
      std::mutex mutex;
      pcm_queue_t queue;
      std::atomic<bool> active {false};
      worker_state_t worker_state = worker_state_t::idle;
      int current_rate = DEFAULT_SAMPLE_RATE;
      int current_channels = 1;
      std::string active_sink;
      std::thread worker;
    };

    talkback_state_t &state() {
      static talkback_state_t instance;
      return instance;
    }

#ifdef __linux__
    std::string resolve_linux_playback_sink() {
      const auto snap = sunbeam::pulse_probe::query_sinks("Sunbeam Talkback Probe", 500);
      return choose_playback_sink(snap.default_sink, snap.sinks);
    }

    void playback_worker(int sample_rate, int channels) {
      auto &st = state();
      const std::string sink_name = resolve_linux_playback_sink();
      const pa_sample_spec ss {
        .format = PA_SAMPLE_S16LE,
        .rate = static_cast<uint32_t>(sample_rate),
        .channels = static_cast<uint8_t>(channels),
      };
      const uint32_t bytes_per_ms = static_cast<uint32_t>((sample_rate * channels * 2) / 1000);
      pa_buffer_attr ba {};
      ba.maxlength = static_cast<uint32_t>(-1);
      ba.tlength = std::max<uint32_t>(bytes_per_ms * 60, 1024);
      ba.prebuf = std::max<uint32_t>(bytes_per_ms * 20, 512);
      ba.minreq = static_cast<uint32_t>(-1);
      ba.fragsize = static_cast<uint32_t>(-1);

      int pa_err = 0;
      const char *sink_ptr = sink_name.empty() ? nullptr : sink_name.c_str();
      pa_simple *pa = pa_simple_new(
        nullptr,
        "Sunbeam Talkback",
        PA_STREAM_PLAYBACK,
        sink_ptr,
        "Phone Microphone",
        &ss,
        nullptr,
        &ba,
        &pa_err
      );
      if (!pa) {
        BOOST_LOG(warning) << "Sunbeam talkback: pa_simple_new failed on sink ["
                           << (sink_name.empty() ? "default" : sink_name) << "]: "
                           << pa_strerror(pa_err);
        st.active.store(false, std::memory_order_release);
        std::lock_guard lg {st.mutex};
        st.active_sink.clear();
        st.worker_state = worker_state_t::exited;
        return;
      }

      {
        std::lock_guard lg {st.mutex};
        st.active_sink = sink_name.empty() ? "default" : sink_name;
        st.worker_state = worker_state_t::running;
      }
      st.active.store(true, std::memory_order_release);
      BOOST_LOG(info) << "Sunbeam talkback: opened sink ["
                      << (sink_name.empty() ? "default" : sink_name)
                      << "] (" << sample_rate << "Hz " << channels << "ch)";

      std::vector<uint8_t> chunk;
      while (st.queue.pop_wait(std::chrono::milliseconds(IDLE_CLOSE_MS), chunk)) {
        if (chunk.empty()) {
          continue;
        }
        int write_err = 0;
        if (pa_simple_write(pa, chunk.data(), chunk.size(), &write_err) < 0) {
          BOOST_LOG(warning) << "Sunbeam talkback: pa_simple_write failed: " << pa_strerror(write_err);
          break;
        }
      }

      int flush_err = 0;
      (void) pa_simple_flush(pa, &flush_err);
      pa_simple_free(pa);
      st.active.store(false, std::memory_order_release);
      {
        std::lock_guard lg {st.mutex};
        st.active_sink.clear();
        st.worker_state = worker_state_t::exited;
      }
      BOOST_LOG(info) << "Sunbeam talkback: stopped";
    }
#endif

    void stop_worker_serialized(talkback_state_t &st) {
      std::thread to_join;
      {
        std::lock_guard lg {st.mutex};
        st.queue.signal_stop();
        if (st.worker.joinable()) {
          to_join = std::move(st.worker);
        }
      }
      if (to_join.joinable()) {
        if (to_join.get_id() == std::this_thread::get_id()) {
          to_join.detach();
        } else {
          to_join.join();
        }
      }
      st.active.store(false, std::memory_order_release);
      std::lock_guard lg {st.mutex};
      st.active_sink.clear();
      st.worker_state = worker_state_t::idle;
    }
  }  // namespace

  bool should_restart_worker(const worker_state_t state, const bool format_changed) {
    return format_changed || state == worker_state_t::idle || state == worker_state_t::exited;
  }

  int clamp_sample_rate(int rate) {
    return std::max(MIN_SAMPLE_RATE, std::min(MAX_SAMPLE_RATE, rate));
  }

  int clamp_channels(int channels) {
    return std::max(1, std::min(MAX_CHANNELS, channels));
  }

  bool is_sunshine_virtual_sink(std::string_view sink_name) {
    return sink_name.rfind("sink-sunshine", 0) == 0;
  }

  std::string choose_playback_sink(
    std::string_view default_sink,
    const std::vector<std::string> &available_sinks
  ) {
    if (!default_sink.empty() && !is_sunshine_virtual_sink(default_sink)) {
      return std::string(default_sink);
    }
    std::string fallback;
    for (const auto &sink : available_sinks) {
      if (sink.empty() || is_sunshine_virtual_sink(sink)) {
        continue;
      }
      if (sink.find("analog") != std::string::npos) {
        return sink;
      }
      if (fallback.empty()) {
        fallback = sink;
      }
    }
    return fallback;
  }

  std::size_t max_queue_bytes_for(int sample_rate, int channels) {
    const int rate = clamp_sample_rate(sample_rate);
    const int ch = clamp_channels(channels);
    return static_cast<std::size_t>((rate * ch * 2 * MAX_QUEUE_MS) / 1000);
  }

  bool validate_pcm_chunk(
    std::size_t size,
    int channels,
    std::string &out_err,
    int &out_http_status
  ) {
    const int ch = clamp_channels(channels);
    const std::size_t frame_bytes = static_cast<std::size_t>(ch * 2);
    if (size == 0) {
      out_err = "Empty PCM chunk";
      out_http_status = 400;
      return false;
    }
    if (size > MAX_CHUNK_BYTES) {
      out_err = "PCM chunk exceeds max size";
      out_http_status = 400;
      return false;
    }
    if ((size % frame_bytes) != 0) {
      out_err = "PCM chunk size must be aligned to 16-bit frame size";
      out_http_status = 400;
      return false;
    }
    return true;
  }

  pcm_queue_t::pcm_queue_t(std::size_t max_bytes):
      max_bytes_(std::max<std::size_t>(max_bytes, 1024)) {}

  void pcm_queue_t::set_max_bytes(std::size_t max_bytes) {
    std::lock_guard lg {mutex_};
    max_bytes_ = std::max<std::size_t>(max_bytes, 1024);
    while (!chunks_.empty() && queued_bytes_ > max_bytes_) {
      queued_bytes_ -= chunks_.front().size();
      chunks_.pop_front();
      ++dropped_chunks_;
    }
  }

  void pcm_queue_t::push(std::vector<uint8_t> chunk) {
    if (chunk.empty()) {
      return;
    }
    std::lock_guard lg {mutex_};
    if (stopping_) {
      return;
    }
    queued_bytes_ += chunk.size();
    chunks_.push_back(std::move(chunk));
    while (chunks_.size() > 1 && queued_bytes_ > max_bytes_) {
      queued_bytes_ -= chunks_.front().size();
      chunks_.pop_front();
      ++dropped_chunks_;
    }
    cv_.notify_one();
  }

  bool pcm_queue_t::pop_wait(std::chrono::milliseconds timeout, std::vector<uint8_t> &out) {
    std::unique_lock lk {mutex_};
    const bool ready = cv_.wait_for(lk, timeout, [&]() {
      return stopping_ || !chunks_.empty();
    });
    if (!ready || stopping_ || chunks_.empty()) {
      out.clear();
      return false;
    }
    out = std::move(chunks_.front());
    chunks_.pop_front();
    queued_bytes_ -= out.size();
    return true;
  }

  void pcm_queue_t::clear() {
    std::lock_guard lg {mutex_};
    chunks_.clear();
    queued_bytes_ = 0;
  }

  void pcm_queue_t::signal_stop() {
    std::lock_guard lg {mutex_};
    stopping_ = true;
    chunks_.clear();
    queued_bytes_ = 0;
    cv_.notify_all();
  }

  void pcm_queue_t::reset_stop() {
    std::lock_guard lg {mutex_};
    stopping_ = false;
  }

  std::size_t pcm_queue_t::queued_bytes() const {
    std::lock_guard lg {mutex_};
    return queued_bytes_;
  }

  std::size_t pcm_queue_t::dropped_chunks() const {
    std::lock_guard lg {mutex_};
    return dropped_chunks_;
  }

  bool is_supported() {
#ifdef __linux__
    return true;
#else
    return false;
#endif
  }

  bool push_pcm(
    const uint8_t *data,
    std::size_t size,
    int sample_rate,
    int channels,
    std::string &out_err,
    int &out_http_status
  ) {
    out_err.clear();
    out_http_status = 200;
#ifndef __linux__
    (void) data;
    (void) size;
    (void) sample_rate;
    (void) channels;
    out_err = "Talkback audio is currently supported on Linux hosts";
    out_http_status = 501;
    return false;
#else
    const int rate = clamp_sample_rate(sample_rate);
    const int ch = clamp_channels(channels);
    if (!validate_pcm_chunk(size, ch, out_err, out_http_status)) {
      return false;
    }
    if (!data) {
      out_err = "Null PCM buffer";
      out_http_status = 400;
      return false;
    }

    auto &st = state();
    std::vector<uint8_t> copy(data, data + size);

    // Fast path: enqueue directly when the worker is already starting or running with matching format.
    {
      std::lock_guard lg {st.mutex};
      const bool format_changed = (st.current_rate != rate || st.current_channels != ch);
      if (!should_restart_worker(st.worker_state, format_changed) && st.worker.joinable()) {
        st.queue.push(std::move(copy));
        return true;
      }
    }

    // Slow path: serialize lifecycle transition (join any exited/reconfigured worker outside st.mutex).
    std::lock_guard life_lg {st.lifecycle_mutex};
    bool need_restart = false;
    {
      std::lock_guard lg {st.mutex};
      const bool format_changed = (st.current_rate != rate || st.current_channels != ch);
      need_restart = should_restart_worker(st.worker_state, format_changed) || !st.worker.joinable();
      if (!need_restart) {
        st.queue.push(std::move(copy));
        return true;
      }
    }

    stop_worker_serialized(st);

    {
      std::lock_guard lg {st.mutex};
      st.current_rate = rate;
      st.current_channels = ch;
      st.worker_state = worker_state_t::starting;
      st.queue.reset_stop();
      st.queue.set_max_bytes(max_queue_bytes_for(rate, ch));
      st.queue.push(std::move(copy));
      st.worker = std::thread([rate, ch]() {
        playback_worker(rate, ch);
      });
    }
    return true;
#endif
  }

  void stop() {
    auto &st = state();
    std::lock_guard life_lg {st.lifecycle_mutex};
    stop_worker_serialized(st);
  }

  std::string status_json() {
    auto &st = state();
    std::string sink;
    {
      std::lock_guard lg {st.mutex};
      sink = st.active_sink;
    }
    nlohmann::json doc = {
      {"supported", is_supported()},
      {"active", st.active.load(std::memory_order_acquire)},
      {"sink", sink},
    };
    return doc.dump();
  }
}  // namespace sunbeam::talkback
