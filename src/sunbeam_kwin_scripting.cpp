/**
 * @file src/sunbeam_kwin_scripting.cpp
 * @brief Shared Linux KWin 6 Scripting GDBus client and secure temp script file helpers.
 */

// standard includes
#include <cstdint>
#include <fstream>
#include <string>

#ifdef __linux__
  #include <fcntl.h>
  #include <unistd.h>
#endif

// local includes
#include "logging.h"
#include "sunbeam_kwin_scripting.h"

namespace sunbeam::kwin_scripting {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  namespace {
    int load_script_impl(
      GDBusConnection *conn,
      const char *method_name,
      const std::string &script_path,
      const char *plugin_name,
      const char *log_prefix
    ) {
      if (!conn || !plugin_name) {
        return -1;
      }
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        "/Scripting",
        "org.kde.kwin.Scripting",
        method_name,
        g_variant_new("(ss)", script_path.c_str(), plugin_name),
        G_VARIANT_TYPE("(i)"),
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        nullptr,
        &err
      );
      if (!reply) {
        BOOST_LOG(warning) << (log_prefix ? log_prefix : "Sunbeam KWin") << ": KWin " << method_name
                           << " failed: " << (err ? err->message : "unknown error");
        if (err) {
          g_error_free(err);
        }
        return -1;
      }
      gint32 script_id = -1;
      g_variant_get(reply, "(i)", &script_id);
      g_variant_unref(reply);
      return static_cast<int>(script_id);
    }
  }  // namespace

  void unload_script(GDBusConnection *conn, const char *plugin_name) {
    if (!conn || !plugin_name) {
      return;
    }
    GError *err = nullptr;
    GVariant *reply = g_dbus_connection_call_sync(
      conn,
      "org.kde.KWin",
      "/Scripting",
      "org.kde.kwin.Scripting",
      "unloadScript",
      g_variant_new("(s)", plugin_name),
      G_VARIANT_TYPE("(b)"),
      G_DBUS_CALL_FLAGS_NONE,
      500,
      nullptr,
      &err
    );
    if (reply) {
      g_variant_unref(reply);
    }
    if (err) {
      g_error_free(err);
    }
  }

  void stop_script(GDBusConnection *conn, const int script_id) {
    if (!conn || script_id < 0) {
      return;
    }
    const std::string path = "/Scripting/Script" + std::to_string(script_id);
    GError *err = nullptr;
    GVariant *reply = g_dbus_connection_call_sync(
      conn,
      "org.kde.KWin",
      path.c_str(),
      "org.kde.kwin.Script",
      "stop",
      nullptr,
      nullptr,
      G_DBUS_CALL_FLAGS_NONE,
      300,
      nullptr,
      &err
    );
    if (reply) {
      g_variant_unref(reply);
    }
    if (err) {
      g_error_free(err);
    }
  }

  int load_script(
    GDBusConnection *conn,
    const std::string &script_path,
    const char *plugin_name,
    const char *log_prefix
  ) {
    return load_script_impl(conn, "loadScript", script_path, plugin_name, log_prefix);
  }

  int load_declarative_script(
    GDBusConnection *conn,
    const std::string &script_path,
    const char *plugin_name,
    const char *log_prefix
  ) {
    return load_script_impl(conn, "loadDeclarativeScript", script_path, plugin_name, log_prefix);
  }

  bool run_script(GDBusConnection *conn, const int script_id, const char *log_prefix) {
    if (!conn || script_id < 0) {
      return false;
    }
    const std::string path = "/Scripting/Script" + std::to_string(script_id);
    GError *err = nullptr;
    GVariant *reply = g_dbus_connection_call_sync(
      conn,
      "org.kde.KWin",
      path.c_str(),
      "org.kde.kwin.Script",
      "run",
      nullptr,
      nullptr,
      G_DBUS_CALL_FLAGS_NONE,
      1000,
      nullptr,
      &err
    );
    if (!reply) {
      BOOST_LOG(warning) << (log_prefix ? log_prefix : "Sunbeam KWin")
                         << ": KWin script run failed: " << (err ? err->message : "unknown error");
      if (err) {
        g_error_free(err);
      }
      return false;
    }
    g_variant_unref(reply);
    return true;
  }
#endif

  bool write_secure_file(const std::string &path, const void *data, const std::size_t size) {
#ifdef __linux__
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
      return false;
    }
    const auto *ptr = static_cast<const char *>(data);
    std::size_t rem = size;
    while (rem > 0) {
      const ssize_t written = write(fd, ptr, rem);
      if (written <= 0) {
        close(fd);
        return false;
      }
      ptr += written;
      rem -= static_cast<std::size_t>(written);
    }
    close(fd);
    return true;
#else
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
      return false;
    }
    out.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
    return out.good();
#endif
  }
}  // namespace sunbeam::kwin_scripting
