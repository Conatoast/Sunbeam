/**
 * @file src/sunbeam_diagnostics.h
 * @brief Ephemeral auto-expiring runtime diagnostics state (separate from persisted host settings).
 */
#pragma once

// standard includes
#include <chrono>

namespace sunbeam::diagnostics {
  constexpr int DEFAULT_TIMEOUT_MINUTES = 15;
  constexpr int MAX_TIMEOUT_MINUTES = 120;

  struct state_t {
    bool text_input_logging = false;
    int remaining_seconds = 0;  ///< 0 when disabled or when set with timeout=0 (until restart)
  };

  /**
   * @brief Fast lock-free/low-overhead check for whether host text-input diagnostics should log at info level.
   */
  bool text_input_enabled();

  /**
   * @brief Return the current diagnostics snapshot with auto-expiry applied.
   */
  state_t get_state();

  /**
   * @brief Enable or disable runtime text-input diagnostics.
   *        timeout_minutes < 0 uses DEFAULT_TIMEOUT_MINUTES; 0 disables auto-timeout (until restart).
   */
  void set_text_input(bool enabled, int timeout_minutes = DEFAULT_TIMEOUT_MINUTES);

#ifdef SUNSHINE_TESTS
  namespace testing {
    using clock_fn = std::chrono::steady_clock::time_point (*)();
    void set_clock(clock_fn fn);
    void reset();
  }  // namespace testing
#endif
}  // namespace sunbeam::diagnostics
