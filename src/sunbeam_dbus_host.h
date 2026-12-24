/**
 * @file src/sunbeam_dbus_host.h
 * @brief Shared Linux session GDBusConnection and single refcounted GMainLoop host thread.
 */
#pragma once

// standard includes
#include <cstddef>
#include <string>

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  #include <gio/gio.h>
#endif

namespace sunbeam::dbus_host {
#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  struct registration_t {
    guint id = 0;
    GDBusNodeInfo *introspection = nullptr;
    std::string unique_bus_name;

    explicit operator bool() const {
      return id != 0;
    }
  };

  /**
   * @brief Return the shared session GDBusConnection (lazily connected), or nullptr if unavailable.
   */
  GDBusConnection *session_connection(const char *log_prefix = "Sunbeam D-Bus");

  /**
   * @brief Return the unique D-Bus bus name of the shared session connection, or empty if unavailable.
   */
  std::string unique_bus_name(const char *log_prefix = "Sunbeam D-Bus");

  /**
   * @brief Export a D-Bus object on the shared session bus and shared GMainLoop thread.
   *
   * Lazily starts the single shared GMainLoop thread on the first active registration.
   * Caller must pass the returned registration_t to unregister_object() when done.
   */
  registration_t register_object(
    const char *object_path,
    const char *introspection_xml,
    const GDBusInterfaceVTable *vtable,
    gpointer user_data = nullptr,
    GDestroyNotify user_data_free_func = nullptr,
    const char *log_prefix = "Sunbeam D-Bus"
  );

  /**
   * @brief Unregister a previously exported D-Bus object.
   *
   * When the last active registration is removed, cleanly stops and joins the shared GMainLoop thread.
   */
  void unregister_object(registration_t &reg);

  /**
   * @brief Queue a callback onto the shared GMainLoop context if it is currently active.
   */
  bool invoke_on_loop(GSourceFunc func, gpointer user_data = nullptr, GDestroyNotify notify = nullptr);

  /**
   * @brief Return the number of currently active D-Bus object registrations hosted on the shared loop.
   */
  std::size_t active_object_count();

  /**
   * @brief Stop the shared loop (if running) and release the cached session GDBusConnection.
   */
  void shutdown();
#endif
}  // namespace sunbeam::dbus_host
