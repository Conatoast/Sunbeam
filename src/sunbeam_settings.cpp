/**
 * @file src/sunbeam_settings.cpp
 * @brief Runtime Sunbeam host settings API (/sunbeam-settings) and auto-expiring diagnostics state.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>

#ifdef __linux__
  #include <unistd.h>
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_cursor_fx.h"
#include "sunbeam_settings.h"

namespace fs = std::filesystem;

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
      sunbeam::cursor_fx::style_t cursor_teleport_style = sunbeam::cursor_fx::style_t::sun_to_moon;
      std::atomic<int> fast_cursor_teleport_style {static_cast<int>(sunbeam::cursor_fx::style_t::sun_to_moon)};
#ifdef SUNSHINE_TESTS
      testing::clock_fn clock_override = nullptr;
      fs::path settings_path_override;
#endif
    };

    settings_state_t &state() {
      static settings_state_t instance;
      return instance;
    }

    fs::path resolve_settings_path(const settings_state_t &st) {
#ifdef SUNSHINE_TESTS
      return st.settings_path_override;
#else
      (void) st;
      if (const char *xdg = std::getenv("XDG_STATE_HOME"); xdg && xdg[0] != '\0') {
        return fs::path(xdg) / "sunbeam" / "settings.json";
      }
      if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
        return fs::path(home) / ".local" / "state" / "sunbeam" / "settings.json";
      }
      return {};
#endif
    }

    void persist_effects_locked(const settings_state_t &st) {
      const fs::path path = resolve_settings_path(st);
      if (path.empty()) {
        return;
      }
      std::error_code ec;
      fs::create_directories(path.parent_path(), ec);
      if (ec) {
        BOOST_LOG(warning) << "Sunbeam settings: failed to create state dir [" << path.parent_path().string() << "]";
        return;
      }
      nlohmann::json doc = {
        {"schemaVersion", 1},
        {"effects", {
                      {"cursorTeleport", st.cursor_teleport_fx},
                      {"cursorTeleportStyle", sunbeam::cursor_fx::style_to_string(st.cursor_teleport_style)},
                    }},
      };
      const fs::path tmp = path.string() + ".tmp." + std::to_string(
#ifdef __linux__
        getpid()
#else
        0
#endif
      );
      {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
          BOOST_LOG(warning) << "Sunbeam settings: failed to write [" << tmp.string() << "]";
          return;
        }
        out << doc.dump(2) << '\n';
      }
      fs::rename(tmp, path, ec);
      if (ec) {
        fs::remove(tmp, ec);
        BOOST_LOG(warning) << "Sunbeam settings: failed to replace [" << path.string() << "]";
      }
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

  void init() {
    auto &st = state();
    bool loaded_enabled = true;
    sunbeam::cursor_fx::style_t loaded_style = sunbeam::cursor_fx::style_t::sun_to_moon;
    fs::path path;
    {
      std::lock_guard lg {st.mutex};
      path = resolve_settings_path(st);
      if (!path.empty() && fs::is_regular_file(path)) {
        std::ifstream in(path, std::ios::binary);
        if (in) {
          const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
          const nlohmann::json doc = nlohmann::json::parse(raw, nullptr, false);
          if (!doc.is_discarded() && doc.is_object() && doc.contains("effects") && doc["effects"].is_object()) {
            const auto &effects = doc["effects"];
            if (effects.contains("cursorTeleport") && effects["cursorTeleport"].is_boolean()) {
              st.cursor_teleport_fx = effects["cursorTeleport"].get<bool>();
              st.fast_cursor_teleport_fx.store(st.cursor_teleport_fx, std::memory_order_release);
            }
            if (effects.contains("cursorTeleportStyle") && effects["cursorTeleportStyle"].is_string()) {
              sunbeam::cursor_fx::style_t parsed = sunbeam::cursor_fx::style_t::sun_to_moon;
              if (sunbeam::cursor_fx::parse_style(effects["cursorTeleportStyle"].get<std::string>(), parsed)) {
                st.cursor_teleport_style = parsed;
                st.fast_cursor_teleport_style.store(static_cast<int>(parsed), std::memory_order_release);
              }
            }
          }
        }
      }
      loaded_enabled = st.cursor_teleport_fx;
      loaded_style = st.cursor_teleport_style;
    }
    sunbeam::cursor_fx::set_enabled(loaded_enabled);
    sunbeam::cursor_fx::set_style(loaded_style);
    if (!path.empty()) {
      BOOST_LOG(info) << "Sunbeam settings: cursorTeleport=" << (loaded_enabled ? "ON" : "OFF")
                      << " style=" << sunbeam::cursor_fx::style_to_string(loaded_style);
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
      persist_effects_locked(st);
    }
    sunbeam::cursor_fx::set_enabled(enabled);
    BOOST_LOG(info) << "Sunbeam effects: cursorTeleport=" << (enabled ? "ON" : "OFF");
  }

  sunbeam::cursor_fx::style_t cursor_teleport_style() {
    return static_cast<sunbeam::cursor_fx::style_t>(
      state().fast_cursor_teleport_style.load(std::memory_order_acquire)
    );
  }

  void set_cursor_teleport_style(sunbeam::cursor_fx::style_t style) {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      st.cursor_teleport_style = style;
      st.fast_cursor_teleport_style.store(static_cast<int>(style), std::memory_order_release);
      persist_effects_locked(st);
    }
    sunbeam::cursor_fx::set_style(style);
    BOOST_LOG(info) << "Sunbeam effects: cursorTeleportStyle=" << sunbeam::cursor_fx::style_to_string(style);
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
                    {"cursorTeleportStyle", sunbeam::cursor_fx::style_to_string(cursor_teleport_style())},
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
    bool has_cursor_style_update = false;
    sunbeam::cursor_fx::style_t new_cursor_style = sunbeam::cursor_fx::style_t::sun_to_moon;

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
      if (effects.contains("cursorTeleportStyle")) {
        if (!effects["cursorTeleportStyle"].is_string()) {
          out_error = "Field 'effects.cursorTeleportStyle' must be a string";
          return false;
        }
        const std::string raw_style = effects["cursorTeleportStyle"].get<std::string>();
        if (!sunbeam::cursor_fx::parse_style(raw_style, new_cursor_style)) {
          out_error = "Field 'effects.cursorTeleportStyle' must be 'sun_to_moon' or 'moon_to_sun'";
          return false;
        }
        has_cursor_style_update = true;
      }
    }

    if (has_diag_update) {
      set_text_input_diagnostics(new_enabled, timeout_minutes);
    }
    if (has_cursor_fx_update) {
      set_cursor_teleport_fx(new_cursor_fx);
    }
    if (has_cursor_style_update) {
      set_cursor_teleport_style(new_cursor_style);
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

    void set_settings_path_override(const fs::path &path) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.settings_path_override = path;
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
        st.cursor_teleport_style = sunbeam::cursor_fx::style_t::sun_to_moon;
        st.fast_cursor_teleport_style.store(static_cast<int>(sunbeam::cursor_fx::style_t::sun_to_moon), std::memory_order_release);
        st.clock_override = nullptr;
        st.settings_path_override.clear();
      }
      sunbeam::cursor_fx::set_enabled(true);
      sunbeam::cursor_fx::set_style(sunbeam::cursor_fx::style_t::sun_to_moon);
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::settings
