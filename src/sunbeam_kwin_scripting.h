/**
 * @file src/sunbeam_kwin_scripting.h
 * @brief Shared Linux KWin 6 Scripting GDBus client and secure temp script file helpers.
 */
#pragma once

// standard includes
#include <cstddef>
#include <string>

#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  #include <gio/gio.h>
#endif

namespace sunbeam::kwin_scripting {
#if defined(__linux__) && defined(SUNSHINE_BUILD_KWIN)
  /**
   * @brief Unload a KWin script plugin by name via org.kde.kwin.Scripting.unloadScript.
   */
  void unload_script(GDBusConnection *conn, const char *plugin_name);

  /**
   * @brief Stop a loaded KWin script instance via /Scripting/Script<id>.stop.
   */
  void stop_script(GDBusConnection *conn, int script_id);

  /**
   * @brief Load a standard KWin JS script via org.kde.kwin.Scripting.loadScript.
   *
   * @return Script ID (>= 0) on success, or -1 on failure.
   */
  int load_script(
    GDBusConnection *conn,
    const std::string &script_path,
    const char *plugin_name,
    const char *log_prefix = "Sunbeam KWin"
  );

  /**
   * @brief Load a declarative KWin QML script via org.kde.kwin.Scripting.loadDeclarativeScript.
   *
   * @return Script ID (>= 0) on success, or -1 on failure.
   */
  int load_declarative_script(
    GDBusConnection *conn,
    const std::string &script_path,
    const char *plugin_name,
    const char *log_prefix = "Sunbeam KWin"
  );

  /**
   * @brief Run a loaded KWin script instance via /Scripting/Script<id>.run.
   */
  bool run_script(GDBusConnection *conn, int script_id, const char *log_prefix = "Sunbeam KWin");
#endif

  /**
   * @brief Write bytes to a file with 0600 permissions (POSIX) or standard binary output.
   */
  bool write_secure_file(const std::string &path, const void *data, std::size_t size);
}  // namespace sunbeam::kwin_scripting
