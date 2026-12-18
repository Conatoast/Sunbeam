/**
 * @file src/sunbeam_text_input.cpp
 * @brief Host-side text-field detection and Sunbeam 0x5510 control-channel notifications.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

// local includes
#include "logging.h"
#include "sunbeam_text_input.h"

#ifdef __linux__
  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif
  #ifdef SUNBEAM_HAS_ATSPI
    #include <atspi/atspi.h>
  #endif
#elif defined(_WIN32)
  #include <windows.h>
  #include <objbase.h>
  #include <uiautomation.h>
#endif

using namespace std::chrono_literals;

namespace sunbeam::text_input {
  namespace {
    constexpr auto DEFAULT_DEBOUNCE = 80ms;
#ifdef __linux__
    constexpr auto ATSPI_FRESH_WINDOW = 300ms;
#endif

    struct worker_state_t {
      std::mutex mutex;
      std::condition_variable cv;
      bool running = false;
      bool pending_click = false;
      std::chrono::steady_clock::time_point click_deadline {};
      std::chrono::milliseconds debounce_delay = DEFAULT_DEBOUNCE;

      int display_top = 0;
      int display_height = 0;
      std::uint16_t seq = 0;

      sender_fn sender;
#ifdef SUNSHINE_TESTS
      probe_fn test_probe;
#endif

      std::thread worker_thread;

#ifdef __linux__
      struct atspi_cache_t {
        bool valid = false;
        bool editable = false;
        bool has_y = false;
        int y = 0;
        std::chrono::steady_clock::time_point updated_at {};
        void *last_source = nullptr;
      } atspi;

  #ifdef SUNBEAM_HAS_ATSPI
      std::thread atspi_thread;
      std::mutex loop_mutex;
      GMainContext *atspi_ctx = nullptr;
      GMainLoop *atspi_loop = nullptr;
      bool atspi_stop_requested = false;
  #endif

  #ifdef SUNBEAM_HAS_GIO
      GDBusConnection *dbus_conn = nullptr;
      bool dbus_warned = false;
  #endif
#endif
    };

    worker_state_t &state() {
      static worker_state_t instance;
      return instance;
    }

#ifdef __linux__
  #ifdef SUNBEAM_HAS_ATSPI
    bool is_accessible_editable(AtspiAccessible *obj) {
      if (!obj) {
        return false;
      }

      GError *err = nullptr;
      AtspiRole role = atspi_accessible_get_role(obj, &err);
      if (err) {
        g_error_free(err);
        err = nullptr;
      }

      AtspiStateSet *states = atspi_accessible_get_state_set(obj);
      bool has_read_only = false;
      bool has_editable = false;
      if (states) {
        has_read_only = atspi_state_set_contains(states, ATSPI_STATE_READ_ONLY);
        has_editable = atspi_state_set_contains(states, ATSPI_STATE_EDITABLE);
        g_object_unref(states);
      }

      if (has_read_only) {
        return false;
      }
      if (has_editable) {
        return true;
      }
      return role == ATSPI_ROLE_ENTRY ||
             role == ATSPI_ROLE_PASSWORD_TEXT ||
             role == ATSPI_ROLE_TERMINAL;
    }

    bool extract_atspi_y(AtspiAccessible *obj, int caret_offset_hint, int &out_y) {
      if (!obj) {
        return false;
      }

      AtspiText *text_iface = atspi_accessible_get_text_iface(obj);
      if (text_iface) {
        gint offset = caret_offset_hint;
        if (offset < 0) {
          GError *err = nullptr;
          offset = atspi_text_get_caret_offset(text_iface, &err);
          if (err) {
            g_error_free(err);
            offset = -1;
          }
        }
        if (offset >= 0) {
          GError *err = nullptr;
          AtspiRect *rect = atspi_text_get_character_extents(text_iface, offset, ATSPI_COORD_TYPE_SCREEN, &err);
          if (err) {
            g_error_free(err);
          }
          if (rect) {
            bool ok = rect->height > 0 && rect->y >= -10000;
            if (ok) {
              out_y = rect->y + rect->height / 2;
            }
            g_free(rect);
            if (ok) {
              g_object_unref(text_iface);
              return true;
            }
          }
        }
        g_object_unref(text_iface);
      }

      AtspiComponent *comp = atspi_accessible_get_component_iface(obj);
      if (comp) {
        GError *err = nullptr;
        AtspiRect *rect = atspi_component_get_extents(comp, ATSPI_COORD_TYPE_SCREEN, &err);
        if (err) {
          g_error_free(err);
        }
        bool ok = false;
        if (rect) {
          if (rect->height > 0 && rect->y >= -10000) {
            out_y = rect->y + rect->height / 2;
            ok = true;
          }
          g_free(rect);
        }
        g_object_unref(comp);
        return ok;
      }

      return false;
    }

    void on_atspi_event(AtspiEvent *event, void *user_data) {
      if (!event) {
        return;
      }
      auto &st = *static_cast<worker_state_t *>(user_data);

      if (event->source && event->type) {
        const std::string_view type_sv {event->type};
        if (type_sv == "object:state-changed:focused" && event->detail1 == 0) {
          std::lock_guard lg {st.mutex};
          if (st.atspi.last_source == event->source) {
            st.atspi.editable = false;
            st.atspi.updated_at = std::chrono::steady_clock::now();
          }
        } else if (type_sv == "focus:" ||
                   (type_sv == "object:state-changed:focused" && event->detail1 != 0) ||
                   type_sv == "object:text-caret-moved") {
          const bool editable = is_accessible_editable(event->source);
          int y = 0;
          bool has_y = false;
          if (editable) {
            const int hint = (type_sv == "object:text-caret-moved") ? event->detail1 : -1;
            has_y = extract_atspi_y(event->source, hint, y);
          }

          std::lock_guard lg {st.mutex};
          st.atspi.valid = true;
          st.atspi.editable = editable;
          st.atspi.has_y = has_y;
          if (has_y) {
            st.atspi.y = y;
          }
          st.atspi.updated_at = std::chrono::steady_clock::now();
          st.atspi.last_source = event->source;
        }
      }

      g_boxed_free(ATSPI_TYPE_EVENT, event);
    }

    void run_atspi_loop() {
      auto &st = state();
      GMainContext *ctx = g_main_context_new();
      GMainLoop *loop = g_main_loop_new(ctx, FALSE);
      g_main_context_push_thread_default(ctx);
      atspi_set_main_context(ctx);

      {
        std::lock_guard lg {st.loop_mutex};
        if (st.atspi_stop_requested) {
          g_main_context_pop_thread_default(ctx);
          g_main_loop_unref(loop);
          g_main_context_unref(ctx);
          return;
        }
        st.atspi_ctx = ctx;
        st.atspi_loop = loop;
      }

      int init_rc = atspi_init();
      if (!atspi_is_initialized() && init_rc != 0) {
        BOOST_LOG(info) << "Sunbeam AT-SPI2 unavailable (init code " << init_rc << "); falling back to KWin D-Bus";
        std::lock_guard lg {st.loop_mutex};
        st.atspi_loop = nullptr;
        st.atspi_ctx = nullptr;
        g_main_context_pop_thread_default(ctx);
        g_main_loop_unref(loop);
        g_main_context_unref(ctx);
        return;
      }

      AtspiEventListener *listener = atspi_event_listener_new(on_atspi_event, &st, nullptr);
      const char *events[] = {
        "object:state-changed:focused",
        "focus:",
        "object:text-caret-moved",
      };
      for (const char *ev : events) {
        GError *err = nullptr;
        if (!atspi_event_listener_register(listener, ev, &err)) {
          BOOST_LOG(warning) << "Sunbeam failed to register AT-SPI2 listener for " << ev
                             << ": " << (err ? err->message : "unknown error");
          if (err) {
            g_error_free(err);
          }
        }
      }

      BOOST_LOG(info) << "Sunbeam AT-SPI2 focus listener active";
      g_main_loop_run(loop);

      for (const char *ev : events) {
        GError *err = nullptr;
        atspi_event_listener_deregister(listener, ev, &err);
        if (err) {
          g_error_free(err);
        }
      }
      g_object_unref(listener);

      {
        std::lock_guard lg {st.loop_mutex};
        st.atspi_loop = nullptr;
        st.atspi_ctx = nullptr;
      }
      g_main_context_pop_thread_default(ctx);
      g_main_loop_unref(loop);
      g_main_context_unref(ctx);
    }
  #endif  // SUNBEAM_HAS_ATSPI

  #ifdef SUNBEAM_HAS_GIO
    bool query_kwin_virtual_keyboard(worker_state_t &st, bool &out_active, bool &out_supports_text_input) {
      out_active = false;
      out_supports_text_input = false;

      if (!st.dbus_conn) {
        GError *err = nullptr;
        st.dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!st.dbus_conn) {
          if (!st.dbus_warned) {
            BOOST_LOG(info) << "Sunbeam session D-Bus unavailable: " << (err ? err->message : "unknown error");
            st.dbus_warned = true;
          }
          if (err) {
            g_error_free(err);
          }
          return false;
        }
      }

      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        st.dbus_conn,
        "org.kde.KWin",
        "/VirtualKeyboard",
        "org.freedesktop.DBus.Properties",
        "GetAll",
        g_variant_new("(s)", "org.kde.kwin.VirtualKeyboard"),
        G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE,
        150,
        nullptr,
        &err
      );
      if (!reply) {
        if (!st.dbus_warned) {
          BOOST_LOG(debug) << "Sunbeam KWin VirtualKeyboard query failed: " << (err ? err->message : "unknown error");
          st.dbus_warned = true;
        }
        if (err) {
          g_error_free(err);
        }
        return false;
      }

      GVariant *props = nullptr;
      g_variant_get(reply, "(@a{sv})", &props);
      if (props) {
        gboolean active = FALSE;
        gboolean supports = FALSE;
        if (g_variant_lookup(props, "active", "b", &active)) {
          out_active = (active != FALSE);
        }
        if (g_variant_lookup(props, "activeClientSupportsTextInput", "b", &supports)) {
          out_supports_text_input = (supports != FALSE);
        }
        g_variant_unref(props);
      }
      g_variant_unref(reply);
      return true;
    }
  #endif  // SUNBEAM_HAS_GIO

    detection_result_t probe_linux(worker_state_t &st) {
      detection_result_t result;

      bool atspi_fresh = false;
      bool atspi_editable = false;
      bool atspi_has_y = false;
      int atspi_y = 0;
      {
        std::lock_guard lg {st.mutex};
        if (st.atspi.valid) {
          const auto age = std::chrono::steady_clock::now() - st.atspi.updated_at;
          atspi_fresh = (age <= ATSPI_FRESH_WINDOW);
          atspi_editable = st.atspi.editable;
          atspi_has_y = st.atspi.has_y;
          atspi_y = st.atspi.y;
        }
      }

      bool kwin_ok = false;
      bool kwin_active = false;
      bool kwin_supports = false;
  #ifdef SUNBEAM_HAS_GIO
      kwin_ok = query_kwin_virtual_keyboard(st, kwin_active, kwin_supports);
  #endif
      const bool kwin_text_input = kwin_ok && kwin_active && kwin_supports;

      if (atspi_fresh) {
        result.active = atspi_editable;
      } else {
        result.active = kwin_text_input;
      }

      if (result.active && atspi_has_y) {
        result.has_caret_y = true;
        result.caret_y = atspi_y;
      }

      BOOST_LOG(debug) << "Sunbeam text_input probe [linux]: atspi_fresh=" << atspi_fresh
                       << " atspi_editable=" << atspi_editable
                       << " kwin_ok=" << kwin_ok
                       << " kwin_active=" << kwin_active
                       << " kwin_supports=" << kwin_supports
                       << " -> active=" << result.active
                       << " has_y=" << result.has_caret_y
                       << " y=" << result.caret_y;
      return result;
    }

#elif defined(_WIN32)
    class uia_holder_t {
    public:
      uia_holder_t() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_initialized_ = SUCCEEDED(hr);
        if (com_initialized_ || hr == RPC_E_CHANGED_MODE) {
          CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void **>(&uia_));
        }
      }

      ~uia_holder_t() {
        if (uia_) {
          uia_->Release();
          uia_ = nullptr;
        }
        if (com_initialized_) {
          CoUninitialize();
        }
      }

      IUIAutomation *get() const {
        return uia_;
      }

    private:
      bool com_initialized_ = false;
      IUIAutomation *uia_ = nullptr;
    };

    bool query_uia_focused(IUIAutomation *uia, bool &out_editable, bool &out_has_rect, int &out_y) {
      out_editable = false;
      out_has_rect = false;
      if (!uia) {
        return false;
      }

      IUIAutomationElement *elem = nullptr;
      if (FAILED(uia->GetFocusedElement(&elem)) || !elem) {
        return false;
      }

      BOOL is_enabled = TRUE;
      if (SUCCEEDED(elem->get_CurrentIsEnabled(&is_enabled)) && !is_enabled) {
        elem->Release();
        return true;
      }

      bool editable = false;
      VARIANT var;
      VariantInit(&var);

  #ifdef UIA_IsTextEditPatternAvailablePropertyId
      if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsTextEditPatternAvailablePropertyId, &var)) &&
          var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
        editable = true;
      }
      VariantClear(&var);
  #endif

      if (!editable) {
        CONTROLTYPEID ctrl_type = 0;
        if (SUCCEEDED(elem->get_CurrentControlType(&ctrl_type))) {
          if (ctrl_type == UIA_EditControlTypeId || ctrl_type == UIA_DocumentControlTypeId) {
            bool read_only = false;
            if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_ValueIsReadOnlyPropertyId, &var)) &&
                var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
              read_only = true;
            }
            VariantClear(&var);
            editable = !read_only;
          }
        }
      }

      if (!editable) {
        bool has_value = false;
        if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsValuePatternAvailablePropertyId, &var)) &&
            var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
          has_value = true;
        }
        VariantClear(&var);

        bool has_text = false;
        if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_IsTextPatternAvailablePropertyId, &var)) &&
            var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
          has_text = true;
        }
        VariantClear(&var);

        if (has_value && has_text) {
          bool read_only = false;
          if (SUCCEEDED(elem->GetCurrentPropertyValue(UIA_ValueIsReadOnlyPropertyId, &var)) &&
              var.vt == VT_BOOL && var.boolVal == VARIANT_TRUE) {
            read_only = true;
          }
          VariantClear(&var);
          editable = !read_only;
        }
      }

      out_editable = editable;
      if (editable) {
        RECT rect {};
        if (SUCCEEDED(elem->get_CurrentBoundingRectangle(&rect)) && rect.bottom > rect.top) {
          out_has_rect = true;
          out_y = static_cast<int>((rect.top + rect.bottom) / 2);
        }
      }

      elem->Release();
      return true;
    }

    detection_result_t probe_windows(IUIAutomation *uia) {
      detection_result_t result;

      GUITHREADINFO gui {};
      gui.cbSize = sizeof(gui);
      if (GetGUIThreadInfo(0, &gui) && gui.hwndCaret) {
        if (gui.rcCaret.bottom > gui.rcCaret.top || gui.rcCaret.right > gui.rcCaret.left) {
          POINT pt {gui.rcCaret.left, (gui.rcCaret.top + gui.rcCaret.bottom) / 2};
          if (ClientToScreen(gui.hwndCaret, &pt)) {
            result.active = true;
            result.has_caret_y = true;
            result.caret_y = static_cast<int>(pt.y);
          }
        }
      }

      bool uia_editable = false;
      bool uia_has_y = false;
      int uia_y = 0;
      if (query_uia_focused(uia, uia_editable, uia_has_y, uia_y)) {
        if (uia_editable) {
          result.active = true;
          if (!result.has_caret_y && uia_has_y) {
            result.has_caret_y = true;
            result.caret_y = uia_y;
          }
        }
      }

      CURSORINFO ci {};
      ci.cbSize = sizeof(ci);
      if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
        if (!result.active && ci.hCursor == LoadCursor(nullptr, IDC_IBEAM)) {
          result.active = true;
        }
        if (result.active && !result.has_caret_y) {
          result.has_caret_y = true;
          result.caret_y = static_cast<int>(ci.ptScreenPos.y);
        }
        if (result.has_caret_y) {
          POINT pt {ci.ptScreenPos.x, static_cast<LONG>(result.caret_y)};
          HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
          MONITORINFO mi {};
          mi.cbSize = sizeof(mi);
          if (mon && GetMonitorInfo(mon, &mi)) {
            result.has_display_override = true;
            result.display_top_override = static_cast<int>(mi.rcMonitor.top);
            result.display_height_override = static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top);
          }
        }
      }

      return result;
    }
#endif

    void worker_loop() {
      auto &st = state();
#ifdef _WIN32
      uia_holder_t uia_holder;
#endif

      while (true) {
        {
          std::unique_lock ul {st.mutex};
          st.cv.wait(ul, [&st] {
            return !st.running || st.pending_click;
          });
          if (!st.running) {
            break;
          }
          while (st.running && st.pending_click) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= st.click_deadline) {
              break;
            }
            st.cv.wait_until(ul, st.click_deadline);
          }
          if (!st.running) {
            break;
          }
          if (!st.pending_click) {
            continue;
          }
          st.pending_click = false;
        }

        sender_fn sender_copy;
        int display_top = 0;
        int display_height = 0;
#ifdef SUNSHINE_TESTS
        probe_fn test_probe_copy;
#endif
        {
          std::lock_guard lg {st.mutex};
          sender_copy = st.sender;
          display_top = st.display_top;
          display_height = st.display_height;
#ifdef SUNSHINE_TESTS
          test_probe_copy = st.test_probe;
#endif
        }

        if (!sender_copy) {
          continue;
        }

        detection_result_t det;
#ifdef SUNSHINE_TESTS
        if (test_probe_copy) {
          det = test_probe_copy();
        } else
#endif
        {
#ifdef __linux__
          det = probe_linux(st);
#elif defined(_WIN32)
          det = probe_windows(uia_holder.get());
#endif
        }

        if (det.has_display_override && det.display_height_override > 0) {
          display_top = det.display_top_override;
          display_height = det.display_height_override;
        }

        state_t out;
        out.flags = FLAG_FROM_CLICK;
        if (det.active) {
          out.flags |= FLAG_ACTIVE;
        }
        if (det.active && det.has_caret_y && display_height > 0) {
          out.flags |= FLAG_HAS_CARET_Y;
          out.caret_y_norm = normalize_caret_y(det.caret_y, display_top, display_height);
        }

        {
          std::lock_guard lg {st.mutex};
          st.seq = static_cast<std::uint16_t>(st.seq + 1);
          out.seq = st.seq;
          sender_copy = st.sender;
        }

        if (sender_copy) {
          sender_copy(out);
        }
      }

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
      if (st.dbus_conn) {
        g_object_unref(st.dbus_conn);
        st.dbus_conn = nullptr;
      }
#endif
    }
  }  // namespace

  std::array<std::uint8_t, 6> encode_packet(std::uint8_t flags, std::uint16_t caret_y_norm, std::uint16_t seq) {
    return {
      flags,
      0,
      static_cast<std::uint8_t>(caret_y_norm & 0xFFu),
      static_cast<std::uint8_t>((caret_y_norm >> 8) & 0xFFu),
      static_cast<std::uint8_t>(seq & 0xFFu),
      static_cast<std::uint8_t>((seq >> 8) & 0xFFu),
    };
  }

  std::uint16_t normalize_caret_y(int caret_y, int display_top, int display_height) {
    if (display_height <= 0) {
      return 0;
    }
    const long long rel = static_cast<long long>(caret_y) - static_cast<long long>(display_top);
    if (rel <= 0) {
      return 0;
    }
    if (rel >= display_height) {
      return 65535;
    }
    const long long scaled = (rel * 65535LL + (display_height / 2)) / display_height;
    return static_cast<std::uint16_t>(std::clamp<long long>(scaled, 0, 65535));
  }

  void set_display_bounds(int top, int height) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.display_top = top;
    st.display_height = std::max(0, height);
  }

  void set_sender(sender_fn sender) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.sender = std::move(sender);
  }

  void start() {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      if (st.running) {
        return;
      }
      st.running = true;
      st.pending_click = false;
    }

#if defined(__linux__) && defined(SUNBEAM_HAS_ATSPI)
    bool spawn_atspi = true;
  #ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {st.mutex};
      spawn_atspi = !static_cast<bool>(st.test_probe);
    }
  #endif
    if (spawn_atspi) {
      {
        std::lock_guard lg {st.loop_mutex};
        st.atspi_stop_requested = false;
      }
      st.atspi_thread = std::thread(run_atspi_loop);
    }
#endif
    st.worker_thread = std::thread(worker_loop);
  }

  void stop() {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      st.running = false;
      st.pending_click = false;
      st.cv.notify_all();
    }

#if defined(__linux__) && defined(SUNBEAM_HAS_ATSPI)
    {
      std::lock_guard lg {st.loop_mutex};
      st.atspi_stop_requested = true;
      if (st.atspi_loop && st.atspi_ctx) {
        g_main_context_invoke(
          st.atspi_ctx,
          [](gpointer data) -> gboolean {
            g_main_loop_quit(static_cast<GMainLoop *>(data));
            return G_SOURCE_REMOVE;
          },
          st.atspi_loop
        );
      }
    }
    if (st.atspi_thread.joinable()) {
      st.atspi_thread.join();
    }
#endif

    if (st.worker_thread.joinable()) {
      st.worker_thread.join();
    }
  }

  void notify_left_click_release() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    if (!st.running) {
      return;
    }
    st.pending_click = true;
    st.click_deadline = std::chrono::steady_clock::now() + st.debounce_delay;
    st.cv.notify_one();
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_probe(probe_fn probe) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.test_probe = std::move(probe);
    }

    void set_debounce_delay(std::chrono::milliseconds delay) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.debounce_delay = std::max(0ms, delay);
    }

    void reset() {
      stop();
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.pending_click = false;
      st.debounce_delay = DEFAULT_DEBOUNCE;
      st.display_top = 0;
      st.display_height = 0;
      st.seq = 0;
      st.sender = {};
      st.test_probe = {};
#ifdef __linux__
      st.atspi = {};
#endif
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::text_input
