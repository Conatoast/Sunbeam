/**
 * @file src/sunbeam_dbus_host.cpp
 * @brief Shared Linux session GDBusConnection and single refcounted GMainLoop host thread.
 */

// local includes
#include "sunbeam_dbus_host.h"

#include "logging.h"

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  // standard includes
  #include <cstddef>
  #include <mutex>
  #include <string>
  #include <thread>
  #include <utility>
#endif

namespace sunbeam::dbus_host {
#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  namespace {
    struct host_state_t {
      std::mutex mutex;
      GDBusConnection *conn = nullptr;
      bool connect_warned = false;
      GMainContext *main_ctx = nullptr;
      GMainLoop *main_loop = nullptr;
      std::thread loop_thread;
      std::size_t active_registrations = 0;

      ~host_state_t() {
        GMainLoop *loop = nullptr;
        GMainContext *ctx = nullptr;
        std::thread thread;
        GDBusConnection *c = nullptr;
        {
          std::lock_guard lg {mutex};
          loop = std::exchange(main_loop, nullptr);
          ctx = std::exchange(main_ctx, nullptr);
          if (loop_thread.joinable() && loop_thread.get_id() != std::this_thread::get_id()) {
            thread = std::move(loop_thread);
          }
          c = std::exchange(conn, nullptr);
          active_registrations = 0;
        }
        if (loop && ctx) {
          g_main_context_invoke(
            ctx,
            [](gpointer data) -> gboolean {
              g_main_loop_quit(static_cast<GMainLoop *>(data));
              return G_SOURCE_REMOVE;
            },
            loop
          );
        }
        if (thread.joinable()) {
          thread.join();
        }
        if (loop) {
          g_main_loop_unref(loop);
        }
        if (ctx) {
          g_main_context_unref(ctx);
        }
        if (c) {
          g_object_unref(c);
        }
      }
    };

    host_state_t &host() {
      static host_state_t instance;
      return instance;
    }

    GDBusConnection *ensure_connection_locked(host_state_t &st, const char *log_prefix) {
      if (st.conn) {
        return st.conn;
      }
      GError *err = nullptr;
      st.conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
      if (!st.conn) {
        if (!st.connect_warned) {
          BOOST_LOG(warning) << (log_prefix ? log_prefix : "Sunbeam D-Bus")
                             << ": session D-Bus unavailable: " << (err ? err->message : "unknown error");
          st.connect_warned = true;
        }
        if (err) {
          g_error_free(err);
        }
        return nullptr;
      }
      st.connect_warned = false;
      return st.conn;
    }

    void stop_loop_detached(std::thread &thread, GMainLoop *loop, GMainContext *ctx) {
      if (loop && ctx) {
        g_main_context_invoke(
          ctx,
          [](gpointer data) -> gboolean {
            g_main_loop_quit(static_cast<GMainLoop *>(data));
            return G_SOURCE_REMOVE;
          },
          loop
        );
      }
      if (thread.joinable()) {
        thread.join();
      }
      if (loop) {
        g_main_loop_unref(loop);
      }
      if (ctx) {
        g_main_context_unref(ctx);
      }
    }
  }  // namespace

  GDBusConnection *session_connection(const char *log_prefix) {
    auto &st = host();
    std::lock_guard lg {st.mutex};
    return ensure_connection_locked(st, log_prefix);
  }

  std::string unique_bus_name(const char *log_prefix) {
    auto &st = host();
    std::lock_guard lg {st.mutex};
    GDBusConnection *conn = ensure_connection_locked(st, log_prefix);
    if (!conn) {
      return {};
    }
    const gchar *unique = g_dbus_connection_get_unique_name(conn);
    return unique ? std::string(unique) : std::string {};
  }

  registration_t register_object(
    const char *object_path,
    const char *introspection_xml,
    const GDBusInterfaceVTable *vtable,
    gpointer user_data,
    GDestroyNotify user_data_free_func,
    const char *log_prefix
  ) {
    registration_t out;
    if (!object_path || !introspection_xml || !vtable) {
      return out;
    }

    GError *err = nullptr;
    GDBusNodeInfo *introspection = g_dbus_node_info_new_for_xml(introspection_xml, &err);
    if (!introspection || !introspection->interfaces || !introspection->interfaces[0]) {
      BOOST_LOG(warning) << (log_prefix ? log_prefix : "Sunbeam D-Bus")
                         << ": failed to parse introspection XML: " << (err ? err->message : "unknown error");
      if (err) {
        g_error_free(err);
      }
      if (introspection) {
        g_dbus_node_info_unref(introspection);
      }
      return out;
    }

    auto &st = host();
    std::lock_guard lg {st.mutex};
    GDBusConnection *conn = ensure_connection_locked(st, log_prefix);
    if (!conn) {
      g_dbus_node_info_unref(introspection);
      return out;
    }

    const gchar *unique = g_dbus_connection_get_unique_name(conn);
    if (!unique || unique[0] == '\0') {
      g_dbus_node_info_unref(introspection);
      return out;
    }

    const bool created_loop = (st.main_ctx == nullptr);
    if (!st.main_ctx) {
      st.main_ctx = g_main_context_new();
    }
    if (!st.main_loop) {
      st.main_loop = g_main_loop_new(st.main_ctx, FALSE);
    }

    g_main_context_push_thread_default(st.main_ctx);
    err = nullptr;
    const guint reg_id = g_dbus_connection_register_object(
      conn,
      object_path,
      introspection->interfaces[0],
      vtable,
      user_data,
      user_data_free_func,
      &err
    );
    g_main_context_pop_thread_default(st.main_ctx);

    if (reg_id == 0) {
      BOOST_LOG(warning) << (log_prefix ? log_prefix : "Sunbeam D-Bus")
                         << ": failed to register D-Bus object [" << object_path << "]: "
                         << (err ? err->message : "unknown error");
      if (err) {
        g_error_free(err);
      }
      g_dbus_node_info_unref(introspection);
      if (created_loop && st.active_registrations == 0) {
        if (st.main_loop) {
          g_main_loop_unref(st.main_loop);
          st.main_loop = nullptr;
        }
        if (st.main_ctx) {
          g_main_context_unref(st.main_ctx);
          st.main_ctx = nullptr;
        }
      }
      return out;
    }

    if (!st.loop_thread.joinable()) {
      GMainContext *ctx = st.main_ctx;
      GMainLoop *loop = st.main_loop;
      st.loop_thread = std::thread([ctx, loop]() {
        g_main_context_push_thread_default(ctx);
        g_main_loop_run(loop);
        g_main_context_pop_thread_default(ctx);
      });
    }

    ++st.active_registrations;
    out.id = reg_id;
    out.introspection = introspection;
    out.unique_bus_name = unique;
    return out;
  }

  void unregister_object(registration_t &reg) {
    if (reg.id == 0 && !reg.introspection) {
      reg.unique_bus_name.clear();
      return;
    }

    const guint reg_id = std::exchange(reg.id, 0);
    GDBusNodeInfo *introspection = std::exchange(reg.introspection, nullptr);
    reg.unique_bus_name.clear();

    auto &st = host();
    std::thread thread_to_join;
    GMainLoop *loop_to_unref = nullptr;
    GMainContext *ctx_to_unref = nullptr;

    {
      std::lock_guard lg {st.mutex};
      if (st.conn && reg_id != 0) {
        g_dbus_connection_unregister_object(st.conn, reg_id);
      }
      if (reg_id != 0 && st.active_registrations > 0) {
        --st.active_registrations;
        if (st.active_registrations == 0) {
          loop_to_unref = std::exchange(st.main_loop, nullptr);
          ctx_to_unref = std::exchange(st.main_ctx, nullptr);
          if (st.loop_thread.joinable() && st.loop_thread.get_id() != std::this_thread::get_id()) {
            thread_to_join = std::move(st.loop_thread);
          }
        }
      }
    }

    if (introspection) {
      g_dbus_node_info_unref(introspection);
    }

    stop_loop_detached(thread_to_join, loop_to_unref, ctx_to_unref);
  }

  bool invoke_on_loop(GSourceFunc func, gpointer user_data, GDestroyNotify notify) {
    if (!func) {
      return false;
    }
    auto &st = host();
    std::lock_guard lg {st.mutex};
    if (!st.main_ctx || !st.loop_thread.joinable()) {
      return false;
    }
    g_main_context_invoke_full(st.main_ctx, G_PRIORITY_DEFAULT, func, user_data, notify);
    return true;
  }

  std::size_t active_object_count() {
    auto &st = host();
    std::lock_guard lg {st.mutex};
    return st.active_registrations;
  }

  void shutdown() {
    auto &st = host();
    std::thread thread_to_join;
    GMainLoop *loop_to_unref = nullptr;
    GMainContext *ctx_to_unref = nullptr;
    GDBusConnection *conn_to_unref = nullptr;
    {
      std::lock_guard lg {st.mutex};
      loop_to_unref = std::exchange(st.main_loop, nullptr);
      ctx_to_unref = std::exchange(st.main_ctx, nullptr);
      if (st.loop_thread.joinable() && st.loop_thread.get_id() != std::this_thread::get_id()) {
        thread_to_join = std::move(st.loop_thread);
      }
      conn_to_unref = std::exchange(st.conn, nullptr);
      st.active_registrations = 0;
      st.connect_warned = false;
    }

    stop_loop_detached(thread_to_join, loop_to_unref, ctx_to_unref);
    if (conn_to_unref) {
      g_object_unref(conn_to_unref);
    }
  }
#endif
}  // namespace sunbeam::dbus_host
