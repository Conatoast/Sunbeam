/**
 * @file src/sunbeam_state_store.h
 * @brief Shared Sunbeam state directory resolution and atomic file persistence helpers.
 */
#pragma once

// standard includes
#include <filesystem>
#include <string>
#include <string_view>

namespace sunbeam::state_store {
  /**
   * @brief Resolve the platform-appropriate Sunbeam persistent state directory.
   *        Honors SUNBEAM_STATE_DIR, then LOCALAPPDATA/Sunbeam (Windows) or
   *        XDG_STATE_HOME/sunbeam -> HOME/.local/state/sunbeam (Linux).
   *
   * @param allow_temp_fallback When true, falls back to current_path/temp_directory_path if env vars are unset.
   * @return Resolved state directory path, or empty path when unset and fallback is disabled.
   */
  std::filesystem::path state_dir(bool allow_temp_fallback = true);

  /**
   * @brief Atomically write content to a file via a PID-scoped temporary file and rename.
   *
   * @param path Destination file path (parent directories are created if needed).
   * @param content Bytes to write.
   * @param out_error Optional error message populated on failure.
   * @return True on success; false on failure.
   */
  bool write_file_atomic(
    const std::filesystem::path &path,
    std::string_view content,
    std::string *out_error = nullptr
  );
}  // namespace sunbeam::state_store
