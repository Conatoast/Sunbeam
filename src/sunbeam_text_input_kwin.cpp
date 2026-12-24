/**
 * @file src/sunbeam_text_input_kwin.cpp
 * @brief Linux KWin Wayland VirtualKeyboard and PointerLocator D-Bus probe backend for sunbeam_text_input.
 */

// local includes
#include "sunbeam_text_input_internal.h"

#ifdef __linux__
  // standard includes
  #include <cmath>
  #include <mutex>

  // local includes
  #include "logging.h"

  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif

namespace sunbeam::text_input::detail {
  #ifdef SUNBEAM_HAS_GIO
  namespace {
    struct kwin_dbus_state_t {
      std::mutex mutex;
      GDBusConnection *conn = nullptr;
      bool dbus_warned = false;
      bool ptr_dbus_warned = false;
    };

    kwin_dbus_state_t &kwin_state() {
      static kwin_dbus_state_t instance;
      return instance;
    }

    bool ensure_connection_locked(kwin_dbus_state_t &st, bool log_on_fail) {
      if (st.conn) {
        return true;
      }
      GError *err = nullptr;
      st.conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
      if (!st.conn) {
        if (log_on_fail && !st.dbus_warned) {
          BOOST_LOG(info) << "Sunbeam session D-Bus unavailable: " << (err ? err->message : "unknown error");
          st.dbus_warned = true;
        }
        if (err) {
          g_error_free(err);
        }
        return false;
      }
      return true;
    }

    bool query_virtual_keyboard_locked(kwin_dbus_state_t &st, bool &out_active, bool &out_supports_text_input) {
      out_active = false;
      out_supports_text_input = false;
      if (!ensure_connection_locked(st, true)) {
        return false;
      }

      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        st.conn,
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
          BOOST_LOG(warning) << "Sunbeam KWin VirtualKeyboard query failed: " << (err ? err->message : "unknown error");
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

    bool query_pointer_locator_locked(kwin_dbus_state_t &st, int &out_pid, int &out_x, int &out_y) {
      out_pid = 0;
      out_x = 0;
      out_y = 0;
      if (!ensure_connection_locked(st, false)) {
        return false;
      }

      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        st.conn,
        "org.kde.KWin",
        "/org/freedesktop/a11y/Manager",
        "org.freedesktop.a11y.PointerLocator",
        "QueryPointer",
        nullptr,
        G_VARIANT_TYPE("(a{sv}dd)"),
        G_DBUS_CALL_FLAGS_NONE,
        150,
        nullptr,
        &err
      );
      if (!reply) {
        if (!st.ptr_dbus_warned) {
          BOOST_LOG(warning) << "Sunbeam KWin PointerLocator query failed: " << (err ? err->message : "unknown error");
          st.ptr_dbus_warned = true;
        }
        if (err) {
          g_error_free(err);
        }
        return false;
      }

      GVariant *app_data = nullptr;
      gdouble rel_x = 0.0;
      gdouble rel_y = 0.0;
      g_variant_get(reply, "(@a{sv}dd)", &app_data, &rel_x, &rel_y);
      if (app_data) {
        gint32 pid32 = 0;
        guint32 pidu32 = 0;
        if (g_variant_lookup(app_data, "pid", "i", &pid32)) {
          out_pid = static_cast<int>(pid32);
        } else if (g_variant_lookup(app_data, "pid", "u", &pidu32)) {
          out_pid = static_cast<int>(pidu32);
        }
        g_variant_unref(app_data);
      }
      g_variant_unref(reply);

      if (!std::isfinite(rel_x) || !std::isfinite(rel_y)) {
        return false;
      }
      out_x = static_cast<int>(std::lround(rel_x));
      out_y = static_cast<int>(std::lround(rel_y));
      return true;
    }
  }  // namespace

  kwin_probe_result_t kwin_probe() {
    auto &st = kwin_state();
    std::lock_guard lg {st.mutex};
    kwin_probe_result_t res;
    res.ok = query_virtual_keyboard_locked(st, res.active, res.supports_text_input);
    res.has_pointer = query_pointer_locator_locked(st, res.pointer_pid, res.pointer_x, res.pointer_y);
    return res;
  }

  void kwin_cleanup() {
    auto &st = kwin_state();
    std::lock_guard lg {st.mutex};
    if (st.conn) {
      g_object_unref(st.conn);
      st.conn = nullptr;
    }
  }
  #else
  kwin_probe_result_t kwin_probe() {
    return {};
  }

  void kwin_cleanup() {
  }
  #endif  // SUNBEAM_HAS_GIO
}  // namespace sunbeam::text_input::detail
#endif  // __linux__
