/**
 * @file src/sunbeam_text_input.cpp
 * @brief Host-side text-field detection and Sunbeam 0x5510 control-channel notifications.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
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
  #ifdef SUNSHINE_BUILD_X11
    #include <X11/Xlib.h>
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

      int display_left = 0;
      int display_top = 0;
      int display_width = 0;
      int display_height = 0;
      std::uint16_t seq = 0;

      bool has_abs_pointer = false;
      int abs_pointer_x = 0;
      int abs_pointer_y = 0;
      std::chrono::steady_clock::time_point click_press_at {};
      std::chrono::steady_clock::time_point click_release_at {};

      sender_fn sender;
#ifdef SUNSHINE_TESTS
      probe_fn test_probe;
#endif

      std::thread worker_thread;

#ifdef __linux__
      struct atspi_cache_t {
        bool valid = false;
        bool editable = false;
        bool document_editor = false;
        bool focus_hop = false;
        bool has_y = false;
        int y = 0;
        rect_t elem_rect {};
        rect_t caret_rect {};
        bool coords_screen_space = false;
        std::chrono::steady_clock::time_point updated_at {};
        std::chrono::steady_clock::time_point last_non_editable_focus_at {};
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
    bool contains_icase(std::string_view haystack, std::string_view needle) {
      if (needle.empty() || haystack.size() < needle.size()) {
        return false;
      }
      auto it = std::search(
        haystack.begin(),
        haystack.end(),
        needle.begin(),
        needle.end(),
        [](unsigned char a, unsigned char b) {
          return std::tolower(a) == std::tolower(b);
        }
      );
      return it != haystack.end();
    }

  #ifdef SUNBEAM_HAS_ATSPI
    struct atspi_info_t {
      AtspiRole role = ATSPI_ROLE_INVALID;
      bool editable = false;
      bool document_editor = false;
      bool has_y = false;
      int y = 0;
      rect_t elem_rect {};
      rect_t caret_rect {};
      bool coords_screen_space = false;
    };

    bool is_document_role(AtspiRole role) {
      return role == ATSPI_ROLE_DOCUMENT_TEXT ||
             role == ATSPI_ROLE_DOCUMENT_WEB ||
             role == ATSPI_ROLE_DOCUMENT_FRAME ||
             role == ATSPI_ROLE_DOCUMENT_EMAIL ||
             role == ATSPI_ROLE_DOCUMENT_SPREADSHEET ||
             role == ATSPI_ROLE_DOCUMENT_PRESENTATION;
    }

    bool is_interactive_non_editable_role(AtspiRole role) {
      return role == ATSPI_ROLE_LIST_ITEM ||
             role == ATSPI_ROLE_TREE_ITEM ||
             role == ATSPI_ROLE_BUTTON ||
             role == ATSPI_ROLE_TOGGLE_BUTTON ||
             role == ATSPI_ROLE_LINK ||
             role == ATSPI_ROLE_PAGE_TAB ||
             role == ATSPI_ROLE_MENU_ITEM ||
             role == ATSPI_ROLE_CHECK_BOX ||
             role == ATSPI_ROLE_RADIO_BUTTON ||
             role == ATSPI_ROLE_TABLE_CELL ||
             role == ATSPI_ROLE_ICON ||
             role == ATSPI_ROLE_LIST ||
             role == ATSPI_ROLE_TREE ||
             role == ATSPI_ROLE_TREE_TABLE ||
             role == ATSPI_ROLE_LIST_BOX;
    }

    bool is_valid_screen_rect(const AtspiRect *rect) {
      return rect && rect->width > 0 && rect->height > 0 && rect->x >= -10000 && rect->y >= -10000;
    }

    bool is_accessible_coords_screen_space(AtspiAccessible *obj, int display_width, int display_height) {
      if (std::getenv("WAYLAND_DISPLAY") == nullptr) {
        return true;
      }
      if (!obj) {
        return false;
      }

      AtspiAccessible *cur = static_cast<AtspiAccessible *>(g_object_ref(obj));
      bool screen_space = false;
      for (int hop = 0; hop < 24 && cur; ++hop) {
        GError *err = nullptr;
        AtspiRole role = atspi_accessible_get_role(cur, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        if (role == ATSPI_ROLE_FRAME || role == ATSPI_ROLE_WINDOW || role == ATSPI_ROLE_DIALOG) {
          AtspiComponent *comp = atspi_accessible_get_component_iface(cur);
          if (comp) {
            AtspiRect *rect = atspi_component_get_extents(comp, ATSPI_COORD_TYPE_SCREEN, &err);
            if (err) {
              g_error_free(err);
              err = nullptr;
            }
            if (is_valid_screen_rect(rect)) {
              const bool nonzero_origin = (rect->x != 0 || rect->y != 0);
              const bool fills_display = display_width > 0 && display_height > 0 &&
                                         rect->width * 100 >= display_width * 85 &&
                                         rect->height * 100 >= display_height * 85;
              screen_space = nonzero_origin || fills_display;
            }
            if (rect) {
              g_free(rect);
            }
            g_object_unref(comp);
          }
          break;
        }
        AtspiAccessible *parent = atspi_accessible_get_parent(cur, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        g_object_unref(cur);
        cur = parent;
      }
      if (cur) {
        g_object_unref(cur);
      }
      return screen_space;
    }

    atspi_info_t inspect_atspi_accessible(AtspiAccessible *obj, int caret_offset_hint, int display_width, int display_height) {
      atspi_info_t info;
      if (!obj) {
        return info;
      }

      GError *err = nullptr;
      info.role = atspi_accessible_get_role(obj, &err);
      if (err) {
        g_error_free(err);
        err = nullptr;
      }

      bool has_read_only = false;
      bool has_editable = false;
      bool is_multi_line = false;
      bool is_single_line = false;
      if (AtspiStateSet *states = atspi_accessible_get_state_set(obj)) {
        has_read_only = atspi_state_set_contains(states, ATSPI_STATE_READ_ONLY);
        has_editable = atspi_state_set_contains(states, ATSPI_STATE_EDITABLE);
        is_multi_line = atspi_state_set_contains(states, ATSPI_STATE_MULTI_LINE);
        is_single_line = atspi_state_set_contains(states, ATSPI_STATE_SINGLE_LINE);
        g_object_unref(states);
      }

      bool attr_read_only = false;
      bool has_editor_attr = false;
      if (GHashTable *attrs = atspi_accessible_get_attributes(obj, &err)) {
        if (const char *ro = static_cast<const char *>(g_hash_table_lookup(attrs, "readonly"))) {
          attr_read_only = contains_icase(ro, "true");
        }
        if (const char *roledesc = static_cast<const char *>(g_hash_table_lookup(attrs, "roledescription"))) {
          if (contains_icase(roledesc, "editor")) {
            has_editor_attr = true;
          }
        }
        if (!has_editor_attr) {
          if (const char *cls = static_cast<const char *>(g_hash_table_lookup(attrs, "class"))) {
            if (contains_icase(cls, "inputarea") ||
                contains_icase(cls, "monaco") ||
                contains_icase(cls, "cm-content") ||
                contains_icase(cls, "ace_text-input") ||
                contains_icase(cls, "codemirror")) {
              has_editor_attr = true;
            }
          }
        }
        g_hash_table_unref(attrs);
      }
      if (err) {
        g_error_free(err);
        err = nullptr;
      }

      if (!has_read_only && !attr_read_only) {
        info.editable = has_editable ||
                        info.role == ATSPI_ROLE_ENTRY ||
                        info.role == ATSPI_ROLE_PASSWORD_TEXT ||
                        info.role == ATSPI_ROLE_TERMINAL;
      }

      if (!info.editable) {
        return info;
      }

      if (AtspiComponent *comp = atspi_accessible_get_component_iface(obj)) {
        AtspiRect *rect = atspi_component_get_extents(comp, ATSPI_COORD_TYPE_SCREEN, &err);
        if (err) {
          g_error_free(err);
          err = nullptr;
        }
        if (is_valid_screen_rect(rect)) {
          info.elem_rect = {rect->x, rect->y, rect->width, rect->height};
        }
        if (rect) {
          g_free(rect);
        }
        g_object_unref(comp);
      }

      if (AtspiText *text_iface = atspi_accessible_get_text_iface(obj)) {
        gint offset = caret_offset_hint;
        if (offset < 0) {
          offset = atspi_text_get_caret_offset(text_iface, &err);
          if (err) {
            g_error_free(err);
            err = nullptr;
            offset = -1;
          }
        }
        if (offset >= 0) {
          AtspiRect *rect = atspi_text_get_character_extents(text_iface, offset, ATSPI_COORD_TYPE_SCREEN, &err);
          if (err) {
            g_error_free(err);
            err = nullptr;
          }
          if (rect && rect->height > 0 && rect->y >= -10000) {
            info.caret_rect = {rect->x, rect->y, std::max(1, rect->width), rect->height};
            info.has_y = true;
            info.y = rect->y + rect->height / 2;
          }
          if (rect) {
            g_free(rect);
          }
        }
        g_object_unref(text_iface);
      }

      if (!info.has_y && info.elem_rect.valid()) {
        info.has_y = true;
        info.y = info.elem_rect.y + info.elem_rect.height / 2;
      }

      info.document_editor = classify_document_editor(
        is_document_role(info.role),
        is_single_line,
        info.role == ATSPI_ROLE_PASSWORD_TEXT,
        info.role == ATSPI_ROLE_TERMINAL,
        is_multi_line,
        has_editor_attr,
        info.elem_rect,
        display_height
      );
      info.coords_screen_space = is_accessible_coords_screen_space(obj, display_width, display_height);
      return info;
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
            st.atspi.document_editor = false;
            st.atspi.focus_hop = false;
            st.atspi.updated_at = std::chrono::steady_clock::now();
          }
        } else if (type_sv == "focus:" ||
                   (type_sv == "object:state-changed:focused" && event->detail1 != 0) ||
                   type_sv == "object:text-caret-moved") {
          int display_w = 0;
          int display_h = 0;
          {
            std::lock_guard lg {st.mutex};
            display_w = st.display_width;
            display_h = st.display_height;
          }

          const int hint = (type_sv == "object:text-caret-moved") ? event->detail1 : -1;
          const atspi_info_t info = inspect_atspi_accessible(event->source, hint, display_w, display_h);
          const auto now = std::chrono::steady_clock::now();

          std::lock_guard lg {st.mutex};
          if (type_sv == "object:text-caret-moved") {
            if (info.editable) {
              st.atspi.valid = true;
              st.atspi.editable = true;
              st.atspi.document_editor = info.document_editor;
              st.atspi.has_y = info.has_y;
              if (info.has_y) {
                st.atspi.y = info.y;
              }
              if (info.elem_rect.valid()) {
                st.atspi.elem_rect = info.elem_rect;
              }
              if (info.caret_rect.valid()) {
                st.atspi.caret_rect = info.caret_rect;
              }
              st.atspi.coords_screen_space = info.coords_screen_space;
              st.atspi.updated_at = now;
              if (st.atspi.last_source != event->source) {
                st.atspi.focus_hop = false;
                st.atspi.last_source = event->source;
              }
            }
          } else {
            st.atspi.valid = true;
            st.atspi.editable = info.editable;
            st.atspi.document_editor = info.document_editor;
            st.atspi.has_y = info.has_y;
            if (info.has_y) {
              st.atspi.y = info.y;
            }
            st.atspi.elem_rect = info.elem_rect;
            st.atspi.caret_rect = info.caret_rect;
            st.atspi.coords_screen_space = info.coords_screen_space;
            st.atspi.updated_at = now;
            st.atspi.last_source = event->source;

            if (!info.editable) {
              st.atspi.focus_hop = false;
              if (is_interactive_non_editable_role(info.role)) {
                st.atspi.last_non_editable_focus_at = now;
              }
            } else {
              bool hop = false;
              if (st.atspi.last_non_editable_focus_at != std::chrono::steady_clock::time_point {}) {
                const bool press_recent =
                  st.click_press_at != std::chrono::steady_clock::time_point {} &&
                  (now - st.click_press_at) <= 1000ms;
                if (press_recent) {
                  hop = st.atspi.last_non_editable_focus_at + 30ms >= st.click_press_at;
                } else {
                  hop = (now - st.atspi.last_non_editable_focus_at) <= 250ms;
                }
              }
              st.atspi.focus_hop = hop;
            }
          }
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
      bool atspi_document_editor = false;
      bool atspi_focus_hop = false;
      bool atspi_has_y = false;
      int atspi_y = 0;
      rect_t elem_rect {};
      rect_t caret_rect {};
      bool coords_screen_space = false;
      bool has_click_pt = false;
      int click_x = 0;
      int click_y = 0;
      {
        std::lock_guard lg {st.mutex};
        if (st.atspi.valid) {
          const auto age = std::chrono::steady_clock::now() - st.atspi.updated_at;
          atspi_fresh = (age <= ATSPI_FRESH_WINDOW);
          atspi_editable = st.atspi.editable;
          atspi_document_editor = st.atspi.document_editor;
          atspi_focus_hop = st.atspi.focus_hop;
          atspi_has_y = st.atspi.has_y;
          atspi_y = st.atspi.y;
          elem_rect = st.atspi.elem_rect;
          caret_rect = st.atspi.caret_rect;
          coords_screen_space = st.atspi.coords_screen_space;
        }
        if (st.has_abs_pointer) {
          has_click_pt = true;
          click_x = st.abs_pointer_x;
          click_y = st.abs_pointer_y;
        }
      }

  #ifdef SUNSHINE_BUILD_X11
      if (!has_click_pt && std::getenv("WAYLAND_DISPLAY") == nullptr) {
        if (Display *dpy = XOpenDisplay(nullptr)) {
          const Window root = DefaultRootWindow(dpy);
          Window root_ret {};
          Window child_ret {};
          int rx = 0;
          int ry = 0;
          int wx = 0;
          int wy = 0;
          unsigned int mask = 0;
          if (XQueryPointer(dpy, root, &root_ret, &child_ret, &rx, &ry, &wx, &wy, &mask)) {
            has_click_pt = true;
            click_x = rx;
            click_y = ry;
          }
          XCloseDisplay(dpy);
        }
      }
  #endif

      bool kwin_ok = false;
      bool kwin_active = false;
      bool kwin_supports = false;
  #ifdef SUNBEAM_HAS_GIO
      kwin_ok = query_kwin_virtual_keyboard(st, kwin_active, kwin_supports);
  #endif
      const bool kwin_text_input = kwin_ok && kwin_active && kwin_supports;

      bool hit_miss = false;
      if (atspi_fresh) {
        result.active = atspi_editable;
        if (atspi_editable) {
          result.document_editor = atspi_document_editor;
          if (coords_screen_space && has_click_pt && (elem_rect.valid() || caret_rect.valid())) {
            const bool near_elem = elem_rect.valid() && is_point_near_rect(click_x, click_y, elem_rect, 32);
            const bool near_caret = caret_rect.valid() && is_point_near_rect(click_x, click_y, caret_rect, 48);
            hit_miss = !near_elem && !near_caret;
          }
          result.indirect_focus = atspi_focus_hop || hit_miss;
        }
      } else {
        result.active = kwin_text_input;
      }

      if (result.active && atspi_has_y) {
        result.has_caret_y = true;
        result.caret_y = atspi_y;
      }

      BOOST_LOG(debug) << "Sunbeam text_input probe [linux]: atspi_fresh=" << atspi_fresh
                       << " atspi_editable=" << atspi_editable
                       << " focus_hop=" << atspi_focus_hop
                       << " hit_miss=" << hit_miss
                       << " coords_screen=" << coords_screen_space
                       << " doc_editor=" << result.document_editor
                       << " kwin_ok=" << kwin_ok
                       << " kwin_active=" << kwin_active
                       << " kwin_supports=" << kwin_supports
                       << " -> active=" << result.active
                       << " indirect=" << result.indirect_focus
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

    bool query_uia_focused(
      IUIAutomation *uia,
      int display_height,
      bool &out_editable,
      bool &out_is_document,
      bool &out_has_rect,
      RECT &out_rect,
      int &out_y
    ) {
      out_editable = false;
      out_is_document = false;
      out_has_rect = false;
      out_rect = {};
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

      CONTROLTYPEID ctrl_type = 0;
      const bool has_ctrl_type = SUCCEEDED(elem->get_CurrentControlType(&ctrl_type));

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

      if (!editable && has_ctrl_type) {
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
        rect_t r {};
        if (SUCCEEDED(elem->get_CurrentBoundingRectangle(&rect)) && rect.bottom > rect.top) {
          out_has_rect = true;
          out_rect = rect;
          out_y = static_cast<int>((rect.top + rect.bottom) / 2);
          r = {
            static_cast<int>(rect.left),
            static_cast<int>(rect.top),
            static_cast<int>(rect.right - rect.left),
            static_cast<int>(rect.bottom - rect.top)
          };
        }
        const bool is_doc_role = has_ctrl_type && ctrl_type == UIA_DocumentControlTypeId;
        const bool is_password = false;
        out_is_document = classify_document_editor(
          is_doc_role,
          false,
          is_password,
          false,
          !is_doc_role && r.height >= 300,
          false,
          r,
          display_height
        );
      }

      elem->Release();
      return true;
    }

    detection_result_t probe_windows(IUIAutomation *uia, int display_height) {
      detection_result_t result;

      bool has_caret_pt = false;
      POINT caret_pt {};
      GUITHREADINFO gui {};
      gui.cbSize = sizeof(gui);
      if (GetGUIThreadInfo(0, &gui) && gui.hwndCaret) {
        if (gui.rcCaret.bottom > gui.rcCaret.top || gui.rcCaret.right > gui.rcCaret.left) {
          POINT pt {gui.rcCaret.left, (gui.rcCaret.top + gui.rcCaret.bottom) / 2};
          if (ClientToScreen(gui.hwndCaret, &pt)) {
            has_caret_pt = true;
            caret_pt = pt;
            result.active = true;
            result.has_caret_y = true;
            result.caret_y = static_cast<int>(pt.y);
          }
        }
      }

      bool uia_editable = false;
      bool uia_is_document = false;
      bool uia_has_rect = false;
      RECT uia_rect {};
      int uia_y = 0;
      const bool uia_queried = query_uia_focused(uia, display_height, uia_editable, uia_is_document, uia_has_rect, uia_rect, uia_y);
      if (uia_queried && uia_editable) {
        result.active = true;
        result.document_editor = uia_is_document;
        if (!result.has_caret_y && uia_has_rect) {
          result.has_caret_y = true;
          result.caret_y = uia_y;
        }
      }

      CURSORINFO ci {};
      ci.cbSize = sizeof(ci);
      if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
        if (!result.active && !uia_queried && ci.hCursor == LoadCursor(nullptr, IDC_IBEAM)) {
          result.active = true;
        }
        if (result.active && !result.has_caret_y) {
          result.has_caret_y = true;
          result.caret_y = static_cast<int>(ci.ptScreenPos.y);
        }
        if (result.active && (uia_has_rect || has_caret_pt)) {
          const rect_t elem_r = uia_has_rect
            ? rect_t {
                static_cast<int>(uia_rect.left),
                static_cast<int>(uia_rect.top),
                static_cast<int>(uia_rect.right - uia_rect.left),
                static_cast<int>(uia_rect.bottom - uia_rect.top)
              }
            : rect_t {};
          const rect_t caret_r = has_caret_pt
            ? rect_t {static_cast<int>(caret_pt.x), static_cast<int>(caret_pt.y), 2, 16}
            : rect_t {};
          const bool near_elem = elem_r.valid() && is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, elem_r, 32);
          const bool near_caret = caret_r.valid() && is_point_near_rect(ci.ptScreenPos.x, ci.ptScreenPos.y, caret_r, 48);
          if (!near_elem && !near_caret) {
            result.indirect_focus = true;
          }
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
          det = probe_windows(uia_holder.get(), display_height);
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
          if (det.indirect_focus) {
            out.flags |= FLAG_INDIRECT_FOCUS;
          }
          if (det.document_editor) {
            out.flags |= FLAG_DOCUMENT_EDITOR;
          }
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

  bool is_point_near_rect(int px, int py, const rect_t &rect, int pad) {
    if (!rect.valid()) {
      return false;
    }
    const int eff_pad = (rect.width <= 4 || rect.height <= 4) ? std::max(pad, 48) : std::max(0, pad);
    const long long left = static_cast<long long>(rect.x) - eff_pad;
    const long long top = static_cast<long long>(rect.y) - eff_pad;
    const long long right = static_cast<long long>(rect.x) + rect.width + eff_pad;
    const long long bottom = static_cast<long long>(rect.y) + rect.height + eff_pad;
    return px >= left && px <= right && py >= top && py <= bottom;
  }

  bool classify_document_editor(
    bool is_document_role,
    bool is_single_line,
    bool is_password,
    bool is_terminal,
    bool is_multi_line,
    bool has_editor_attr,
    const rect_t &elem_rect,
    int display_height
  ) {
    if (is_password || is_single_line || is_terminal) {
      return false;
    }
    if (is_document_role || has_editor_attr) {
      return true;
    }
    if (is_multi_line && elem_rect.height >= 300) {
      if (display_height <= 0) {
        return true;
      }
      return static_cast<long long>(elem_rect.height) * 100 >= static_cast<long long>(display_height) * 30;
    }
    return false;
  }

  void set_display_bounds(int top, int height) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.display_top = top;
    st.display_height = std::max(0, height);
  }

  void set_display_rect(int left, int top, int width, int height) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.display_left = left;
    st.display_top = top;
    st.display_width = std::max(0, width);
    st.display_height = std::max(0, height);
  }

  void notify_pointer_abs(int x, int y) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.has_abs_pointer = true;
    st.abs_pointer_x = x;
    st.abs_pointer_y = y;
  }

  void notify_pointer_rel() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.has_abs_pointer = false;
  }

  void notify_left_click_press() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    if (!st.running) {
      return;
    }
    st.click_press_at = std::chrono::steady_clock::now();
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
    const auto now = std::chrono::steady_clock::now();
    st.click_release_at = now;
    st.pending_click = true;
    st.click_deadline = now + st.debounce_delay;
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
      st.display_left = 0;
      st.display_top = 0;
      st.display_width = 0;
      st.display_height = 0;
      st.seq = 0;
      st.has_abs_pointer = false;
      st.abs_pointer_x = 0;
      st.abs_pointer_y = 0;
      st.click_press_at = {};
      st.click_release_at = {};
      st.sender = {};
      st.test_probe = {};
#ifdef __linux__
      st.atspi = {};
#endif
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::text_input
