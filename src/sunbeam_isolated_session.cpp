/**
 * @file src/sunbeam_isolated_session.cpp
 * @brief Coordinator and public API for Sunbeam's headless KDE/KWin isolated co-op desktop session.
 */

// local includes
#include "sunbeam_isolated_session.h"

#include "logging.h"
#include "sunbeam_grace_timer.h"
#include "sunbeam_isolated_input.h"
#include "sunbeam_isolated_keymap.h"
#include "sunbeam_isolated_sandbox.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace sunbeam::isolated_session {
  namespace {
    struct runtime_state_t {
      std::mutex mutex;
      config_t config {};
      bool started = false;
      bool running = false;
      std::atomic<bool> fast_active_stream {false};
      int last_width = 1920;
      int last_height = 1080;
      double effective_scale = 1.0;
      std::atomic<int> logical_width {1920};
      std::atomic<int> logical_height {1080};
      std::function<void()> on_state_change;

      // Destruction order: grace_timer stops first, then input_transport disconnects, then sandbox.
      sandbox::controller_t sandbox;
      input::transport_t input_transport;
      sunbeam::grace_timer_t grace_timer;

#ifdef SUNSHINE_TESTS
      std::optional<bool> supported_override;
      std::optional<bool> running_override;
      std::optional<bool> active_stream_override;
#endif
    };

    runtime_state_t &state() {
      static runtime_state_t instance;
      return instance;
    }

    void notify_state_changed() {
      std::function<void()> cb;
      {
        std::lock_guard lg {state().mutex};
        cb = state().on_state_change;
      }
      if (cb) {
        cb();
      }
    }

    void teardown_session_now() {
      auto &st = state();
      st.sandbox.stop_clipboard_bridge();
      st.input_transport.disconnect();
      {
        std::lock_guard lg {st.mutex};
        st.running = false;
        st.fast_active_stream.store(false, std::memory_order_release);
      }
      st.sandbox.teardown_compositor(DEFAULT_SOCKET_NAME);
      notify_state_changed();
    }
  }  // namespace

  // --- Pure testable helpers (delegated to focused modules) ---

  int clamp_grace_seconds(int seconds) {
    if (seconds < 0) {
      return GRACE_KEEP_FOREVER;
    }
    return std::clamp(seconds, MIN_GRACE_SECONDS, MAX_GRACE_SECONDS);
  }

  std::uint32_t map_vk_to_linux_key(std::uint16_t vk_code, bool extended) {
    return keymap::map_vk_to_linux_key(vk_code, extended);
  }

  std::optional<std::uint32_t> map_mouse_button_to_linux(int button) {
    return keymap::map_mouse_button_to_linux(button);
  }

  std::vector<std::uint32_t> utf8_to_xkb_keysyms(std::string_view utf8) {
    return keymap::utf8_to_xkb_keysyms(utf8);
  }

  std::uint64_t fnv1a_64(std::string_view data) {
    constexpr std::uint64_t offset_basis = 14695981039346656037ULL;
    constexpr std::uint64_t prime = 1099511628211ULL;
    std::uint64_t h = offset_basis;
    for (unsigned char c : data) {
      h ^= static_cast<std::uint64_t>(c);
      h *= prime;
    }
    return h;
  }

  std::string build_browser_wrapper_script(
    std::string_view browser_name,
    std::string_view real_binary,
    bool is_firefox,
    std::string_view profile_dir,
    std::string_view flag_file
  ) {
    return sandbox::build_browser_wrapper_script(browser_name, real_binary, is_firefox, profile_dir, flag_file);
  }

  std::string build_isolated_dbus_session_config(
    std::string_view base_session_conf,
    std::string_view override_service_dir
  ) {
    return sandbox::build_isolated_dbus_session_config(base_session_conf, override_service_dir);
  }

  std::pair<double, double> map_abs_to_logical(
    const platf::touch_port_t &tp,
    float x,
    float y,
    int logical_w,
    int logical_h
  ) {
    return keymap::map_abs_to_logical(tp, x, y, logical_w, logical_h);
  }

  // --- Runtime lifecycle & control ---

  void start() {
    auto &st = state();
    bool sep_profile = true;
    {
      std::lock_guard lg {st.mutex};
      if (st.started) {
        return;
      }
      st.started = true;
      sep_profile = st.config.separate_browser_profile;
    }
    st.sandbox.ensure_env_files(sep_profile);
    BOOST_LOG(info) << "Sunbeam isolated session: initialized (supported=" << (is_supported() ? "yes" : "no") << ")";
  }

  void stop() {
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (!st.started) {
        return;
      }
      st.started = false;
      st.fast_active_stream.store(false, std::memory_order_release);
    }
    state().grace_timer.stop();
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    teardown_session_now();
#endif
  }

  bool is_supported() {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().supported_override.has_value()) {
        return *state().supported_override;
      }
    }
#endif
    return state().sandbox.is_supported();
  }

  bool is_running() {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().running_override.has_value()) {
        return *state().running_override;
      }
    }
#endif
    bool marked_running = false;
    {
      std::lock_guard lg {state().mutex};
      marked_running = state().running;
    }
    return marked_running && state().sandbox.is_compositor_alive();
  }

  bool is_active_stream() {
#ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {state().mutex};
      if (state().active_stream_override.has_value()) {
        return *state().active_stream_override;
      }
    }
#endif
    return state().fast_active_stream.load(std::memory_order_acquire);
  }

  std::string active_wayland_display() {
    if (!is_active_stream()) {
      return {};
    }
    return DEFAULT_SOCKET_NAME;
  }

  config_t get_config() {
    std::lock_guard lg {state().mutex};
    return state().config;
  }

  void set_config(const config_t &cfg) {
    config_t normalized = cfg;
    normalized.grace_seconds = clamp_grace_seconds(cfg.grace_seconds);

    bool running_now = false;
    int last_w = 1920;
    int last_h = 1080;
    double eff_scale = 1.0;
    bool scale_changed = false;
    bool clip_changed = false;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      scale_changed = (st.config.scale_mode != normalized.scale_mode);
      clip_changed = (st.config.clipboard_sync != normalized.clipboard_sync);
      st.config = normalized;
      running_now = st.running;
      last_w = st.last_width > 0 ? st.last_width : 1920;
      last_h = st.last_height > 0 ? st.last_height : 1080;
      eff_scale = sunbeam::virtual_display::resolve_scale_factor(normalized.scale_mode, last_w, last_h);
      st.effective_scale = eff_scale;
      st.logical_width.store(std::max(1, static_cast<int>(std::lround(last_w / eff_scale))), std::memory_order_release);
      st.logical_height.store(std::max(1, static_cast<int>(std::lround(last_h / eff_scale))), std::memory_order_release);
    }

    auto &st = state();
    st.sandbox.sync_browser_profile_flag_file(normalized.separate_browser_profile);
    if (running_now) {
      if (scale_changed) {
        st.sandbox.configure_output(DEFAULT_SOCKET_NAME, last_w, last_h, eff_scale);
      }
      if (clip_changed) {
        if (normalized.clipboard_sync) {
          st.sandbox.start_clipboard_bridge_if_enabled(DEFAULT_SOCKET_NAME, true, true);
        } else {
          st.sandbox.stop_clipboard_bridge();
        }
      }
    }
    notify_state_changed();
  }

  status_t get_status() {
    auto &st = state();
    status_t out;
    out.supported = is_supported();
    out.active_stream = is_active_stream();
    out.running = is_running();
    std::lock_guard lg {st.mutex};
    out.socket_name = DEFAULT_SOCKET_NAME;
    out.grace_seconds = st.config.grace_seconds;
    out.clipboard_sync = st.config.clipboard_sync;
    out.separate_browser_profile = st.config.separate_browser_profile;
    out.scale_mode = st.config.scale_mode;
    out.effective_scale = st.effective_scale;
    return out;
  }

  void set_state_change_callback(std::function<void()> cb) {
    std::lock_guard lg {state().mutex};
    state().on_state_change = std::move(cb);
  }

  void on_session_start(int width, int height) {
    if (!is_supported()) {
      BOOST_LOG(warning) << "Sunbeam isolated session: requested but not supported on this host";
      return;
    }

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    const int eff_w = width > 0 ? width : 1920;
    const int eff_h = height > 0 ? height : 1080;
    config_t cfg;
    bool was_running = false;
    double eff_scale = 1.0;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      cfg = st.config;
      st.grace_timer.cancel();
      st.last_width = eff_w;
      st.last_height = eff_h;
      eff_scale = sunbeam::virtual_display::resolve_scale_factor(cfg.scale_mode, eff_w, eff_h);
      st.effective_scale = eff_scale;
      st.logical_width.store(std::max(1, static_cast<int>(std::lround(eff_w / eff_scale))), std::memory_order_release);
      st.logical_height.store(std::max(1, static_cast<int>(std::lround(eff_h / eff_scale))), std::memory_order_release);
      was_running = st.running;
    }

    auto &st = state();
    const bool reusing = was_running && st.sandbox.is_compositor_alive();
    if (!reusing && was_running) {
      std::lock_guard lg {st.mutex};
      st.running = false;
    }

    st.sandbox.ensure_env_files(cfg.separate_browser_profile);

    if (reusing) {
      BOOST_LOG(info) << "Sunbeam isolated session: reusing headless KWin session for " << eff_w << "x" << eff_h;
      st.sandbox.configure_output(DEFAULT_SOCKET_NAME, eff_w, eff_h, eff_scale);
    } else {
      if (!st.sandbox.spawn_compositor(DEFAULT_SOCKET_NAME, eff_w, eff_h, eff_scale)) {
        teardown_session_now();
        return;
      }
      {
        std::lock_guard lg {st.mutex};
        st.running = true;
      }
    }

    if (!st.input_transport.connect(DEFAULT_SOCKET_NAME)) {
      BOOST_LOG(warning) << "Sunbeam isolated session: continuing without fake_input client";
    }
    st.sandbox.start_clipboard_bridge_if_enabled(DEFAULT_SOCKET_NAME, cfg.clipboard_sync, true);
    st.fast_active_stream.store(true, std::memory_order_release);
    notify_state_changed();
#else
    (void) width;
    (void) height;
#endif
  }

  void on_stream_detached() {
    if (state().fast_active_stream.exchange(false, std::memory_order_acq_rel)) {
      BOOST_LOG(info) << "Sunbeam isolated session: stream detached (keeping session state)";
      notify_state_changed();
    }
  }

  void on_session_stop(bool force_close) {
    state().fast_active_stream.store(false, std::memory_order_release);
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    bool teardown_now = false;
    int grace = DEFAULT_GRACE_SECONDS;
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      grace = st.config.grace_seconds;
      if (force_close || grace == 0) {
        st.grace_timer.cancel();
        teardown_now = true;
      } else if (grace < 0) {
        BOOST_LOG(info) << "Sunbeam isolated session: keeping headless session alive in background";
      } else {
        st.grace_timer.schedule(std::chrono::seconds(grace), []() {
          if (!state().fast_active_stream.load(std::memory_order_acquire)) {
            teardown_session_now();
          }
        });
        BOOST_LOG(info) << "Sunbeam isolated session: stopping headless session in " << grace << "s unless resumed";
      }
    }
    if (teardown_now) {
      teardown_session_now();
    } else {
      notify_state_changed();
    }
#else
    (void) force_close;
#endif
  }

  void stop_session_now() {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
    {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.grace_timer.cancel();
      st.fast_active_stream.store(false, std::memory_order_release);
    }
    teardown_session_now();
#endif
  }

  // --- Isolated Wayland input injection ---

  void move_mouse(int dx, int dy) {
    state().input_transport.move_mouse(dx, dy);
  }

  void abs_mouse(const platf::touch_port_t &tp, float x, float y) {
    auto &st = state();
    st.input_transport.abs_mouse(
      tp,
      x,
      y,
      st.logical_width.load(std::memory_order_acquire),
      st.logical_height.load(std::memory_order_acquire)
    );
  }

  void button_mouse(int button, bool release) {
    state().input_transport.button_mouse(button, release);
  }

  void scroll(int high_res_distance) {
    state().input_transport.scroll(high_res_distance);
  }

  void hscroll(int high_res_distance) {
    state().input_transport.hscroll(high_res_distance);
  }

  void keyboard_update(std::uint16_t modcode, bool release, std::uint8_t flags, bool extended) {
    state().input_transport.keyboard_update(modcode, release, flags, extended);
  }

  void unicode(const char *utf8, int size) {
    state().input_transport.unicode(utf8, size);
  }

  void touch_update(const platf::touch_port_t &tp, const platf::touch_input_t &touch) {
    auto &st = state();
    st.input_transport.touch_update(
      tp,
      touch,
      st.logical_width.load(std::memory_order_acquire),
      st.logical_height.load(std::memory_order_acquire)
    );
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_supported_override(std::optional<bool> supported) {
      std::lock_guard lg {state().mutex};
      state().supported_override = supported;
    }

    void set_running_override(std::optional<bool> running) {
      std::lock_guard lg {state().mutex};
      state().running_override = running;
    }

    void set_active_stream_override(std::optional<bool> active_stream) {
      std::lock_guard lg {state().mutex};
      state().active_stream_override = active_stream;
    }

    void reset() {
      std::lock_guard lg {state().mutex};
      state().config = config_t {};
      state().running = false;
      state().fast_active_stream.store(false, std::memory_order_release);
      state().last_width = 1920;
      state().last_height = 1080;
      state().effective_scale = 1.0;
      state().logical_width.store(1920, std::memory_order_release);
      state().logical_height.store(1080, std::memory_order_release);
      state().grace_timer.cancel();
      state().supported_override.reset();
      state().running_override.reset();
      state().active_stream_override.reset();
      state().on_state_change = nullptr;
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::isolated_session
