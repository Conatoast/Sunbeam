/**
 * @file src/sunbeam_kscreen.h
 * @brief Shared KDE kscreen-doctor output parsing, argument formatting, and execution helpers.
 */
#pragma once

// standard includes
#include <optional>
#include <string>
#include <string_view>

// local includes
#include "sunbeam_process_util.h"

namespace sunbeam::kscreen {
  // --- Pure parsing & formatting helpers ---

  /**
   * @brief Strip ANSI CSI escape sequences (e.g. color codes from kscreen-doctor -o).
   */
  std::string strip_ansi_escapes(std::string_view input);

  /**
   * @brief Return true if an Output: line in kscreen-doctor output contains output_name as a whitespace-delimited token.
   */
  bool output_exists(std::string_view kscreen_output, std::string_view output_name);

  /**
   * @brief Find the mode ID for output_name matching height exactly and width within +/- 8px (CVT rounding).
   */
  std::string parse_mode_id(std::string_view kscreen_output, std::string_view output_name, int width, int height);

  /**
   * @brief Find the first Virtual-* output token in kscreen-doctor -o output, or fallback if none is found.
   */
  std::string find_first_virtual_output(std::string_view kscreen_output, std::string_view fallback = "Virtual-1");

  /**
   * @brief Format a scale factor (e.g. 1.0 -> "1", 1.25 -> "1.25", 1.5 -> "1.5").
   */
  std::string format_scale_arg(double scale);

  /**
   * @brief Build a kscreen-doctor addCustomMode argument string.
   */
  std::string build_add_custom_mode_arg(
    std::string_view output_name,
    int width,
    int height,
    int refresh_mhz = 60000
  );

  /**
   * @brief Build a kscreen-doctor mode selection argument string.
   */
  std::string build_mode_arg(std::string_view output_name, std::string_view mode_id);

  /**
   * @brief Build a kscreen-doctor scale argument string.
   */
  std::string build_scale_arg(std::string_view output_name, double scale);

  // --- Command execution helpers (Linux runtime; safe stubs elsewhere) ---

  /**
   * @brief Run `kscreen-doctor -o`, optionally targeting a specific WAYLAND_DISPLAY.
   */
  sunbeam::process_util::exec_result_t query_outputs(std::string_view wayland_display = {});

  /**
   * @brief Apply display scale via `kscreen-doctor output.<name>.scale.<scale>`.
   */
  bool apply_scale(
    std::string_view output_name,
    double scale,
    std::string_view wayland_display = {},
    const char *log_prefix = nullptr
  );

  /**
   * @brief Ensure a matching mode exists (adding a custom mode if needed), select it, and apply scale.
   */
  bool configure_mode_and_scale(
    std::string_view output_name,
    int width,
    int height,
    double scale,
    std::string_view wayland_display = {},
    const char *log_prefix = nullptr,
    std::optional<std::string_view> initial_kscreen_output = std::nullopt
  );
}  // namespace sunbeam::kscreen
