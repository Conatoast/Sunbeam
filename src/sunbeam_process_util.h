/**
 * @file src/sunbeam_process_util.h
 * @brief Shared POSIX subprocess execution and output capture helpers.
 */
#pragma once

// standard includes
#include <string>
#include <utility>
#include <vector>

namespace sunbeam::process_util {
  struct exec_result_t {
    int exit_code = -1;
    bool timed_out = false;
    std::string output;
  };

  using env_override_t = std::pair<std::string, std::string>;

  /**
   * @brief Execute a command directly (no shell) and capture combined stdout+stderr.
   *
   * @param args Command and arguments (argv[0], argv[1], ...).
   * @param env_overrides Optional KEY=VALUE pairs applied via setenv() in the child process.
   * @param timeout_ms Optional timeout in milliseconds (<= 0 means wait indefinitely).
   * @return Exit status, timeout flag, and captured output (stubbed on non-Linux platforms).
   */
  exec_result_t run_exec_capture(
    const std::vector<std::string> &args,
    const std::vector<env_override_t> &env_overrides = {},
    int timeout_ms = 0
  );

  /**
   * @brief Execute a command directly (no shell) with stdout/stderr discarded.
   *
   * @return True iff the process exited normally with status 0 (stubbed false on non-Linux platforms).
   */
  bool run_exec_quiet(
    const std::vector<std::string> &args,
    const std::vector<env_override_t> &env_overrides = {},
    int timeout_ms = 0
  );
}  // namespace sunbeam::process_util
