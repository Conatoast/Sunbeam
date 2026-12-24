/**
 * @file src/sunbeam_grace_timer.cpp
 * @brief Reusable RAII thread-safe one-shot grace-period timer.
 */

// local includes
#include "sunbeam_grace_timer.h"

// standard includes
#include <algorithm>
#include <utility>

namespace sunbeam {
  grace_timer_t::~grace_timer_t() {
    stop();
  }

  void grace_timer_t::schedule(std::chrono::milliseconds delay, std::function<void()> on_expire) {
    const auto clamped_delay = std::max(std::chrono::milliseconds::zero(), delay);
    const auto target_deadline = std::chrono::steady_clock::now() + clamped_delay;

    std::lock_guard lg {mutex_};
    stop_requested_ = false;
    armed_ = true;
    ++generation_;
    deadline_ = target_deadline;
    on_expire_ = std::move(on_expire);
    if (!worker_.joinable()) {
      worker_ = std::thread(&grace_timer_t::worker_loop, this);
    }
    cv_.notify_all();
  }

  void grace_timer_t::cancel() {
    std::lock_guard lg {mutex_};
    if (!armed_) {
      return;
    }
    armed_ = false;
    ++generation_;
    on_expire_ = nullptr;
    cv_.notify_all();
  }

  bool grace_timer_t::is_armed() const {
    std::lock_guard lg {mutex_};
    return armed_;
  }

  void grace_timer_t::stop() {
    std::thread to_join;
    {
      std::lock_guard lg {mutex_};
      stop_requested_ = true;
      armed_ = false;
      ++generation_;
      on_expire_ = nullptr;
      cv_.notify_all();
      if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
        to_join = std::move(worker_);
      }
    }
    if (to_join.joinable()) {
      to_join.join();
    }
  }

  void grace_timer_t::worker_loop() {
    while (true) {
      std::function<void()> cb;
      {
        std::unique_lock lk {mutex_};
        cv_.wait(lk, [this]() {
          return stop_requested_ || armed_;
        });
        if (stop_requested_) {
          return;
        }

        const auto gen = generation_;
        const auto deadline = deadline_;
        const bool interrupted = cv_.wait_until(lk, deadline, [this, gen]() {
          return stop_requested_ || !armed_ || generation_ != gen;
        });
        if (stop_requested_) {
          return;
        }
        if (interrupted || !armed_ || generation_ != gen) {
          continue;
        }

        armed_ = false;
        cb = std::move(on_expire_);
        on_expire_ = nullptr;
      }

      if (cb) {
        cb();
      }
    }
  }
}  // namespace sunbeam
