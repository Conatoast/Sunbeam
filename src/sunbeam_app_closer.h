/**
 * @file src/sunbeam_app_closer.h
 * @brief Graceful closing and process-tree termination for non-Desktop host apps on stream quit.
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <string>

// local includes
#include "sunbeam_window_placement.h"

namespace sunbeam::window_placement {
  namespace detail {
    inline constexpr const char *DBUS_PATH = "/dev/lizardbyte/sunbeam/WindowPlacement";
    inline constexpr const char *DBUS_INTERFACE = "dev.lizardbyte.sunbeam.WindowPlacement";

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO) && defined(SUNSHINE_BUILD_KWIN)
    /**
     * @brief Take the active placement launch spec (if any) and stop the active placement script.
     */
    std::optional<launch_spec_t> take_active_spec_and_stop();

    /**
     * @brief Ensure the WindowPlacement D-Bus host is registered and allocate the next scan sequence number.
     */
    bool ensure_dbus_host(std::string &out_bus_name, std::uint64_t &out_scan_seq);
#endif
  }  // namespace detail

  namespace closer {
    /**
     * @brief Return true when entry represents a protected desktop, compositor, Steam, or Sunbeam process.
     */
    bool is_protected_close_process(const proc_entry_t &entry);

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO) && defined(SUNSHINE_BUILD_KWIN)
    std::string handle_evaluate_close(const std::string &payload_json);
    std::string handle_report_close(const std::string &payload_json);
#endif
  }  // namespace closer
}  // namespace sunbeam::window_placement
