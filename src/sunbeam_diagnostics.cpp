/**
 * @file src/sunbeam_diagnostics.cpp
 * @brief Definitions for ephemeral auto-expiring runtime diagnostics state.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

// local includes
#include "logging.h"
#include "sunbeam_diagnostics.h"

namespace sunbeam::diagnostics {
  namespace {
    struct runtime_state_t {
      std::mutex mutex;
      bool text_input_logging = false;
      bool has_expiry = false;
      std::chrono::steady_clock::time_point expires_at {};
      std::atomic<bool> fast_text_input_logging {false};
#ifdef SUNSHINE_TESTS
      testing::clock_fn clock_override = nullptr;
#endif
    };

    runtime_state_t &rt() {
      static runtime_state_t instance;
      return instance;
    }

    std::chrono::steady_clock::time_point now_tp(const runtime_state_t &st) {
#ifdef SUNSHINE_TESTS
      if (st.clock_override) {
        return st.clock_override();
      }
#endif
      (void) st;
      return std::chrono::steady_clock::now();
    }

    void refresh_expiry_locked(runtime_state_t &st, const std::chrono::steady_clock::time_point now) {
      if (st.text_input_logging && st.has_expiry && now >= st.expires_at) {
        st.text_input_logging = false;
        st.has_expiry = false;
        st.expires_at = {};
        st.fast_text_input_logging.store(false, std::memory_order_release);
        BOOST_LOG(info) << "Sunbeam diagnostics: textInputLogging auto-disabled (timeout expired)";
      }
    }
  }  // namespace

  bool text_input_enabled() {
    auto &st = rt();
    if (!st.fast_text_input_logging.load(std::memory_order_acquire)) {
      return false;
    }
    std::lock_guard lg {st.mutex};
    refresh_expiry_locked(st, now_tp(st));
    return st.text_input_logging;
  }

  state_t get_state() {
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    const auto now = now_tp(st);
    refresh_expiry_locked(st, now);
    state_t out;
    out.text_input_logging = st.text_input_logging;
    if (st.text_input_logging && st.has_expiry) {
      const auto rem = std::chrono::duration_cast<std::chrono::seconds>(st.expires_at - now).count();
      out.remaining_seconds = static_cast<int>(std::max<long long>(0, rem));
    }
    return out;
  }

  void set_text_input(const bool enabled, const int timeout_minutes) {
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    const auto now = now_tp(st);
    if (!enabled) {
      st.text_input_logging = false;
      st.has_expiry = false;
      st.expires_at = {};
      st.fast_text_input_logging.store(false, std::memory_order_release);
      BOOST_LOG(info) << "Sunbeam diagnostics: textInputLogging=OFF";
      return;
    }

    const int eff_minutes = timeout_minutes < 0
      ? DEFAULT_TIMEOUT_MINUTES
      : std::clamp(timeout_minutes, 0, MAX_TIMEOUT_MINUTES);

    st.text_input_logging = true;
    if (eff_minutes > 0) {
      st.has_expiry = true;
      st.expires_at = now + std::chrono::minutes(eff_minutes);
      st.fast_text_input_logging.store(true, std::memory_order_release);
      BOOST_LOG(info) << "Sunbeam diagnostics: textInputLogging=ON (auto-off in " << eff_minutes << "m)";
    } else {
      st.has_expiry = false;
      st.expires_at = {};
      st.fast_text_input_logging.store(true, std::memory_order_release);
      BOOST_LOG(info) << "Sunbeam diagnostics: textInputLogging=ON (until restart)";
    }
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_clock(clock_fn fn) {
      auto &st = rt();
      std::lock_guard lg {st.mutex};
      st.clock_override = fn;
    }

    void reset() {
      auto &st = rt();
      std::lock_guard lg {st.mutex};
      st.text_input_logging = false;
      st.has_expiry = false;
      st.expires_at = {};
      st.fast_text_input_logging.store(false, std::memory_order_release);
      st.clock_override = nullptr;
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::diagnostics
