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
#elif defined(_WIN32)
  #include <process.h>
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_cursor_fx.h"
#include "sunbeam_isolated_session.h"
#include "sunbeam_monitor_mover.h"
#include "sunbeam_settings.h"
#include "sunbeam_virtual_display.h"
#include "sunbeam_webcam.h"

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
      bool window_teleport_fx = true;
      std::atomic<bool> fast_window_teleport_fx {true};
      bool dual_cursor_memory = true;
      std::atomic<bool> fast_dual_cursor_memory {true};
      sunbeam::cursor_fx::style_t cursor_teleport_style = sunbeam::cursor_fx::style_t::sun_to_moon;
      std::atomic<int> fast_cursor_teleport_style {static_cast<int>(sunbeam::cursor_fx::style_t::sun_to_moon)};
      sunbeam::cursor_fx::window_style_t window_teleport_style = sunbeam::cursor_fx::window_style_t::curl_dust;
      std::atomic<int> fast_window_teleport_style {static_cast<int>(sunbeam::cursor_fx::window_style_t::curl_dust)};
      sunbeam::cursor_fx::particle_density_t window_particle_density = sunbeam::cursor_fx::particle_density_t::medium;
      std::atomic<int> fast_window_particle_density {static_cast<int>(sunbeam::cursor_fx::particle_density_t::medium)};
      int window_particle_density_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT;
      std::atomic<int> fast_window_particle_density_percent {sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT};
      int window_particle_size_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT;
      std::atomic<int> fast_window_particle_size_percent {sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT};
      sunbeam::virtual_display::config_t virtual_display_cfg {};
      sunbeam::isolated_session::config_t isolated_desktop_cfg {};
      sunbeam::webcam::config_t webcam_cfg {};
      bool monitor_mover_enabled = true;
      bool monitor_mover_system_menu_companion = true;
      std::function<void()> on_change_cb;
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
      if (const char *env = std::getenv("SUNBEAM_STATE_DIR"); env && env[0] != '\0') {
        return fs::path(env) / "settings.json";
      }
#ifdef _WIN32
      if (const char *local_app_data = std::getenv("LOCALAPPDATA"); local_app_data && local_app_data[0] != '\0') {
        return fs::path(local_app_data) / "Sunbeam" / "settings.json";
      }
      return {};
#else
      if (const char *xdg = std::getenv("XDG_STATE_HOME"); xdg && xdg[0] != '\0') {
        return fs::path(xdg) / "sunbeam" / "settings.json";
      }
      if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
        return fs::path(home) / ".local" / "state" / "sunbeam" / "settings.json";
      }
      return {};
#endif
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
                      {"windowTeleport", st.window_teleport_fx},
                      {"dualCursorMemory", st.dual_cursor_memory},
                      {"cursorTeleportStyle", sunbeam::cursor_fx::style_to_string(st.cursor_teleport_style)},
                      {"windowTeleportStyle", sunbeam::cursor_fx::window_style_to_string(st.window_teleport_style)},
                      {"windowParticleDensity", sunbeam::cursor_fx::particle_density_to_string(st.window_particle_density)},
                      {"windowParticleDensityPercent", st.window_particle_density_percent},
                      {"windowParticleSizePercent", st.window_particle_size_percent},
                    }},
        {"virtualDisplay", {
                             {"enabled", st.virtual_display_cfg.enabled},
                             {"scaleMode", sunbeam::virtual_display::scale_mode_to_string(st.virtual_display_cfg.scale_mode)},
                             {"graceSeconds", st.virtual_display_cfg.grace_seconds},
                           }},
        {"isolatedDesktop", {
                              {"graceSeconds", st.isolated_desktop_cfg.grace_seconds},
                              {"clipboardSync", st.isolated_desktop_cfg.clipboard_sync},
                              {"separateBrowserProfile", st.isolated_desktop_cfg.separate_browser_profile},
                              {"scaleMode", sunbeam::virtual_display::scale_mode_to_string(st.isolated_desktop_cfg.scale_mode)},
                            }},
        {"monitorMover", {
                           {"enabled", st.monitor_mover_enabled},
                           {"systemMenuCompanion", st.monitor_mover_system_menu_companion},
                         }},
        {"webcam", {
                     {"enabled", st.webcam_cfg.enabled},
                     {"defaultDevice", st.webcam_cfg.default_device},
                     {"maxHeight", st.webcam_cfg.max_height},
                     {"fps", st.webcam_cfg.fps},
                   }},
      };
      const fs::path tmp = path.string() + ".tmp." + std::to_string(
#ifdef __linux__
        getpid()
#elif defined(_WIN32)
        _getpid()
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

    void notify_changed() {
      std::function<void()> cb;
      {
        std::lock_guard lg {state().mutex};
        cb = state().on_change_cb;
      }
      if (cb) {
        cb();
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
    bool loaded_window_enabled = true;
    bool loaded_dual_cursor = true;
    sunbeam::cursor_fx::style_t loaded_style = sunbeam::cursor_fx::style_t::sun_to_moon;
    sunbeam::cursor_fx::window_style_t loaded_window_style = sunbeam::cursor_fx::window_style_t::curl_dust;
    int loaded_window_density_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT;
    int loaded_window_size_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT;
    sunbeam::virtual_display::config_t loaded_vd_cfg {};
    sunbeam::isolated_session::config_t loaded_iso_cfg {};
    sunbeam::webcam::config_t loaded_webcam_cfg {};
    bool loaded_mm_enabled = true;
    bool loaded_mm_companion = true;
    fs::path path;
    {
      std::lock_guard lg {st.mutex};
      path = resolve_settings_path(st);
      if (!path.empty() && fs::is_regular_file(path)) {
        std::ifstream in(path, std::ios::binary);
        if (in) {
          const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
          const nlohmann::json doc = nlohmann::json::parse(raw, nullptr, false);
          if (!doc.is_discarded() && doc.is_object()) {
            if (doc.contains("effects") && doc["effects"].is_object()) {
              const auto &effects = doc["effects"];
              if (effects.contains("cursorTeleport") && effects["cursorTeleport"].is_boolean()) {
                st.cursor_teleport_fx = effects["cursorTeleport"].get<bool>();
                st.fast_cursor_teleport_fx.store(st.cursor_teleport_fx, std::memory_order_release);
              }
              if (effects.contains("windowTeleport") && effects["windowTeleport"].is_boolean()) {
                st.window_teleport_fx = effects["windowTeleport"].get<bool>();
                st.fast_window_teleport_fx.store(st.window_teleport_fx, std::memory_order_release);
              }
              if (effects.contains("dualCursorMemory") && effects["dualCursorMemory"].is_boolean()) {
                st.dual_cursor_memory = effects["dualCursorMemory"].get<bool>();
                st.fast_dual_cursor_memory.store(st.dual_cursor_memory, std::memory_order_release);
              }
              if (effects.contains("cursorTeleportStyle") && effects["cursorTeleportStyle"].is_string()) {
                sunbeam::cursor_fx::style_t parsed = sunbeam::cursor_fx::style_t::sun_to_moon;
                if (sunbeam::cursor_fx::parse_style(effects["cursorTeleportStyle"].get<std::string>(), parsed)) {
                  st.cursor_teleport_style = parsed;
                  st.fast_cursor_teleport_style.store(static_cast<int>(parsed), std::memory_order_release);
                }
              }
              if (effects.contains("windowTeleportStyle") && effects["windowTeleportStyle"].is_string()) {
                sunbeam::cursor_fx::window_style_t parsed = sunbeam::cursor_fx::window_style_t::curl_dust;
                if (sunbeam::cursor_fx::parse_window_style(effects["windowTeleportStyle"].get<std::string>(), parsed)) {
                  st.window_teleport_style = parsed;
                  st.fast_window_teleport_style.store(static_cast<int>(parsed), std::memory_order_release);
                }
              }
              if (effects.contains("windowParticleDensity") && effects["windowParticleDensity"].is_string()) {
                sunbeam::cursor_fx::particle_density_t parsed = sunbeam::cursor_fx::particle_density_t::medium;
                if (sunbeam::cursor_fx::parse_particle_density(effects["windowParticleDensity"].get<std::string>(), parsed)) {
                  st.window_particle_density = parsed;
                  st.fast_window_particle_density.store(static_cast<int>(parsed), std::memory_order_release);
                  if (!effects.contains("windowParticleDensityPercent")) {
                    const int pct = sunbeam::cursor_fx::density_percent_from_bucket(parsed);
                    st.window_particle_density_percent = pct;
                    st.fast_window_particle_density_percent.store(pct, std::memory_order_release);
                  }
                }
              }
              if (effects.contains("windowParticleDensityPercent") && effects["windowParticleDensityPercent"].is_number_integer()) {
                const int pct = sunbeam::cursor_fx::clamp_window_density_percent(
                  effects["windowParticleDensityPercent"].get<int>()
                );
                st.window_particle_density_percent = pct;
                st.fast_window_particle_density_percent.store(pct, std::memory_order_release);
                const auto bucket = sunbeam::cursor_fx::density_bucket_from_percent(pct);
                st.window_particle_density = bucket;
                st.fast_window_particle_density.store(static_cast<int>(bucket), std::memory_order_release);
              }
              if (effects.contains("windowParticleSizePercent") && effects["windowParticleSizePercent"].is_number_integer()) {
                const int sz = sunbeam::cursor_fx::clamp_window_particle_size_percent(
                  effects["windowParticleSizePercent"].get<int>()
                );
                st.window_particle_size_percent = sz;
                st.fast_window_particle_size_percent.store(sz, std::memory_order_release);
              }
            }
            if (doc.contains("virtualDisplay") && doc["virtualDisplay"].is_object()) {
              const auto &vd = doc["virtualDisplay"];
              if (vd.contains("enabled") && vd["enabled"].is_boolean()) {
                st.virtual_display_cfg.enabled = vd["enabled"].get<bool>();
              }
              if (vd.contains("scaleMode") && vd["scaleMode"].is_string()) {
                sunbeam::virtual_display::scale_mode_t parsed = sunbeam::virtual_display::scale_mode_t::auto_scale;
                if (sunbeam::virtual_display::parse_scale_mode(vd["scaleMode"].get<std::string>(), parsed)) {
                  st.virtual_display_cfg.scale_mode = parsed;
                }
              }
              if (vd.contains("graceSeconds") && vd["graceSeconds"].is_number_integer()) {
                st.virtual_display_cfg.grace_seconds =
                  sunbeam::virtual_display::clamp_grace_seconds(vd["graceSeconds"].get<int>());
              }
            }
            if (doc.contains("isolatedDesktop") && doc["isolatedDesktop"].is_object()) {
              const auto &iso = doc["isolatedDesktop"];
              if (iso.contains("graceSeconds") && iso["graceSeconds"].is_number_integer()) {
                st.isolated_desktop_cfg.grace_seconds =
                  sunbeam::isolated_session::clamp_grace_seconds(iso["graceSeconds"].get<int>());
              }
              if (iso.contains("clipboardSync") && iso["clipboardSync"].is_boolean()) {
                st.isolated_desktop_cfg.clipboard_sync = iso["clipboardSync"].get<bool>();
              }
              if (iso.contains("separateBrowserProfile") && iso["separateBrowserProfile"].is_boolean()) {
                st.isolated_desktop_cfg.separate_browser_profile = iso["separateBrowserProfile"].get<bool>();
              }
              if (iso.contains("scaleMode") && iso["scaleMode"].is_string()) {
                sunbeam::virtual_display::scale_mode_t parsed = sunbeam::virtual_display::scale_mode_t::auto_scale;
                if (sunbeam::virtual_display::parse_scale_mode(iso["scaleMode"].get<std::string>(), parsed)) {
                  st.isolated_desktop_cfg.scale_mode = parsed;
                }
              }
            }
            if (doc.contains("monitorMover") && doc["monitorMover"].is_object()) {
              const auto &mm = doc["monitorMover"];
              if (mm.contains("enabled") && mm["enabled"].is_boolean()) {
                st.monitor_mover_enabled = mm["enabled"].get<bool>();
              }
              if (mm.contains("systemMenuCompanion") && mm["systemMenuCompanion"].is_boolean()) {
                st.monitor_mover_system_menu_companion = mm["systemMenuCompanion"].get<bool>();
              }
            }
            if (doc.contains("webcam") && doc["webcam"].is_object()) {
              const auto &wc = doc["webcam"];
              if (wc.contains("enabled") && wc["enabled"].is_boolean()) {
                st.webcam_cfg.enabled = wc["enabled"].get<bool>();
              }
              if (wc.contains("defaultDevice") && wc["defaultDevice"].is_string()) {
                st.webcam_cfg.default_device = wc["defaultDevice"].get<std::string>();
              }
              if (wc.contains("maxHeight") && wc["maxHeight"].is_number_integer()) {
                st.webcam_cfg.max_height = sunbeam::webcam::clamp_max_height(wc["maxHeight"].get<int>());
              }
              if (wc.contains("fps") && wc["fps"].is_number_integer()) {
                st.webcam_cfg.fps = sunbeam::webcam::clamp_fps(wc["fps"].get<int>());
              }
            }
          }
        }
      }
      loaded_enabled = st.cursor_teleport_fx;
      loaded_window_enabled = st.window_teleport_fx;
      loaded_dual_cursor = st.dual_cursor_memory;
      loaded_style = st.cursor_teleport_style;
      loaded_window_style = st.window_teleport_style;
      loaded_window_density_percent = st.window_particle_density_percent;
      loaded_window_size_percent = st.window_particle_size_percent;
      loaded_vd_cfg = st.virtual_display_cfg;
      loaded_iso_cfg = st.isolated_desktop_cfg;
      loaded_webcam_cfg = st.webcam_cfg;
      loaded_mm_enabled = st.monitor_mover_enabled;
      loaded_mm_companion = st.monitor_mover_system_menu_companion;
    }
    sunbeam::cursor_fx::set_enabled(loaded_enabled);
    sunbeam::cursor_fx::set_window_enabled(loaded_window_enabled);
    sunbeam::cursor_fx::set_dual_cursor_enabled(loaded_dual_cursor);
    sunbeam::cursor_fx::set_style(loaded_style);
    sunbeam::cursor_fx::set_window_style(loaded_window_style);
    sunbeam::cursor_fx::set_window_density_percent(loaded_window_density_percent);
    sunbeam::cursor_fx::set_window_particle_size_percent(loaded_window_size_percent);
    sunbeam::virtual_display::set_config(loaded_vd_cfg);
    sunbeam::isolated_session::set_config(loaded_iso_cfg);
    sunbeam::webcam::set_config(loaded_webcam_cfg);
    sunbeam::monitor_mover::set_config(sunbeam::monitor_mover::config_t {
      .enabled = loaded_mm_enabled,
      .system_menu_companion = loaded_mm_companion,
    });
    if (!path.empty()) {
      BOOST_LOG(info) << "Sunbeam settings: cursorTeleport=" << (loaded_enabled ? "ON" : "OFF")
                      << " windowTeleport=" << (loaded_window_enabled ? "ON" : "OFF")
                      << " style=" << sunbeam::cursor_fx::style_to_string(loaded_style)
                      << " windowStyle=" << sunbeam::cursor_fx::window_style_to_string(loaded_window_style)
                      << " density=" << loaded_window_density_percent << "%"
                      << " size=" << loaded_window_size_percent << "%"
                      << " virtualDisplay=" << (loaded_vd_cfg.enabled ? "ON" : "OFF")
                      << " scale=" << sunbeam::virtual_display::scale_mode_to_string(loaded_vd_cfg.scale_mode)
                      << " grace=" << loaded_vd_cfg.grace_seconds << "s";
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
    notify_changed();
  }

  bool window_teleport_fx_enabled() {
    return state().fast_window_teleport_fx.load(std::memory_order_acquire);
  }

  void set_window_teleport_fx(bool enabled) {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      st.window_teleport_fx = enabled;
      st.fast_window_teleport_fx.store(enabled, std::memory_order_release);
      persist_effects_locked(st);
    }
    sunbeam::cursor_fx::set_window_enabled(enabled);
    BOOST_LOG(info) << "Sunbeam effects: windowTeleport=" << (enabled ? "ON" : "OFF");
    notify_changed();
  }

  bool dual_cursor_memory_enabled() {
    return state().fast_dual_cursor_memory.load(std::memory_order_acquire);
  }

  void set_dual_cursor_memory(bool enabled) {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      st.dual_cursor_memory = enabled;
      st.fast_dual_cursor_memory.store(enabled, std::memory_order_release);
      persist_effects_locked(st);
    }
    sunbeam::cursor_fx::set_dual_cursor_enabled(enabled);
    BOOST_LOG(info) << "Sunbeam effects: dualCursorMemory=" << (enabled ? "ON" : "OFF");
    notify_changed();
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
    notify_changed();
  }

  sunbeam::cursor_fx::window_style_t window_teleport_style() {
    return static_cast<sunbeam::cursor_fx::window_style_t>(
      state().fast_window_teleport_style.load(std::memory_order_acquire)
    );
  }

  void set_window_teleport_style(sunbeam::cursor_fx::window_style_t style) {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      st.window_teleport_style = style;
      st.fast_window_teleport_style.store(static_cast<int>(style), std::memory_order_release);
      persist_effects_locked(st);
    }
    sunbeam::cursor_fx::set_window_style(style);
    BOOST_LOG(info) << "Sunbeam effects: windowTeleportStyle=" << sunbeam::cursor_fx::window_style_to_string(style);
    notify_changed();
  }

  sunbeam::cursor_fx::particle_density_t window_particle_density() {
    return sunbeam::cursor_fx::density_bucket_from_percent(window_particle_density_percent());
  }

  void set_window_particle_density(sunbeam::cursor_fx::particle_density_t density) {
    set_window_particle_density_percent(sunbeam::cursor_fx::density_percent_from_bucket(density));
  }

  int window_particle_density_percent() {
    return state().fast_window_particle_density_percent.load(std::memory_order_acquire);
  }

  void set_window_particle_density_percent(int percent) {
    const int clamped = sunbeam::cursor_fx::clamp_window_density_percent(percent);
    const auto bucket = sunbeam::cursor_fx::density_bucket_from_percent(clamped);
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      st.window_particle_density_percent = clamped;
      st.fast_window_particle_density_percent.store(clamped, std::memory_order_release);
      st.window_particle_density = bucket;
      st.fast_window_particle_density.store(static_cast<int>(bucket), std::memory_order_release);
      persist_effects_locked(st);
    }
    sunbeam::cursor_fx::set_window_density_percent(clamped);
    BOOST_LOG(info) << "Sunbeam effects: windowParticleDensityPercent=" << clamped << "%";
    notify_changed();
  }

  int window_particle_size_percent() {
    return state().fast_window_particle_size_percent.load(std::memory_order_acquire);
  }

  void set_window_particle_size_percent(int percent) {
    const int clamped = sunbeam::cursor_fx::clamp_window_particle_size_percent(percent);
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      st.window_particle_size_percent = clamped;
      st.fast_window_particle_size_percent.store(clamped, std::memory_order_release);
      persist_effects_locked(st);
    }
    sunbeam::cursor_fx::set_window_particle_size_percent(clamped);
    BOOST_LOG(info) << "Sunbeam effects: windowParticleSizePercent=" << clamped << "%";
    notify_changed();
  }

  bool virtual_display_enabled() {
    std::lock_guard lg {state().mutex};
    return state().virtual_display_cfg.enabled;
  }

  void set_virtual_display_enabled(bool enabled) {
    sunbeam::virtual_display::config_t cfg_copy;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.virtual_display_cfg.enabled = enabled;
      cfg_copy = st.virtual_display_cfg;
      persist_effects_locked(st);
    }
    sunbeam::virtual_display::set_config(cfg_copy);
    BOOST_LOG(info) << "Sunbeam virtual display: enabled=" << (enabled ? "ON" : "OFF");
    notify_changed();
  }

  sunbeam::virtual_display::scale_mode_t virtual_display_scale_mode() {
    std::lock_guard lg {state().mutex};
    return state().virtual_display_cfg.scale_mode;
  }

  void set_virtual_display_scale_mode(sunbeam::virtual_display::scale_mode_t mode) {
    sunbeam::virtual_display::config_t cfg_copy;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.virtual_display_cfg.scale_mode = mode;
      cfg_copy = st.virtual_display_cfg;
      persist_effects_locked(st);
    }
    sunbeam::virtual_display::set_config(cfg_copy);
    BOOST_LOG(info) << "Sunbeam virtual display: scaleMode=" << sunbeam::virtual_display::scale_mode_to_string(mode);
    notify_changed();
  }

  int virtual_display_grace_seconds() {
    std::lock_guard lg {state().mutex};
    return state().virtual_display_cfg.grace_seconds;
  }

  void set_virtual_display_grace_seconds(int seconds) {
    const int clamped = sunbeam::virtual_display::clamp_grace_seconds(seconds);
    sunbeam::virtual_display::config_t cfg_copy;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.virtual_display_cfg.grace_seconds = clamped;
      cfg_copy = st.virtual_display_cfg;
      persist_effects_locked(st);
    }
    sunbeam::virtual_display::set_config(cfg_copy);
    BOOST_LOG(info) << "Sunbeam virtual display: graceSeconds=" << clamped;
    notify_changed();
  }

  sunbeam::isolated_session::config_t isolated_desktop_config() {
    std::lock_guard lg {state().mutex};
    return state().isolated_desktop_cfg;
  }

  void set_isolated_desktop_config(const sunbeam::isolated_session::config_t &cfg) {
    sunbeam::isolated_session::config_t normalized = cfg;
    normalized.grace_seconds = sunbeam::isolated_session::clamp_grace_seconds(cfg.grace_seconds);
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.isolated_desktop_cfg = normalized;
      persist_effects_locked(st);
    }
    sunbeam::isolated_session::set_config(normalized);
    BOOST_LOG(info) << "Sunbeam isolated desktop: grace=" << normalized.grace_seconds
                    << " clipboardSync=" << (normalized.clipboard_sync ? "ON" : "OFF")
                    << " separateBrowserProfile=" << (normalized.separate_browser_profile ? "ON" : "OFF")
                    << " scale=" << sunbeam::virtual_display::scale_mode_to_string(normalized.scale_mode);
    notify_changed();
  }

  bool monitor_mover_enabled() {
    std::lock_guard lg {state().mutex};
    return state().monitor_mover_enabled;
  }

  void set_monitor_mover_enabled(bool enabled) {
    sunbeam::monitor_mover::config_t mm_cfg;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.monitor_mover_enabled = enabled;
      mm_cfg = {
        .enabled = st.monitor_mover_enabled,
        .system_menu_companion = st.monitor_mover_system_menu_companion,
      };
      persist_effects_locked(st);
    }
    sunbeam::monitor_mover::set_config(mm_cfg);
    BOOST_LOG(info) << "Sunbeam monitor mover: enabled=" << (enabled ? "ON" : "OFF");
    notify_changed();
  }

  bool monitor_mover_system_menu_companion() {
    std::lock_guard lg {state().mutex};
    return state().monitor_mover_system_menu_companion;
  }

  void set_monitor_mover_system_menu_companion(bool enabled) {
    sunbeam::monitor_mover::config_t mm_cfg;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.monitor_mover_system_menu_companion = enabled;
      mm_cfg = {
        .enabled = st.monitor_mover_enabled,
        .system_menu_companion = st.monitor_mover_system_menu_companion,
      };
      persist_effects_locked(st);
    }
    sunbeam::monitor_mover::set_config(mm_cfg);
    BOOST_LOG(info) << "Sunbeam monitor mover: systemMenuCompanion=" << (enabled ? "ON" : "OFF");
    notify_changed();
  }

  void set_on_change_callback(std::function<void()> cb) {
    std::lock_guard lg {state().mutex};
    state().on_change_cb = std::move(cb);
  }

  sunbeam::webcam::config_t webcam_config() {
    std::lock_guard lg {state().mutex};
    return state().webcam_cfg;
  }

  void set_webcam_config(const sunbeam::webcam::config_t &cfg) {
    sunbeam::webcam::config_t clamped = sunbeam::webcam::clamp_config(cfg);
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.webcam_cfg = clamped;
      persist_effects_locked(st);
    }
    sunbeam::webcam::set_config(clamped);
    notify_changed();
  }

  std::string status_json() {
    const diagnostics_state_t diag = get_diagnostics_state();
    const auto vd_status = sunbeam::virtual_display::get_status();
    const auto iso_status = sunbeam::isolated_session::get_status();
    const auto wc_cfg = webcam_config();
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
                    {"windowTeleport", window_teleport_fx_enabled()},
                    {"dualCursorMemory", dual_cursor_memory_enabled()},
                    {"cursorTeleportStyle", sunbeam::cursor_fx::style_to_string(cursor_teleport_style())},
                    {"windowTeleportStyle", sunbeam::cursor_fx::window_style_to_string(window_teleport_style())},
                    {"windowParticleDensity", sunbeam::cursor_fx::particle_density_to_string(window_particle_density())},
                    {"windowParticleDensityPercent", window_particle_density_percent()},
                    {"windowParticleSizePercent", window_particle_size_percent()},
                  }},
      {"virtualDisplay", {
                           {"supported", vd_status.supported},
                           {"backend", sunbeam::virtual_display::backend_to_string(vd_status.backend)},
                           {"enabled", vd_status.enabled},
                           {"active", vd_status.active},
                           {"outputName", vd_status.output_name},
                           {"scaleMode", sunbeam::virtual_display::scale_mode_to_string(vd_status.scale_mode)},
                           {"effectiveScale", vd_status.effective_scale},
                           {"graceSeconds", vd_status.grace_seconds},
                         }},
      {"isolatedDesktop", {
                            {"supported", iso_status.supported},
                            {"running", iso_status.running},
                            {"activeStream", iso_status.active_stream},
                            {"socketName", iso_status.socket_name},
                            {"graceSeconds", iso_status.grace_seconds},
                            {"clipboardSync", iso_status.clipboard_sync},
                            {"separateBrowserProfile", iso_status.separate_browser_profile},
                            {"scaleMode", sunbeam::virtual_display::scale_mode_to_string(iso_status.scale_mode)},
                            {"effectiveScale", iso_status.effective_scale},
                          }},
      {"monitorMover", {
#ifdef _WIN32
                         {"supported", true},
#else
                         {"supported", false},
#endif
                         {"enabled", monitor_mover_enabled()},
                         {"systemMenuCompanion", monitor_mover_system_menu_companion()},
                       }},
      {"webcam", {
                   {"supported", sunbeam::webcam::is_supported()},
                   {"enabled", wc_cfg.enabled},
                   {"defaultDevice", wc_cfg.default_device},
                   {"maxHeight", wc_cfg.max_height},
                   {"fps", wc_cfg.fps},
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
    bool has_window_fx_update = false;
    bool new_window_fx = true;
    bool has_dual_cursor_update = false;
    bool new_dual_cursor = true;
    bool has_cursor_style_update = false;
    sunbeam::cursor_fx::style_t new_cursor_style = sunbeam::cursor_fx::style_t::sun_to_moon;
    bool has_window_style_update = false;
    sunbeam::cursor_fx::window_style_t new_window_style = sunbeam::cursor_fx::window_style_t::curl_dust;
    bool has_window_density_update = false;
    sunbeam::cursor_fx::particle_density_t new_window_density = sunbeam::cursor_fx::particle_density_t::medium;
    bool has_window_density_percent_update = false;
    int new_window_density_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT;
    bool has_window_size_percent_update = false;
    int new_window_size_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT;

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
      if (effects.contains("windowTeleport")) {
        if (!effects["windowTeleport"].is_boolean()) {
          out_error = "Field 'effects.windowTeleport' must be a boolean";
          return false;
        }
        has_window_fx_update = true;
        new_window_fx = effects["windowTeleport"].get<bool>();
      }
      if (effects.contains("dualCursorMemory")) {
        if (!effects["dualCursorMemory"].is_boolean()) {
          out_error = "Field 'effects.dualCursorMemory' must be a boolean";
          return false;
        }
        has_dual_cursor_update = true;
        new_dual_cursor = effects["dualCursorMemory"].get<bool>();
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
      if (effects.contains("windowTeleportStyle")) {
        if (!effects["windowTeleportStyle"].is_string()) {
          out_error = "Field 'effects.windowTeleportStyle' must be a string";
          return false;
        }
        const std::string raw_win_style = effects["windowTeleportStyle"].get<std::string>();
        if (!sunbeam::cursor_fx::parse_window_style(raw_win_style, new_window_style)) {
          out_error = "Field 'effects.windowTeleportStyle' must be 'curl_dust' or 'wind_powder'";
          return false;
        }
        has_window_style_update = true;
      }
      if (effects.contains("windowParticleDensity")) {
        if (!effects["windowParticleDensity"].is_string()) {
          out_error = "Field 'effects.windowParticleDensity' must be a string";
          return false;
        }
        const std::string raw_density = effects["windowParticleDensity"].get<std::string>();
        if (!sunbeam::cursor_fx::parse_particle_density(raw_density, new_window_density)) {
          out_error = "Field 'effects.windowParticleDensity' must be 'low', 'medium', or 'high'";
          return false;
        }
        has_window_density_update = true;
      }
      if (effects.contains("windowParticleDensityPercent")) {
        if (!effects["windowParticleDensityPercent"].is_number_integer()) {
          out_error = "Field 'effects.windowParticleDensityPercent' must be an integer";
          return false;
        }
        has_window_density_percent_update = true;
        new_window_density_percent = sunbeam::cursor_fx::clamp_window_density_percent(
          effects["windowParticleDensityPercent"].get<int>()
        );
      }
      if (effects.contains("windowParticleSizePercent")) {
        if (!effects["windowParticleSizePercent"].is_number_integer()) {
          out_error = "Field 'effects.windowParticleSizePercent' must be an integer";
          return false;
        }
        has_window_size_percent_update = true;
        new_window_size_percent = sunbeam::cursor_fx::clamp_window_particle_size_percent(
          effects["windowParticleSizePercent"].get<int>()
        );
      }
    }

    bool has_vd_enabled_update = false;
    bool new_vd_enabled = true;
    bool has_vd_scale_update = false;
    sunbeam::virtual_display::scale_mode_t new_vd_scale = sunbeam::virtual_display::scale_mode_t::auto_scale;
    bool has_vd_grace_update = false;
    int new_vd_grace = sunbeam::virtual_display::DEFAULT_GRACE_SECONDS;

    if (doc.contains("virtualDisplay")) {
      const auto &vd = doc["virtualDisplay"];
      if (!vd.is_object()) {
        out_error = "Field 'virtualDisplay' must be an object";
        return false;
      }
      if (vd.contains("enabled")) {
        if (!vd["enabled"].is_boolean()) {
          out_error = "Field 'virtualDisplay.enabled' must be a boolean";
          return false;
        }
        has_vd_enabled_update = true;
        new_vd_enabled = vd["enabled"].get<bool>();
      }
      if (vd.contains("scaleMode")) {
        if (!vd["scaleMode"].is_string()) {
          out_error = "Field 'virtualDisplay.scaleMode' must be a string";
          return false;
        }
        const std::string raw_scale = vd["scaleMode"].get<std::string>();
        if (!sunbeam::virtual_display::parse_scale_mode(raw_scale, new_vd_scale)) {
          out_error = "Field 'virtualDisplay.scaleMode' must be one of 'auto', '100', '125', '150', '175', '200'";
          return false;
        }
        has_vd_scale_update = true;
      }
      if (vd.contains("graceSeconds")) {
        if (!vd["graceSeconds"].is_number_integer()) {
          out_error = "Field 'virtualDisplay.graceSeconds' must be an integer";
          return false;
        }
        has_vd_grace_update = true;
        new_vd_grace = sunbeam::virtual_display::clamp_grace_seconds(vd["graceSeconds"].get<int>());
      }
    }

    bool has_iso_grace_update = false;
    int new_iso_grace = sunbeam::isolated_session::DEFAULT_GRACE_SECONDS;
    bool has_iso_clip_update = false;
    bool new_iso_clip = true;
    bool has_iso_browser_update = false;
    bool new_iso_browser = true;
    bool has_iso_scale_update = false;
    sunbeam::virtual_display::scale_mode_t new_iso_scale = sunbeam::virtual_display::scale_mode_t::auto_scale;
    bool do_iso_stop = false;

    if (doc.contains("isolatedDesktop")) {
      const auto &iso = doc["isolatedDesktop"];
      if (!iso.is_object()) {
        out_error = "Field 'isolatedDesktop' must be an object";
        return false;
      }
      if (iso.contains("graceSeconds")) {
        if (!iso["graceSeconds"].is_number_integer()) {
          out_error = "Field 'isolatedDesktop.graceSeconds' must be an integer";
          return false;
        }
        has_iso_grace_update = true;
        new_iso_grace = sunbeam::isolated_session::clamp_grace_seconds(iso["graceSeconds"].get<int>());
      }
      if (iso.contains("clipboardSync")) {
        if (!iso["clipboardSync"].is_boolean()) {
          out_error = "Field 'isolatedDesktop.clipboardSync' must be a boolean";
          return false;
        }
        has_iso_clip_update = true;
        new_iso_clip = iso["clipboardSync"].get<bool>();
      }
      if (iso.contains("separateBrowserProfile")) {
        if (!iso["separateBrowserProfile"].is_boolean()) {
          out_error = "Field 'isolatedDesktop.separateBrowserProfile' must be a boolean";
          return false;
        }
        has_iso_browser_update = true;
        new_iso_browser = iso["separateBrowserProfile"].get<bool>();
      }
      if (iso.contains("scaleMode")) {
        if (!iso["scaleMode"].is_string()) {
          out_error = "Field 'isolatedDesktop.scaleMode' must be a string";
          return false;
        }
        const std::string raw_scale = iso["scaleMode"].get<std::string>();
        if (!sunbeam::virtual_display::parse_scale_mode(raw_scale, new_iso_scale)) {
          out_error = "Field 'isolatedDesktop.scaleMode' must be one of 'auto', '100', '125', '150', '175', '200'";
          return false;
        }
        has_iso_scale_update = true;
      }
      if (iso.contains("stopSession")) {
        if (!iso["stopSession"].is_boolean()) {
          out_error = "Field 'isolatedDesktop.stopSession' must be a boolean";
          return false;
        }
        do_iso_stop = iso["stopSession"].get<bool>();
      }
    }

    bool has_mm_enabled_update = false;
    bool new_mm_enabled = true;
    bool has_mm_companion_update = false;
    bool new_mm_companion = true;

    if (doc.contains("monitorMover")) {
      const auto &mm = doc["monitorMover"];
      if (!mm.is_object()) {
        out_error = "Field 'monitorMover' must be an object";
        return false;
      }
      if (mm.contains("enabled")) {
        if (!mm["enabled"].is_boolean()) {
          out_error = "Field 'monitorMover.enabled' must be a boolean";
          return false;
        }
        has_mm_enabled_update = true;
        new_mm_enabled = mm["enabled"].get<bool>();
      }
      if (mm.contains("systemMenuCompanion")) {
        if (!mm["systemMenuCompanion"].is_boolean()) {
          out_error = "Field 'monitorMover.systemMenuCompanion' must be a boolean";
          return false;
        }
        has_mm_companion_update = true;
        new_mm_companion = mm["systemMenuCompanion"].get<bool>();
      }
    }

    bool has_wc_enabled_update = false;
    bool new_wc_enabled = true;
    bool has_wc_device_update = false;
    std::string new_wc_device;
    bool has_wc_max_height_update = false;
    int new_wc_max_height = sunbeam::webcam::DEFAULT_MAX_HEIGHT;
    bool has_wc_fps_update = false;
    int new_wc_fps = sunbeam::webcam::DEFAULT_FPS;

    if (doc.contains("webcam")) {
      const auto &wc = doc["webcam"];
      if (!wc.is_object()) {
        out_error = "Field 'webcam' must be an object";
        return false;
      }
      if (wc.contains("enabled")) {
        if (!wc["enabled"].is_boolean()) {
          out_error = "Field 'webcam.enabled' must be a boolean";
          return false;
        }
        has_wc_enabled_update = true;
        new_wc_enabled = wc["enabled"].get<bool>();
      }
      if (wc.contains("defaultDevice")) {
        if (!wc["defaultDevice"].is_string()) {
          out_error = "Field 'webcam.defaultDevice' must be a string";
          return false;
        }
        has_wc_device_update = true;
        new_wc_device = wc["defaultDevice"].get<std::string>();
      }
      if (wc.contains("maxHeight")) {
        if (!wc["maxHeight"].is_number_integer()) {
          out_error = "Field 'webcam.maxHeight' must be an integer";
          return false;
        }
        has_wc_max_height_update = true;
        new_wc_max_height = sunbeam::webcam::clamp_max_height(wc["maxHeight"].get<int>());
      }
      if (wc.contains("fps")) {
        if (!wc["fps"].is_number_integer()) {
          out_error = "Field 'webcam.fps' must be an integer";
          return false;
        }
        has_wc_fps_update = true;
        new_wc_fps = sunbeam::webcam::clamp_fps(wc["fps"].get<int>());
      }
    }

    if (has_diag_update) {
      set_text_input_diagnostics(new_enabled, timeout_minutes);
    }
    if (has_cursor_fx_update) {
      set_cursor_teleport_fx(new_cursor_fx);
    }
    if (has_window_fx_update) {
      set_window_teleport_fx(new_window_fx);
    }
    if (has_dual_cursor_update) {
      set_dual_cursor_memory(new_dual_cursor);
    }
    if (has_cursor_style_update) {
      set_cursor_teleport_style(new_cursor_style);
    }
    if (has_window_style_update) {
      set_window_teleport_style(new_window_style);
    }
    if (has_window_density_percent_update) {
      set_window_particle_density_percent(new_window_density_percent);
    } else if (has_window_density_update) {
      set_window_particle_density(new_window_density);
    }
    if (has_window_size_percent_update) {
      set_window_particle_size_percent(new_window_size_percent);
    }
    if (has_vd_enabled_update || has_vd_scale_update || has_vd_grace_update) {
      sunbeam::virtual_display::config_t cfg_copy;
      {
        auto &st = state();
        std::lock_guard lg {st.mutex};
        if (has_vd_enabled_update) {
          st.virtual_display_cfg.enabled = new_vd_enabled;
        }
        if (has_vd_scale_update) {
          st.virtual_display_cfg.scale_mode = new_vd_scale;
        }
        if (has_vd_grace_update) {
          st.virtual_display_cfg.grace_seconds = new_vd_grace;
        }
        cfg_copy = st.virtual_display_cfg;
        persist_effects_locked(st);
      }
      sunbeam::virtual_display::set_config(cfg_copy);
      notify_changed();
    }
    if (has_iso_grace_update || has_iso_clip_update || has_iso_browser_update || has_iso_scale_update) {
      sunbeam::isolated_session::config_t cfg_copy;
      {
        auto &st = state();
        std::lock_guard lg {st.mutex};
        if (has_iso_grace_update) {
          st.isolated_desktop_cfg.grace_seconds = new_iso_grace;
        }
        if (has_iso_clip_update) {
          st.isolated_desktop_cfg.clipboard_sync = new_iso_clip;
        }
        if (has_iso_browser_update) {
          st.isolated_desktop_cfg.separate_browser_profile = new_iso_browser;
        }
        if (has_iso_scale_update) {
          st.isolated_desktop_cfg.scale_mode = new_iso_scale;
        }
        cfg_copy = st.isolated_desktop_cfg;
        persist_effects_locked(st);
      }
      sunbeam::isolated_session::set_config(cfg_copy);
      notify_changed();
    }
    if (do_iso_stop) {
      sunbeam::isolated_session::stop_session_now();
      notify_changed();
    }
    if (has_mm_enabled_update || has_mm_companion_update) {
      sunbeam::monitor_mover::config_t mm_cfg;
      {
        auto &st = state();
        std::lock_guard lg {st.mutex};
        if (has_mm_enabled_update) {
          st.monitor_mover_enabled = new_mm_enabled;
        }
        if (has_mm_companion_update) {
          st.monitor_mover_system_menu_companion = new_mm_companion;
        }
        mm_cfg = {
          .enabled = st.monitor_mover_enabled,
          .system_menu_companion = st.monitor_mover_system_menu_companion,
        };
        persist_effects_locked(st);
      }
      sunbeam::monitor_mover::set_config(mm_cfg);
      notify_changed();
    }

    if (has_wc_enabled_update || has_wc_device_update || has_wc_max_height_update || has_wc_fps_update) {
      sunbeam::webcam::config_t wc_cfg;
      {
        auto &st = state();
        std::lock_guard lg {st.mutex};
        if (has_wc_enabled_update) {
          st.webcam_cfg.enabled = new_wc_enabled;
        }
        if (has_wc_device_update) {
          st.webcam_cfg.default_device = new_wc_device;
        }
        if (has_wc_max_height_update) {
          st.webcam_cfg.max_height = new_wc_max_height;
        }
        if (has_wc_fps_update) {
          st.webcam_cfg.fps = new_wc_fps;
        }
        wc_cfg = st.webcam_cfg;
        persist_effects_locked(st);
      }
      sunbeam::webcam::set_config(wc_cfg);
      notify_changed();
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
        st.window_teleport_fx = true;
        st.fast_window_teleport_fx.store(true, std::memory_order_release);
        st.dual_cursor_memory = true;
        st.fast_dual_cursor_memory.store(true, std::memory_order_release);
        st.cursor_teleport_style = sunbeam::cursor_fx::style_t::sun_to_moon;
        st.fast_cursor_teleport_style.store(static_cast<int>(sunbeam::cursor_fx::style_t::sun_to_moon), std::memory_order_release);
        st.window_teleport_style = sunbeam::cursor_fx::window_style_t::curl_dust;
        st.fast_window_teleport_style.store(static_cast<int>(sunbeam::cursor_fx::window_style_t::curl_dust), std::memory_order_release);
        st.window_particle_density = sunbeam::cursor_fx::particle_density_t::medium;
        st.fast_window_particle_density.store(static_cast<int>(sunbeam::cursor_fx::particle_density_t::medium), std::memory_order_release);
        st.window_particle_density_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT;
        st.fast_window_particle_density_percent.store(sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT, std::memory_order_release);
        st.window_particle_size_percent = sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT;
        st.fast_window_particle_size_percent.store(sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT, std::memory_order_release);
        st.virtual_display_cfg = sunbeam::virtual_display::config_t {};
        st.isolated_desktop_cfg = sunbeam::isolated_session::config_t {};
        st.webcam_cfg = sunbeam::webcam::config_t {};
        st.monitor_mover_enabled = true;
        st.monitor_mover_system_menu_companion = true;
        st.on_change_cb = nullptr;
        st.clock_override = nullptr;
        st.settings_path_override.clear();
      }
      sunbeam::cursor_fx::set_enabled(true);
      sunbeam::cursor_fx::set_window_enabled(true);
      sunbeam::cursor_fx::set_dual_cursor_enabled(true);
      sunbeam::cursor_fx::set_style(sunbeam::cursor_fx::style_t::sun_to_moon);
      sunbeam::cursor_fx::set_window_style(sunbeam::cursor_fx::window_style_t::curl_dust);
      sunbeam::cursor_fx::set_window_density_percent(sunbeam::cursor_fx::DEFAULT_WINDOW_DENSITY_PERCENT);
      sunbeam::cursor_fx::set_window_particle_size_percent(sunbeam::cursor_fx::DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT);
      sunbeam::virtual_display::testing::reset();
      sunbeam::isolated_session::testing::reset();
      sunbeam::webcam::testing::reset();
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::settings
