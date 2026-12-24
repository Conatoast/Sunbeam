/**
 * @file src/sunbeam_window_kwin_scripts.h
 * @brief KWin 6 JavaScript script generators and secure temp script file helper for window placement and closing.
 */
#pragma once

// standard includes
#include <string>

// local includes
#include "sunbeam_window_placement.h"

namespace sunbeam::window_placement::kwin_scripts {
  /**
   * @brief Write a temporary KWin script file under XDG_RUNTIME_DIR (or temp dir) with 0600 permissions.
   *
   * @return Written script path on success, or empty string on failure / non-Linux.
   */
  std::string write_temp_script(const std::string &content, const char *prefix = "sunbeam-window-placement-");
}  // namespace sunbeam::window_placement::kwin_scripts
