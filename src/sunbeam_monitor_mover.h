/**
 * @file src/sunbeam_monitor_mover.h
 * @brief Cross-platform monitor-mover logic and Windows runtime (tray menu, global hotkeys, non-injecting System Menu companion).
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sunbeam::monitor_mover {
  struct rect_t {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    int width() const {
      return right - left;
    }

    int height() const {
      return bottom - top;
    }

    bool valid() const {
      return width() > 0 && height() > 0;
    }
  };

  struct monitor_info_t {
    std::string device_name;
    std::string friendly_name;
    rect_t bounds {};
    rect_t work_area {};
    bool is_primary = false;
    bool is_virtual_stream = false;
  };

  struct window_entry_t {
    std::uintptr_t handle = 0;
    std::string title;
    std::string monitor_device_name;
    bool maximized = false;
    bool minimized = false;
  };

  struct config_t {
    bool enabled = true;
    bool system_menu_companion = true;
  };

  // --- Pure cross-platform testable helpers ---

  void sort_monitors(std::vector<monitor_info_t> &monitors);
  std::string format_monitor_label(std::size_t one_based_index, const monitor_info_t &mon);
  std::string format_window_menu_label(std::string_view title, std::size_t max_chars = 44);
  rect_t compute_target_rect(const rect_t &window_rect, const rect_t &src_work, const rect_t &dst_work);
  std::string choose_quick_toggle_monitor(
    const std::vector<monitor_info_t> &monitors,
    std::string_view current_device_name
  );
  bool is_eligible_window_class(std::string_view class_name);

  // --- Runtime lifecycle & actions (Windows native, no-ops elsewhere) ---

  bool is_supported();
  void start();
  void stop();
  void set_config(const config_t &cfg);
  config_t get_config();

  std::vector<monitor_info_t> enumerate_monitors();
  std::vector<window_entry_t> enumerate_windows(std::size_t max_count = 15);
  bool move_window_to_monitor(std::uintptr_t handle, std::string_view target_device_name);
  bool move_active_window_to_stream_or_next();
  void show_quick_picker_popup(std::uintptr_t target_hwnd = 0);
}  // namespace sunbeam::monitor_mover
