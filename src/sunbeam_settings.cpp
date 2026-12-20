/**
 * @file src/sunbeam_settings.cpp
 * @brief Runtime Sunbeam host settings API (/sunbeam-settings) and auto-expiring diagnostics state.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_cursor_fx.h"
#include "sunbeam_settings.h"

namespace sunbeam::settings {
  namespace {
    struct settings_state_t {
      std::mutex mutex;
      bool text_input_logging = false;
      bool has_expiry = false;
      std::chrono::steady_clock::time_point expires_at {};
      std::atomic<bool> fast_text_input_logging {false};
      bool cursor_teleport_fx = true;
      std::atomic<bool> fast_cursor_teleport_fx {true};
#ifdef SUNSHINE_TESTS
      testing::clock_fn clock_override = nullptr;
#endif
    };

    settings_state_t &state() {
      static settings_state_t instance;
      return instance;
    }

    std::chrono::steady_clock::time_point now_tp(const settings_state_t &st) {
#ifdef SUNSHINE_TESTS
      if (st.clock_override) {
        return st.clock_override();
      }
#endif
      (void) st;
      return std::chrono::steady_clock::now();
    }

    void refresh_expiry_locked(settings_state_t &st, std::chrono::steady_clock::time_point now) {
      if (st.text_input_logging && st.has_expiry && now >= st.expires_at) {
        st.text_input_logging = false;
        st.has_expiry = false;
        st.expires_at = {};
        st.fast_text_input_logging.store(false, std::memory_order_release);
        BOOST_LOG(info) << "Sunbeam diagnostics: textInputLogging auto-disabled (timeout expired)";
      }
    }

    diagnostics_state_t snapshot_locked(settings_state_t &st, std::chrono::steady_clock::time_point now) {
      refresh_expiry_locked(st, now);
      diagnostics_state_t out;
      out.text_input_logging = st.text_input_logging;
      if (st.text_input_logging && st.has_expiry) {
        const auto rem = std::chrono::duration_cast<std::chrono::seconds>(st.expires_at - now).count();
        out.remaining_seconds = static_cast<int>(std::max<long long>(0, rem));
      }
      return out;
    }
  }  // namespace

  bool text_input_diagnostics_enabled() {
    auto &st = state();
    if (!st.fast_text_input_logging.load(std::memory_order_acquire)) {
      return false;
    }
    std::lock_guard lg {st.mutex};
    refresh_expiry_locked(st, now_tp(st));
    return st.text_input_logging;
  }

  diagnostics_state_t get_diagnostics_state() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    return snapshot_locked(st, now_tp(st));
  }

  void set_text_input_diagnostics(bool enabled, int timeout_minutes) {
    auto &st = state();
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
      ? DEFAULT_DIAGNOSTICS_TIMEOUT_MINUTES
      : std::clamp(timeout_minutes, 0, MAX_DIAGNOSTICS_TIMEOUT_MINUTES);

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

  bool cursor_teleport_fx_enabled() {
    return state().fast_cursor_teleport_fx.load(std::memory_order_acquire);
  }

  void set_cursor_teleport_fx(bool enabled) {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      st.cursor_teleport_fx = enabled;
      st.fast_cursor_teleport_fx.store(enabled, std::memory_order_release);
    }
    sunbeam::cursor_fx::set_enabled(enabled);
    BOOST_LOG(info) << "Sunbeam effects: cursorTeleport=" << (enabled ? "ON" : "OFF");
  }

  std::string status_json() {
    const diagnostics_state_t diag = get_diagnostics_state();
    nlohmann::json body = {
      {"sunbeam", true},
      {"schemaVersion", 1},
      {"diagnostics", {
                        {"textInputLogging", diag.text_input_logging},
                        {"remainingSeconds", diag.remaining_seconds},
                        {"defaultTimeoutMinutes", DEFAULT_DIAGNOSTICS_TIMEOUT_MINUTES},
                      }},
      {"effects", {
                    {"cursorTeleport", cursor_teleport_fx_enabled()},
                  }},
    };
    return body.dump();
  }

  bool apply_patch_json(std::string_view body, std::string &out_json, std::string &out_error) {
    out_json.clear();
    out_error.clear();

    const nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
      out_error = "Invalid JSON body: expected object";
      return false;
    }

    bool has_diag_update = false;
    bool new_enabled = false;
    int timeout_minutes = DEFAULT_DIAGNOSTICS_TIMEOUT_MINUTES;

    if (doc.contains("diagnostics")) {
      const auto &diag = doc["diagnostics"];
      if (!diag.is_object()) {
        out_error = "Field 'diagnostics' must be an object";
        return false;
      }
      if (diag.contains("timeoutMinutes")) {
        if (!diag["timeoutMinutes"].is_number_integer()) {
          out_error = "Field 'diagnostics.timeoutMinutes' must be an integer";
          return false;
        }
        timeout_minutes = diag["timeoutMinutes"].get<int>();
      }
      if (diag.contains("textInputLogging")) {
        if (!diag["textInputLogging"].is_boolean()) {
          out_error = "Field 'diagnostics.textInputLogging' must be a boolean";
          return false;
        }
        has_diag_update = true;
        new_enabled = diag["textInputLogging"].get<bool>();
      }
    }

    bool has_cursor_fx_update = false;
    bool new_cursor_fx = true;

    if (doc.contains("effects")) {
      const auto &effects = doc["effects"];
      if (!effects.is_object()) {
        out_error = "Field 'effects' must be an object";
        return false;
      }
      if (effects.contains("cursorTeleport")) {
        if (!effects["cursorTeleport"].is_boolean()) {
          out_error = "Field 'effects.cursorTeleport' must be a boolean";
          return false;
        }
        has_cursor_fx_update = true;
        new_cursor_fx = effects["cursorTeleport"].get<bool>();
      }
    }

    if (has_diag_update) {
      set_text_input_diagnostics(new_enabled, timeout_minutes);
    }
    if (has_cursor_fx_update) {
      set_cursor_teleport_fx(new_cursor_fx);
    }

    out_json = status_json();
    return true;
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_clock(clock_fn fn) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.clock_override = fn;
    }

    void reset() {
      auto &st = state();
      {
        std::lock_guard lg {st.mutex};
        st.text_input_logging = false;
        st.has_expiry = false;
        st.expires_at = {};
        st.fast_text_input_logging.store(false, std::memory_order_release);
        st.cursor_teleport_fx = true;
        st.fast_cursor_teleport_fx.store(true, std::memory_order_release);
        st.clock_override = nullptr;
      }
      sunbeam::cursor_fx::set_enabled(true);
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::settings
