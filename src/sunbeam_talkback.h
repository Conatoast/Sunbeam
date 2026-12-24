/**
 * @file src/sunbeam_talkback.h
 * @brief Low-latency Phone Mic -> PC Speaker PulseAudio talkback receiver for Sunbeam.
 */
#pragma once

// standard includes
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace sunbeam::talkback {
  constexpr int MIN_SAMPLE_RATE = 8000;
  constexpr int MAX_SAMPLE_RATE = 48000;
  constexpr int DEFAULT_SAMPLE_RATE = 24000;
  constexpr int MAX_CHANNELS = 2;
  constexpr std::size_t MAX_CHUNK_BYTES = 65536;
  constexpr int MAX_QUEUE_MS = 250;
  constexpr int IDLE_CLOSE_MS = 750;

  /**
   * @brief Explicit playback worker lifecycle state (prevents killing a starting worker on chunk #2).
   */
  enum class worker_state_t {
    idle,
    starting,
    running,
    exited,
  };

  /**
   * @brief Pure policy helper: returns true when push_pcm() must join/spawn a fresh playback worker.
   */
  bool should_restart_worker(worker_state_t state, bool format_changed);

  /**
   * @brief Pure helpers (unit-testable without PulseAudio).
   */
  int clamp_sample_rate(int rate);
  int clamp_channels(int channels);
  bool is_sunshine_virtual_sink(std::string_view sink_name);
  std::string choose_playback_sink(
    std::string_view default_sink,
    const std::vector<std::string> &available_sinks
  );
  std::size_t max_queue_bytes_for(int sample_rate, int channels);
  bool validate_pcm_chunk(
    std::size_t size,
    int channels,
    std::string &out_err,
    int &out_http_status
  );

  /**
   * @brief Bounded byte-size PCM queue that drops oldest chunks when full so
   *        talkback latency stays tight instead of drifting upward.
   */
  class pcm_queue_t {
  public:
    explicit pcm_queue_t(std::size_t max_bytes = 24000);

    void set_max_bytes(std::size_t max_bytes);
    void push(std::vector<uint8_t> chunk);
    bool pop_wait(std::chrono::milliseconds timeout, std::vector<uint8_t> &out);
    void clear();
    void signal_stop();
    void reset_stop();

    std::size_t queued_bytes() const;
    std::size_t dropped_chunks() const;

  private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::vector<uint8_t>> chunks_;
    std::size_t max_bytes_ = 24000;
    std::size_t queued_bytes_ = 0;
    std::size_t dropped_chunks_ = 0;
    bool stopping_ = false;
  };

  /**
   * @brief Host support query (true on Linux PulseAudio/PipeWire hosts).
   */
  bool is_supported();

  /**
   * @brief Enqueue a signed 16-bit LE PCM chunk for non-blocking playback on the
   *        PC's physical output sink. Lazily starts the playback worker thread.
   */
  bool push_pcm(
    const uint8_t *data,
    std::size_t size,
    int sample_rate,
    int channels,
    std::string &out_err,
    int &out_http_status
  );

  /**
   * @brief Immediately clear queued audio, close the PulseAudio stream, and stop the worker.
   */
  void stop();

  /**
   * @brief Serialize GET /sunbeam-talkback/status JSON.
   */
  std::string status_json();
}  // namespace sunbeam::talkback
