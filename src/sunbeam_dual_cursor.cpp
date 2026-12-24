/**
 * @file src/sunbeam_dual_cursor.cpp
 * @brief Dual Cursor Memory state machine, geometry helpers, and lock-free pointer hot-path runtime.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  #include <wayland-client.h>
  #include <fake-input.h>
#endif

// local includes
#include "logging.h"
#include "sunbeam_dual_cursor.h"

namespace sunbeam::dual_cursor {
  bool is_valid_rect(const rect_t &r) {
    return r.width > 0.0 && r.height > 0.0;
  }

  point_t rect_center(const rect_t &r) {
    return {
      r.x + r.width * 0.5,
      r.y + r.height * 0.5,
    };
  }

  point_t clamp_point_to_rect(point_t p, const rect_t &r) {
    if (!is_valid_rect(r)) {
      return p;
    }
    return {
      std::clamp(p.x, r.x, r.x + r.width),
      std::clamp(p.y, r.y, r.y + r.height),
    };
  }

  void state_t::reset_session(std::string_view output_name) {
    target_output.assign(output_name);
    target_rect = {};
    desktop_rect = {};
    last_desk_pos.reset();
    last_stream_pos.reset();
    stream_anchor_pos.reset();
    last_stream_seen_pos.reset();
    owner = owner_t::unknown;
    last_stream_input_ms = 0;
    suppress_until_ms = 0;
    desk_accum_dist = 0.0;
  }

  std::optional<point_t> state_t::on_stream_input(std::int64_t now_ms, std::optional<point_t> abs_pos) {
    last_stream_input_ms = now_ms;
    desk_accum_dist = 0.0;

    if (abs_pos.has_value()) {
      last_stream_pos = *abs_pos;
      stream_anchor_pos = *abs_pos;
      last_stream_seen_pos = *abs_pos;
      owner = owner_t::stream;
      return std::nullopt;
    }

    if (enabled && owner == owner_t::desk) {
      point_t target {};
      if (last_stream_pos.has_value()) {
        target = *last_stream_pos;
      } else if (is_valid_rect(target_rect)) {
        target = rect_center(target_rect);
      } else {
        owner = owner_t::stream;
        return std::nullopt;
      }
      last_stream_pos = target;
      stream_anchor_pos = target;
      last_stream_seen_pos = target;
      owner = owner_t::stream;
      suppress_until_ms = now_ms + WARP_SUPPRESS_MS;
      return target;
    }

    if (owner == owner_t::unknown || owner == owner_t::desk_on_stream) {
      owner = owner_t::stream;
    }
    return std::nullopt;
  }

  state_t::snap_event_t state_t::on_kwin_cursor_moved(
    std::int64_t now_ms,
    std::string_view screen_name,
    point_t pos,
    bool was_edge_crossing_to_stream,
    const rect_t &target_r,
    const rect_t &desktop_r
  ) {
    if (is_valid_rect(target_r)) {
      target_rect = target_r;
    }
    if (is_valid_rect(desktop_r)) {
      desktop_rect = desktop_r;
    }

    if (now_ms < suppress_until_ms) {
      if (screen_name == target_output) {
        last_stream_seen_pos = pos;
      } else if (!screen_name.empty()) {
        last_desk_pos = pos;
      }
      return {};
    }

    if (target_output.empty()) {
      return {};
    }

    if (screen_name != target_output) {
      if (!screen_name.empty()) {
        last_desk_pos = pos;
        desk_accum_dist = 0.0;
        owner = owner_t::desk;
      }
      return {};
    }

    // Cursor is on target_output (Virtual-Stream).
    if (was_edge_crossing_to_stream) {
      owner = owner_t::desk_on_stream;
      desk_accum_dist = 0.0;
      last_stream_seen_pos = pos;
      return {};
    }

    if (now_ms - last_stream_input_ms <= STREAM_INPUT_HOLD_MS) {
      owner = owner_t::stream;
      last_stream_pos = pos;
      stream_anchor_pos = pos;
      last_stream_seen_pos = pos;
      desk_accum_dist = 0.0;
      return {};
    }

    if (enabled && owner == owner_t::stream && last_desk_pos.has_value()) {
      if (last_stream_seen_pos.has_value()) {
        desk_accum_dist += std::hypot(
          pos.x - last_stream_seen_pos->x,
          pos.y - last_stream_seen_pos->y
        );
      }
      last_stream_seen_pos = pos;
      if (desk_accum_dist >= DESK_SNAP_THRESHOLD_PX) {
        const point_t from = stream_anchor_pos.value_or(pos);
        const point_t to = *last_desk_pos;
        last_stream_pos = from;
        owner = owner_t::desk;
        desk_accum_dist = 0.0;
        suppress_until_ms = now_ms + WARP_SUPPRESS_MS;
        return {true, from, to};
      }
      return {};
    }

    last_stream_seen_pos = pos;
    return {};
  }

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  namespace {
    std::int64_t steady_now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
      ).count();
    }

    struct runtime_t {
      std::atomic<bool> fast_session_active {false};
      std::atomic<bool> fast_enabled {true};

      // Dedicated mutex to keep 1000Hz pointer input completely off the KWin reconcile mutex.
      std::mutex dual_cursor_mutex;
      state_t state {};

      std::mutex desk_warp_cb_mutex;
      desk_warp_callback_t desk_warp_cb;

#ifdef SUNSHINE_BUILD_KWIN
      std::mutex desk_wl_mutex;
      struct wl_display *desk_dpy = nullptr;
      struct wl_registry *desk_reg = nullptr;
      struct org_kde_kwin_fake_input *desk_fi = nullptr;
      uint32_t desk_fi_ver = 0;
      bool desk_fi_failed = false;
#endif
    };

    runtime_t &rt() {
      static runtime_t instance;
      return instance;
    }

#ifdef SUNSHINE_BUILD_KWIN
    void on_desk_wl_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
      auto *st = static_cast<runtime_t *>(data);
      if (std::strcmp(iface, org_kde_kwin_fake_input_interface.name) == 0) {
        st->desk_fi_ver = std::min<uint32_t>(ver, 6);
        st->desk_fi = static_cast<struct org_kde_kwin_fake_input *>(
          wl_registry_bind(reg, name, &org_kde_kwin_fake_input_interface, st->desk_fi_ver)
        );
      }
    }

    void on_desk_wl_remove(void * /*data*/, struct wl_registry * /*reg*/, uint32_t /*name*/) {}

    constexpr struct wl_registry_listener k_desk_wl_listener {
      on_desk_wl_global,
      on_desk_wl_remove,
    };

    void close_desk_fake_input(runtime_t &st) {
      std::lock_guard wlg {st.desk_wl_mutex};
      if (st.desk_fi) {
        if (st.desk_fi_ver >= 5) {
          org_kde_kwin_fake_input_destroy(st.desk_fi);
        }
        st.desk_fi = nullptr;
      }
      st.desk_fi_ver = 0;
      if (st.desk_reg) {
        wl_registry_destroy(st.desk_reg);
        st.desk_reg = nullptr;
      }
      if (st.desk_dpy) {
        wl_display_disconnect(st.desk_dpy);
        st.desk_dpy = nullptr;
      }
      st.desk_fi_failed = false;
    }

    bool try_desk_fake_input_warp(runtime_t &st, point_t to) {
      std::lock_guard wlg {st.desk_wl_mutex};
      if (st.desk_fi_failed) {
        return false;
      }
      if (!st.desk_dpy) {
        const char *wl = std::getenv("WAYLAND_DISPLAY");
        if (!wl || wl[0] == '\0') {
          st.desk_fi_failed = true;
          return false;
        }
        st.desk_dpy = wl_display_connect(wl);
        if (!st.desk_dpy) {
          st.desk_fi_failed = true;
          return false;
        }
        st.desk_reg = wl_display_get_registry(st.desk_dpy);
        wl_registry_add_listener(st.desk_reg, &k_desk_wl_listener, &st);
        wl_display_roundtrip(st.desk_dpy);
        if (!st.desk_fi || st.desk_fi_ver < 3) {
          if (st.desk_fi && st.desk_fi_ver >= 5) {
            org_kde_kwin_fake_input_destroy(st.desk_fi);
          }
          st.desk_fi = nullptr;
          wl_registry_destroy(st.desk_reg);
          st.desk_reg = nullptr;
          wl_display_disconnect(st.desk_dpy);
          st.desk_dpy = nullptr;
          st.desk_fi_failed = true;
          return false;
        }
        org_kde_kwin_fake_input_authenticate(st.desk_fi, "Sunbeam", "Dual Cursor Memory warp");
        wl_display_flush(st.desk_dpy);
      }
      org_kde_kwin_fake_input_pointer_motion_absolute(
        st.desk_fi,
        wl_fixed_from_double(to.x),
        wl_fixed_from_double(to.y)
      );
      if (wl_display_flush(st.desk_dpy) < 0) {
        st.desk_fi_failed = true;
        return false;
      }
      return true;
    }
#endif

    void execute_desk_warp(runtime_t &st, point_t to, rect_t desktop_rect) {
#ifdef SUNSHINE_BUILD_KWIN
      if (try_desk_fake_input_warp(st, to)) {
        return;
      }
#endif
      desk_warp_callback_t cb;
      {
        std::lock_guard lg {st.desk_warp_cb_mutex};
        cb = st.desk_warp_cb;
      }
      if (cb) {
        cb(to, desktop_rect);
      }
    }
  }  // namespace

  void set_session_active(std::string_view target_output) {
    auto &st = rt();
    {
      std::lock_guard lg {st.dual_cursor_mutex};
      st.state.reset_session(target_output);
      st.state.enabled = st.fast_enabled.load(std::memory_order_acquire);
    }
    st.fast_session_active.store(!target_output.empty(), std::memory_order_release);
  }

  void clear_session() {
    auto &st = rt();
    st.fast_session_active.store(false, std::memory_order_release);
    std::lock_guard lg {st.dual_cursor_mutex};
    st.state.reset_session({});
  }

  bool is_session_active() {
    return rt().fast_session_active.load(std::memory_order_acquire);
  }

  void set_enabled(bool enabled) {
    auto &st = rt();
    {
      std::lock_guard lg {st.dual_cursor_mutex};
      st.state.enabled = enabled;
    }
    st.fast_enabled.store(enabled, std::memory_order_release);
  }

  bool is_enabled() {
    return rt().fast_enabled.load(std::memory_order_acquire);
  }

  void set_desk_warp_callback(desk_warp_callback_t cb) {
    auto &st = rt();
    std::lock_guard lg {st.desk_warp_cb_mutex};
    st.desk_warp_cb = std::move(cb);
  }

  void notify_stream_pointer_abs(double global_x, double global_y) {
    auto &st = rt();
    if (!st.fast_session_active.load(std::memory_order_acquire)) {
      return;
    }
    std::lock_guard lg {st.dual_cursor_mutex};
    (void) st.state.on_stream_input(steady_now_ms(), point_t {global_x, global_y});
  }

  std::optional<point_t> notify_stream_pointer_activity() {
    auto &st = rt();
    if (!st.fast_session_active.load(std::memory_order_acquire)) {
      return std::nullopt;
    }
    std::lock_guard lg {st.dual_cursor_mutex};
    return st.state.on_stream_input(steady_now_ms(), std::nullopt);
  }

  state_t::snap_event_t report_host_cursor(const host_cursor_report_t &report) {
    auto &st = rt();
    state_t::snap_event_t snap {};
    rect_t desktop_rect = report.desktop_rect;
    {
      std::lock_guard lg {st.dual_cursor_mutex};
      snap = st.state.on_kwin_cursor_moved(
        steady_now_ms(),
        report.screen_name,
        report.pos,
        report.was_edge_crossing_to_stream,
        report.target_rect,
        desktop_rect
      );
      if (!is_valid_rect(desktop_rect)) {
        desktop_rect = st.state.desktop_rect;
      }
    }

    if (snap.snap_to_desk) {
      BOOST_LOG(info) << "Sunbeam dual cursor: snapping desk cursor "
                      << static_cast<int>(snap.from.x) << "," << static_cast<int>(snap.from.y)
                      << " -> " << static_cast<int>(snap.to.x) << "," << static_cast<int>(snap.to.y);
      execute_desk_warp(st, snap.to, desktop_rect);
    }
    return snap;
  }

  void shutdown_transport() {
#ifdef SUNSHINE_BUILD_KWIN
    close_desk_fake_input(rt());
#endif
  }
#else
  namespace {
    std::atomic<bool> g_enabled {true};
  }  // namespace

  void set_session_active(std::string_view /*target_output*/) {}

  void clear_session() {}

  bool is_session_active() {
    return false;
  }

  void set_enabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_release);
  }

  bool is_enabled() {
    return g_enabled.load(std::memory_order_acquire);
  }

  void set_desk_warp_callback(desk_warp_callback_t /*cb*/) {}

  void notify_stream_pointer_abs(double /*global_x*/, double /*global_y*/) {}

  std::optional<point_t> notify_stream_pointer_activity() {
    return std::nullopt;
  }

  state_t::snap_event_t report_host_cursor(const host_cursor_report_t & /*report*/) {
    return {};
  }

  void shutdown_transport() {}
#endif
}  // namespace sunbeam::dual_cursor
