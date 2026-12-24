/**
 * @file src/sunbeam_grace_timer.h
 * @brief Reusable RAII thread-safe one-shot grace-period timer.
 */
#pragma once

// standard includes
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

namespace sunbeam {
  /**
   * @brief Thread-safe, RAII, cancelable one-shot timer with lazy worker thread creation.
   *
   * Callbacks always execute outside the timer's internal mutex, so calling cancel(),
   * is_armed(), or schedule() from within the expiration callback is safe and deadlock-free.
   * Destruction cleanly cancels any pending expiration and joins the worker thread.
   */
  class grace_timer_t {
  public:
    grace_timer_t() = default;
    ~grace_timer_t();

    grace_timer_t(const grace_timer_t &) = delete;
    grace_timer_t &operator=(const grace_timer_t &) = delete;
    grace_timer_t(grace_timer_t &&) = delete;
    grace_timer_t &operator=(grace_timer_t &&) = delete;

    /**
     * @brief Arm (or re-arm) the timer to invoke on_expire after delay.
     *
     * Any previously scheduled expiration is superseded. Accepts any coarser duration
     * implicitly convertible to std::chrono::milliseconds (including std::chrono::seconds).
     */
    void schedule(std::chrono::milliseconds delay, std::function<void()> on_expire);

    /**
     * @brief Cancel any pending expiration without stopping the worker thread.
     */
    void cancel();

    /**
     * @brief Return true if a timer expiration is currently pending.
     */
    bool is_armed() const;

    /**
     * @brief Cancel any pending expiration and join the worker thread if running.
     *
     * Safe to call multiple times or when never scheduled. Do not call while holding
     * a mutex that the expiration callback may acquire.
     */
    void stop();

  private:
    void worker_loop();

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool armed_ = false;
    bool stop_requested_ = false;
    std::uint64_t generation_ = 0;
    std::chrono::steady_clock::time_point deadline_ {};
    std::function<void()> on_expire_;
    std::thread worker_;
  };
}  // namespace sunbeam
