/**
 * @file src/sunbeam_update.h
 * @brief Host-side staged update verification, status reporting, and restart override.
 */
#pragma once

// standard includes
#include <filesystem>
#include <string>
#include <string_view>

namespace sunbeam::update {
  struct status_t {
    std::string version;
    std::string commit;
    std::string boot_id;
    bool staged = false;
    std::string staged_version;
    std::string staged_commit;
    std::string staged_notes;
    std::string staged_sha256;
    std::string staged_at;
    std::string staged_binary_path;
  };

  /**
   * @brief Initialize boot_id and the running executable's SHA-256 digest.
   */
  void init();

  /**
   * @brief Strip a trailing " (deleted)" suffix produced by Linux /proc/self/exe after binary replacement.
   */
  std::string strip_deleted_suffix(std::string_view path);

  /**
   * @brief Compute lowercase SHA-256 hex digest of a file, or empty string on error.
   */
  std::string sha256_file(const std::filesystem::path &path);

  /**
   * @brief Return the directory where staged-update.json is stored.
   */
  std::filesystem::path state_dir();

  /**
   * @brief Return the compiled/running Sunbeam version string without touching disk or hashing staged binaries.
   */
  std::string running_version();

  /**
   * @brief Read and verify staged-update.json against the running executable (cached by file mtime/size).
   */
  status_t check_status();

  /**
   * @brief Serialize check_status() as JSON for /sunbeam-update-status.
   */
  std::string status_json();

  /**
   * @brief Verify a staged update is available and arm the restart target binary override.
   */
  bool prepare_apply_update(std::string &out_error, status_t &out_status);

  /**
   * @brief Return the armed binary path override for restart_on_exit(), or empty string.
   */
  std::string get_restart_binary_override();

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_running_sha256(std::string sha256);
    void set_state_dir_override(std::filesystem::path dir);
    std::uint64_t sha256_call_count();
    void reset();
  }  // namespace testing
#endif
}  // namespace sunbeam::update
