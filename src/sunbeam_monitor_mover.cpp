/**
 * @file src/sunbeam_monitor_mover.cpp
 * @brief Cross-platform monitor-mover geometry/decision helpers, config state, and non-Windows stubs.
 */

// local includes
#include "sunbeam_monitor_mover.h"

// standard includes
#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace sunbeam::monitor_mover {
  namespace {
    struct mover_config_state_t {
      std::mutex mutex;
      config_t config {};
    };

    mover_config_state_t &config_state() {
      static mover_config_state_t instance;
      return instance;
    }

    int clamp_int(int v, int lo, int hi) {
      if (lo > hi) {
        return lo;
      }
      return (std::max)(lo, (std::min)(v, hi));
    }
  }  // namespace

  void sort_monitors(std::vector<monitor_info_t> &monitors) {
    std::sort(monitors.begin(), monitors.end(), [](const monitor_info_t &a, const monitor_info_t &b) {
      return std::tie(a.bounds.left, a.bounds.top, a.device_name) <
             std::tie(b.bounds.left, b.bounds.top, b.device_name);
    });
  }

  std::string format_monitor_label(std::size_t one_based_index, const monitor_info_t &mon) {
    std::string label = "Monitor " + std::to_string(one_based_index);
    if (mon.is_virtual_stream) {
      label += " (Sunbeam Stream)";
    } else if (mon.is_primary) {
      label += " (Primary)";
    } else if (!mon.friendly_name.empty()) {
      label += " (" + mon.friendly_name + ")";
    } else if (!mon.device_name.empty()) {
      label += " (" + mon.device_name + ")";
    }
    return label;
  }

  std::string format_window_menu_label(std::string_view title, std::size_t max_chars) {
    std::string cleaned;
    cleaned.reserve(title.size());
    bool prev_space = false;
    for (const char ch : title) {
      const auto uch = static_cast<unsigned char>(ch);
      if (uch < 0x20 || uch == ' ') {
        if (!cleaned.empty() && !prev_space) {
          cleaned.push_back(' ');
          prev_space = true;
        }
      } else {
        cleaned.push_back(ch);
        prev_space = false;
      }
    }
    while (!cleaned.empty() && cleaned.back() == ' ') {
      cleaned.pop_back();
    }
    if (max_chars < 4 || cleaned.size() <= max_chars) {
      return cleaned;
    }
    // Avoid splitting a multi-byte UTF-8 sequence when truncating.
    std::size_t cut = max_chars - 3;
    while (cut > 0 && (static_cast<unsigned char>(cleaned[cut]) & 0xC0) == 0x80) {
      --cut;
    }
    cleaned.resize(cut);
    cleaned += "...";
    return cleaned;
  }

  rect_t compute_target_rect(const rect_t &window_rect, const rect_t &src_work, const rect_t &dst_work) {
    if (!dst_work.valid()) {
      return window_rect;
    }
    const int min_w = (std::min)(160, dst_work.width());
    const int min_h = (std::min)(120, dst_work.height());

    const int raw_w = window_rect.valid() ? window_rect.width() : dst_work.width();
    const int raw_h = window_rect.valid() ? window_rect.height() : dst_work.height();
    const int target_w = clamp_int(raw_w, min_w, dst_work.width());
    const int target_h = clamp_int(raw_h, min_h, dst_work.height());

    double rel_x = 0.0;
    double rel_y = 0.0;
    if (src_work.valid()) {
      rel_x = static_cast<double>(window_rect.left - src_work.left) / static_cast<double>(src_work.width());
      rel_y = static_cast<double>(window_rect.top - src_work.top) / static_cast<double>(src_work.height());
    }
    rel_x = std::clamp(rel_x, 0.0, 1.0);
    rel_y = std::clamp(rel_y, 0.0, 1.0);

    const int desired_x = dst_work.left + static_cast<int>(std::llround(rel_x * static_cast<double>(dst_work.width())));
    const int desired_y = dst_work.top + static_cast<int>(std::llround(rel_y * static_cast<double>(dst_work.height())));

    const int max_x = dst_work.right - target_w;
    const int max_y = dst_work.bottom - target_h;
    const int final_x = clamp_int(desired_x, dst_work.left, max_x);
    const int final_y = clamp_int(desired_y, dst_work.top, max_y);

    return rect_t {
      .left = final_x,
      .top = final_y,
      .right = final_x + target_w,
      .bottom = final_y + target_h,
    };
  }

  std::string choose_quick_toggle_monitor(
    const std::vector<monitor_info_t> &monitors,
    std::string_view current_device_name
  ) {
    if (monitors.size() < 2) {
      return {};
    }
    // Prefer the Sunbeam Stream virtual display if present and window isn't already on it.
    for (const auto &mon : monitors) {
      if (mon.is_virtual_stream && mon.device_name != current_device_name) {
        return mon.device_name;
      }
    }
    // Otherwise cycle to the next monitor wrapping around.
    for (std::size_t i = 0; i < monitors.size(); ++i) {
      if (monitors[i].device_name == current_device_name) {
        return monitors[(i + 1) % monitors.size()].device_name;
      }
    }
    return monitors[0].device_name;
  }

  bool is_eligible_window_class(std::string_view class_name) {
    if (class_name.empty()) {
      return false;
    }
    static constexpr std::string_view k_excluded[] = {
      "Progman",
      "WorkerW",
      "Shell_TrayWnd",
      "Shell_SecondaryTrayWnd",
      "Windows.UI.Core.CoreWindow",
      "ApplicationFrameInputSinkWindow",
      "#32768",
      "SunbeamMonitorMoverCompanion",
      "SunbeamMonitorMoverOwner",
    };
    for (const auto ex : k_excluded) {
      if (class_name == ex) {
        return false;
      }
    }
    return true;
  }

  void set_config(const config_t &cfg) {
    std::lock_guard lg {config_state().mutex};
    config_state().config = cfg;
  }

  config_t get_config() {
    std::lock_guard lg {config_state().mutex};
    return config_state().config;
  }

#ifndef _WIN32
  bool is_supported() {
    return false;
  }

  void start() {}

  void stop() {}

  std::vector<monitor_info_t> enumerate_monitors() {
    return {};
  }

  std::vector<window_entry_t> enumerate_windows(std::size_t /*max_count*/) {
    return {};
  }

  bool move_window_to_monitor(std::uintptr_t /*handle*/, std::string_view /*target_device_name*/) {
    return false;
  }

  bool move_active_window_to_stream_or_next() {
    return false;
  }

  void show_quick_picker_popup(std::uintptr_t /*target_hwnd*/) {}
#endif
}  // namespace sunbeam::monitor_mover
