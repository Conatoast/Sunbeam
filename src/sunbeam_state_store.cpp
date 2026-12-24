/**
 * @file src/sunbeam_state_store.cpp
 * @brief Definitions for Sunbeam state directory resolution and atomic file persistence.
 */

// standard includes
#include <cstdlib>
#include <fstream>

// platform includes
#ifdef __linux__
  #include <unistd.h>
#elif defined(_WIN32)
  #include <process.h>
#endif

// local includes
#include "sunbeam_state_store.h"

namespace fs = std::filesystem;

namespace sunbeam::state_store {
  namespace {
    long long current_pid() {
#ifdef __linux__
      return static_cast<long long>(getpid());
#elif defined(_WIN32)
      return static_cast<long long>(_getpid());
#else
      return 0;
#endif
    }
  }  // namespace

  fs::path state_dir(const bool allow_temp_fallback) {
    if (const char *env = std::getenv("SUNBEAM_STATE_DIR"); env && env[0] != '\0') {
      return fs::path(env);
    }
#ifdef _WIN32
    if (const char *local_app_data = std::getenv("LOCALAPPDATA"); local_app_data && local_app_data[0] != '\0') {
      return fs::path(local_app_data) / "Sunbeam";
    }
    return allow_temp_fallback ? fs::current_path() : fs::path {};
#else
    if (const char *xdg = std::getenv("XDG_STATE_HOME"); xdg && xdg[0] != '\0') {
      return fs::path(xdg) / "sunbeam";
    }
    if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
      return fs::path(home) / ".local" / "state" / "sunbeam";
    }
    return allow_temp_fallback ? (fs::temp_directory_path() / "sunbeam") : fs::path {};
#endif
  }

  bool write_file_atomic(const fs::path &path, const std::string_view content, std::string *const out_error) {
    if (path.empty()) {
      if (out_error) {
        *out_error = "Empty destination path";
      }
      return false;
    }

    std::error_code ec;
    if (path.has_parent_path()) {
      fs::create_directories(path.parent_path(), ec);
      if (ec) {
        if (out_error) {
          *out_error = "Failed to create directory: " + path.parent_path().string();
        }
        return false;
      }
    }

    const fs::path tmp = path.string() + ".tmp." + std::to_string(current_pid());
    {
      std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      if (!out) {
        if (out_error) {
          *out_error = "Failed to open temporary file: " + tmp.string();
        }
        return false;
      }
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
      if (!out.good()) {
        out.close();
        fs::remove(tmp, ec);
        if (out_error) {
          *out_error = "Failed to write temporary file: " + tmp.string();
        }
        return false;
      }
    }

    fs::rename(tmp, path, ec);
    if (ec) {
      std::error_code rm_ec;
      fs::remove(tmp, rm_ec);
      if (out_error) {
        *out_error = "Failed to replace file: " + path.string();
      }
      return false;
    }
    return true;
  }
}  // namespace sunbeam::state_store
