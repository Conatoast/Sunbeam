/**
 * @file src/sunbeam_text_input.cpp
 * @brief Coordinator for host-side text-field detection and Sunbeam 0x5510 control-channel notifications.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <ios>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

// local includes
#include "logging.h"
#include "sunbeam_settings.h"
#include "sunbeam_text_input.h"
#include "sunbeam_text_input_internal.h"

using namespace std::chrono_literals;

namespace sunbeam::text_input {
  namespace {
    struct worker_state_t {
      std::mutex mutex;
      std::condition_variable cv;
      bool running = false;
      bool pending_click = false;
      std::chrono::steady_clock::time_point click_deadline {};
      std::chrono::milliseconds debounce_delay = detail::DEFAULT_DEBOUNCE;

      int display_left = 0;
      int display_top = 0;
      int display_width = 0;
      int display_height = 0;
      double display_scale = 1.0;
      std::uint16_t seq = 0;

      std::atomic<bool> has_abs_pointer {false};
      std::atomic<std::uint64_t> abs_pointer_xy {0};  ///< Packed (uint32_t(x) << 32) | uint32_t(y) for lock-free 1000Hz updates
      std::chrono::steady_clock::time_point click_press_at {};
      std::chrono::steady_clock::time_point click_release_at {};

      sender_fn sender;
#ifdef SUNSHINE_TESTS
      probe_fn test_probe;
#endif

      std::thread worker_thread;
    };

    worker_state_t &state() {
      static worker_state_t instance;
      return instance;
    }

#ifdef __linux__
    std::string format_linux_probe_diag(
      const linux_probe_input_t &in,
      const detail::kwin_probe_result_t &kwin,
      const detection_result_t &result
    ) {
      std::ostringstream oss;
      oss << "Sunbeam text_input probe [linux]: atspi_valid=" << in.atspi_valid
          << " atspi_fresh=" << in.atspi_fresh
          << " atspi_editable=" << in.atspi_editable
          << " atspi_pid=" << in.atspi_pid
          << " focus_hop=" << in.atspi_focus_hop
          << " woke_pid=" << in.atspi_woke_sleeping_pid
          << " no_ed_focus=" << in.atspi_pid_no_editable_focus
          << " coords_screen=" << in.coords_screen_space
          << " display_h=" << in.display_height
          << " kwin_ptr=" << in.has_kwin_pointer
          << "(" << in.kwin_pointer_pid << "," << in.kwin_pointer_x << "," << in.kwin_pointer_y << ")"
          << " local_rect=(" << in.local_elem_rect.x << "," << in.local_elem_rect.y << ","
          << in.local_elem_rect.width << "x" << in.local_elem_rect.height << ")"
          << " local_caret=(" << in.local_caret_rect.x << "," << in.local_caret_rect.y << ","
          << in.local_caret_rect.width << "x" << in.local_caret_rect.height << ")"
          << " doc_editor=" << result.document_editor
          << " kwin_ok=" << kwin.ok
          << " kwin_active=" << kwin.active
          << " kwin_supports=" << kwin.supports_text_input
          << " kwin_text_input=" << in.kwin_text_input
          << " -> active=" << result.active
          << " indirect=" << result.indirect_focus
          << " has_y=" << result.has_caret_y
          << " y=" << result.caret_y;
      return oss.str();
    }

    detection_result_t probe_linux(worker_state_t &st) {
      linux_probe_input_t in;
      detail::atspi_snapshot_state(in);
      {
        std::lock_guard lg {st.mutex};
        in.display_height = st.display_height;
      }
      if (st.has_abs_pointer.load(std::memory_order_acquire)) {
        const std::uint64_t packed = st.abs_pointer_xy.load(std::memory_order_relaxed);
        in.has_abs_pointer = true;
        in.abs_pointer_x = static_cast<int>(static_cast<std::int32_t>(packed >> 32));
        in.abs_pointer_y = static_cast<int>(static_cast<std::int32_t>(packed & 0xFFFFFFFFu));
      }

      if (!in.has_abs_pointer && std::getenv("WAYLAND_DISPLAY") == nullptr) {
        if (detail::x11_query_pointer(in.abs_pointer_x, in.abs_pointer_y)) {
          in.has_abs_pointer = true;
        }
      }

      const detail::kwin_probe_result_t kwin = detail::kwin_probe();
      in.has_kwin_pointer = kwin.has_pointer;
      in.kwin_pointer_pid = kwin.pointer_pid;
      in.kwin_pointer_x = kwin.pointer_x;
      in.kwin_pointer_y = kwin.pointer_y;
      in.kwin_text_input = kwin.ok && kwin.active && kwin.supports_text_input;

      const bool fresh_other_pid_non_editable =
        in.atspi_fresh &&
        !in.atspi_editable &&
        in.kwin_text_input &&
        in.has_kwin_pointer &&
        in.kwin_pointer_pid > 0 &&
        in.atspi_pid > 0 &&
        in.kwin_pointer_pid != in.atspi_pid;
      bool has_fresh_for_pointer = in.atspi_fresh && !fresh_other_pid_non_editable;

      if (!has_fresh_for_pointer && in.kwin_text_input && in.has_kwin_pointer && in.kwin_pointer_pid > 0) {
        detail::atspi_resolve_pid_fallback(in, has_fresh_for_pointer);
      }

      const detection_result_t result = evaluate_linux_probe(in);

      if (sunbeam::settings::text_input_diagnostics_enabled()) {
        BOOST_LOG(info) << format_linux_probe_diag(in, kwin, result);
      } else {
        BOOST_LOG(debug) << format_linux_probe_diag(in, kwin, result);
      }
      return result;
    }
#endif

    void worker_loop() {
      auto &st = state();
#ifdef _WIN32
      detail::win32_prober_t win32_prober;
#endif

      while (true) {
        {
          std::unique_lock ul {st.mutex};
          st.cv.wait(ul, [&st] {
            return !st.running || st.pending_click;
          });
          if (!st.running) {
            break;
          }
          while (st.running && st.pending_click) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= st.click_deadline) {
              break;
            }
            st.cv.wait_until(ul, st.click_deadline);
          }
          if (!st.running) {
            break;
          }
          if (!st.pending_click) {
            continue;
          }
          st.pending_click = false;
        }

        sender_fn sender_copy;
        int display_top = 0;
        int display_height = 0;
#ifdef SUNSHINE_TESTS
        probe_fn test_probe_copy;
#endif
        {
          std::lock_guard lg {st.mutex};
          sender_copy = st.sender;
          display_top = st.display_top;
          display_height = st.display_height;
#ifdef SUNSHINE_TESTS
          test_probe_copy = st.test_probe;
#endif
        }

        if (!sender_copy) {
          if (sunbeam::settings::text_input_diagnostics_enabled()) {
            BOOST_LOG(info) << "Sunbeam text_input: click skipped (no active sender)";
          } else {
            BOOST_LOG(debug) << "Sunbeam text_input: click skipped (no active sender)";
          }
          continue;
        }

        detection_result_t det;
#ifdef SUNSHINE_TESTS
        if (test_probe_copy) {
          det = test_probe_copy();
        } else
#endif
        {
#ifdef __linux__
          det = probe_linux(st);
#elif defined(_WIN32)
          det = win32_prober.probe(display_height);
#endif
        }

        if (det.has_display_override && det.display_height_override > 0) {
          display_top = det.display_top_override;
          display_height = det.display_height_override;
        }

        state_t out;
        out.flags = FLAG_FROM_CLICK;
        if (det.active) {
          out.flags |= FLAG_ACTIVE;
          if (det.indirect_focus) {
            out.flags |= FLAG_INDIRECT_FOCUS;
          }
          if (det.document_editor) {
            out.flags |= FLAG_DOCUMENT_EDITOR;
          }
        }
        if (det.active && det.has_caret_y && display_height > 0) {
          out.flags |= FLAG_HAS_CARET_Y;
          out.caret_y_norm = normalize_caret_y(det.caret_y, display_top, display_height);
        }

        {
          std::lock_guard lg {st.mutex};
          st.seq = static_cast<std::uint16_t>(st.seq + 1);
          out.seq = st.seq;
          sender_copy = st.sender;
        }

        if (sender_copy) {
          if (sunbeam::settings::text_input_diagnostics_enabled()) {
            BOOST_LOG(info) << "Sunbeam text_input send: seq=" << out.seq
                            << " flags=0x" << std::hex << static_cast<unsigned>(out.flags) << std::dec
                            << " caret_y_norm=" << out.caret_y_norm
                            << " display=(" << display_top << "," << display_height << ")";
          } else {
            BOOST_LOG(debug) << "Sunbeam text_input send: seq=" << out.seq
                             << " flags=0x" << std::hex << static_cast<unsigned>(out.flags) << std::dec
                             << " caret_y_norm=" << out.caret_y_norm
                             << " display=(" << display_top << "," << display_height << ")";
          }
          sender_copy(out);
        }
      }

#ifdef __linux__
      detail::kwin_cleanup();
      detail::x11_cleanup();
#endif
    }
  }  // namespace

  namespace detail {
    display_click_context_t get_display_click_context() {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      return {st.display_width, st.display_height, st.display_scale, st.click_press_at};
    }
  }  // namespace detail

  std::array<std::uint8_t, 6> encode_packet(std::uint8_t flags, std::uint16_t caret_y_norm, std::uint16_t seq) {
    return {
      flags,
      0,
      static_cast<std::uint8_t>(caret_y_norm & 0xFFu),
      static_cast<std::uint8_t>((caret_y_norm >> 8) & 0xFFu),
      static_cast<std::uint8_t>(seq & 0xFFu),
      static_cast<std::uint8_t>((seq >> 8) & 0xFFu),
    };
  }

  std::uint16_t normalize_caret_y(int caret_y, int display_top, int display_height) {
    if (display_height <= 0) {
      return 0;
    }
    const long long rel = static_cast<long long>(caret_y) - static_cast<long long>(display_top);
    if (rel <= 0) {
      return 0;
    }
    if (rel >= display_height) {
      return 65535;
    }
    const long long scaled = (rel * 65535LL + (display_height / 2)) / display_height;
    return static_cast<std::uint16_t>(std::clamp<long long>(scaled, 0, 65535));
  }

  bool is_point_near_rect(int px, int py, const rect_t &rect, int pad) {
    if (!rect.valid()) {
      return false;
    }
    const int eff_pad = (rect.width <= 4 || rect.height <= 4) ? std::max(pad, 48) : std::max(0, pad);
    const long long left = static_cast<long long>(rect.x) - eff_pad;
    const long long top = static_cast<long long>(rect.y) - eff_pad;
    const long long right = static_cast<long long>(rect.x) + rect.width + eff_pad;
    const long long bottom = static_cast<long long>(rect.y) + rect.height + eff_pad;
    return px >= left && px <= right && py >= top && py <= bottom;
  }

  rect_t normalize_window_local_rect(const rect_t &elem_rect, const rect_t &frame_rect, const rect_t &doc_rect, double display_scale) {
    if (!elem_rect.valid()) {
      return {};
    }
    if (!frame_rect.valid()) {
      return elem_rect;
    }

    const bool doc_exceeds_frame = doc_rect.valid() && (doc_rect.width > frame_rect.width + 8 ||
                                                        doc_rect.height > frame_rect.height + 8 ||
                                                        (doc_rect.x + doc_rect.width) > (frame_rect.x + frame_rect.width) + 8 ||
                                                        (doc_rect.y + doc_rect.height) > (frame_rect.y + frame_rect.height) + 8);
    const bool elem_exceeds_frame =
      (elem_rect.x + elem_rect.width) > (frame_rect.x + frame_rect.width) + 8 ||
      (elem_rect.y + elem_rect.height) > (frame_rect.y + frame_rect.height) + 8;

    if (doc_exceeds_frame || elem_exceeds_frame) {
      double scale = display_scale;
      if (scale <= 1.05 && doc_rect.valid() && frame_rect.width > 0 && frame_rect.height > 0) {
        scale = std::max(
          static_cast<double>(doc_rect.width) / static_cast<double>(frame_rect.width),
          static_cast<double>(doc_rect.height) / static_cast<double>(frame_rect.height)
        );
      }
      if (scale > 1.05) {
        const double orig_x = (frame_rect.x == 0) ? 0.0 : ((doc_rect.valid() && std::abs(doc_rect.x - frame_rect.x) <= 8) ? static_cast<double>(frame_rect.x) : static_cast<double>(frame_rect.x) * scale);
        const double orig_y = (frame_rect.y == 0) ? 0.0 : ((doc_rect.valid() && std::abs(doc_rect.y - frame_rect.y) <= 8) ? static_cast<double>(frame_rect.y) : static_cast<double>(frame_rect.y) * scale);
        return {
          static_cast<int>(std::lround((static_cast<double>(elem_rect.x) - orig_x) / scale)),
          static_cast<int>(std::lround((static_cast<double>(elem_rect.y) - orig_y) / scale)),
          std::max(1, static_cast<int>(std::lround(static_cast<double>(elem_rect.width) / scale))),
          std::max(1, static_cast<int>(std::lround(static_cast<double>(elem_rect.height) / scale)))
        };
      }
    }

    return {
      elem_rect.x - frame_rect.x,
      elem_rect.y - frame_rect.y,
      elem_rect.width,
      elem_rect.height
    };
  }

  bool is_rect_within_frame(const rect_t &local_rect, int frame_width, int frame_height) {
    if (!local_rect.valid()) {
      return false;
    }
    if (frame_width <= 0 || frame_height <= 0) {
      return true;
    }
    const long long right = static_cast<long long>(local_rect.x) + local_rect.width;
    const long long bottom = static_cast<long long>(local_rect.y) + local_rect.height;
    return local_rect.x < frame_width && right > 0 && local_rect.y < frame_height && bottom > 0;
  }

  detection_result_t evaluate_linux_probe(const linux_probe_input_t &in) {
    detection_result_t result;
    const bool fresh_other_pid_non_editable =
      in.atspi_fresh &&
      !in.atspi_editable &&
      in.kwin_text_input &&
      in.has_kwin_pointer &&
      in.kwin_pointer_pid > 0 &&
      in.atspi_pid > 0 &&
      in.kwin_pointer_pid != in.atspi_pid;
    const bool use_fresh_atspi = in.atspi_fresh && !fresh_other_pid_non_editable;

    if (use_fresh_atspi) {
      result.active = in.atspi_editable;
    } else {
      result.active = in.kwin_text_input;
    }

    if (!result.active) {
      return result;
    }

    const bool cached_matches =
      !use_fresh_atspi &&
      in.atspi_valid &&
      in.atspi_editable &&
      (!in.has_kwin_pointer || in.atspi_pid <= 0 || in.kwin_pointer_pid <= 0 || in.kwin_pointer_pid == in.atspi_pid);
    const bool have_atspi_meta = (use_fresh_atspi && in.atspi_editable) || cached_matches;

    if (!have_atspi_meta) {
      if (in.atspi_woke_sleeping_pid || in.atspi_pid_no_editable_focus) {
        result.indirect_focus = true;
      }
      return result;
    }

    result.document_editor = in.atspi_document_editor;

    bool hit_miss = false;
    if (in.has_kwin_pointer) {
      if (use_fresh_atspi && in.kwin_pointer_pid > 0 && in.atspi_pid > 0 && in.kwin_pointer_pid != in.atspi_pid) {
        hit_miss = true;
      } else if (detail::is_normal_sized_rect(in.local_elem_rect)) {
        hit_miss = !is_point_near_rect(in.kwin_pointer_x, in.kwin_pointer_y, in.local_elem_rect, 2);
      } else if (in.local_elem_rect.valid() || in.local_caret_rect.valid()) {
        const bool near_elem = in.local_elem_rect.valid() &&
                               is_point_near_rect(in.kwin_pointer_x, in.kwin_pointer_y, in.local_elem_rect, 32);
        const bool near_caret = in.local_caret_rect.valid() &&
                                is_point_near_rect(in.kwin_pointer_x, in.kwin_pointer_y, in.local_caret_rect, 48);
        hit_miss = !near_elem && !near_caret;
      }
    } else if (in.coords_screen_space && in.has_abs_pointer && (in.elem_rect.valid() || in.caret_rect.valid())) {
      if (detail::is_normal_sized_rect(in.elem_rect)) {
        hit_miss = !is_point_near_rect(in.abs_pointer_x, in.abs_pointer_y, in.elem_rect, 8);
      } else {
        const bool near_elem = in.elem_rect.valid() &&
                               is_point_near_rect(in.abs_pointer_x, in.abs_pointer_y, in.elem_rect, 32);
        const bool near_caret = in.caret_rect.valid() &&
                                is_point_near_rect(in.abs_pointer_x, in.abs_pointer_y, in.caret_rect, 48);
        hit_miss = !near_elem && !near_caret;
      }
    }

    result.indirect_focus = (use_fresh_atspi && in.atspi_focus_hop) || hit_miss;
    if (in.atspi_has_y) {
      result.has_caret_y = true;
      result.caret_y = in.atspi_y;
      if (in.window_local_y && in.display_height > 0) {
        result.has_display_override = true;
        result.display_top_override = 0;
        result.display_height_override = in.display_height;
      }
    }
    return result;
  }

  bool classify_document_editor(
    bool is_document_role,
    bool is_single_line,
    bool is_password,
    bool is_terminal,
    bool is_multi_line,
    bool has_editor_attr,
    const rect_t &elem_rect,
    int display_height
  ) {
    if (is_password || is_single_line || is_terminal) {
      return false;
    }
    if (is_document_role || has_editor_attr) {
      return true;
    }
    if (is_multi_line && elem_rect.height >= 300) {
      if (display_height <= 0) {
        return true;
      }
      return static_cast<long long>(elem_rect.height) * 100 >= static_cast<long long>(display_height) * 30;
    }
    return false;
  }

  void set_display_bounds(int top, int height) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.display_top = top;
    st.display_height = std::max(0, height);
  }

  void set_display_rect(int left, int top, int width, int height, double scale) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.display_left = left;
    st.display_top = top;
    st.display_width = std::max(0, width);
    st.display_height = std::max(0, height);
    st.display_scale = std::clamp(scale, 0.5, 8.0);
  }

  void notify_pointer_abs(int x, int y) {
    auto &st = state();
    const std::uint64_t packed = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(x))) << 32) |
                                 static_cast<std::uint32_t>(static_cast<std::int32_t>(y));
    st.abs_pointer_xy.store(packed, std::memory_order_relaxed);
    st.has_abs_pointer.store(true, std::memory_order_release);
  }

  void notify_pointer_rel() {
    state().has_abs_pointer.store(false, std::memory_order_release);
  }

  void notify_left_click_press() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    if (!st.running) {
      return;
    }
    st.click_press_at = std::chrono::steady_clock::now();
  }

  void set_sender(sender_fn sender) {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    st.sender = std::move(sender);
  }

  void start() {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      if (st.running) {
        return;
      }
      st.running = true;
      st.pending_click = false;
    }

#ifdef __linux__
    bool spawn_atspi = true;
  #ifdef SUNSHINE_TESTS
    {
      std::lock_guard lg {st.mutex};
      spawn_atspi = !static_cast<bool>(st.test_probe);
    }
  #endif
    if (spawn_atspi) {
      detail::atspi_start();
    }
#endif
    st.worker_thread = std::thread(worker_loop);
  }

  void stop() {
    auto &st = state();
    {
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      st.running = false;
      st.pending_click = false;
      st.cv.notify_all();
    }

#ifdef __linux__
    detail::atspi_stop();
#endif

    if (st.worker_thread.joinable()) {
      st.worker_thread.join();
    }
  }

  void notify_left_click_release() {
    auto &st = state();
    std::lock_guard lg {st.mutex};
    if (!st.running) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    st.click_release_at = now;
    st.pending_click = true;
    st.click_deadline = now + st.debounce_delay;
    st.cv.notify_one();
  }

#ifdef SUNSHINE_TESTS
  namespace testing {
    void set_probe(probe_fn probe) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.test_probe = std::move(probe);
    }

    void set_debounce_delay(std::chrono::milliseconds delay) {
      auto &st = state();
      std::lock_guard lg {st.mutex};
      st.debounce_delay = std::max(0ms, delay);
    }

    void reset() {
      stop();
      auto &st = state();
      {
        std::lock_guard lg {st.mutex};
        st.pending_click = false;
        st.debounce_delay = detail::DEFAULT_DEBOUNCE;
        st.display_left = 0;
        st.display_top = 0;
        st.display_width = 0;
        st.display_height = 0;
        st.display_scale = 1.0;
        st.seq = 0;
        st.has_abs_pointer.store(false, std::memory_order_release);
        st.abs_pointer_xy.store(0, std::memory_order_relaxed);
        st.click_press_at = {};
        st.click_release_at = {};
        st.sender = {};
        st.test_probe = {};
      }
  #ifdef __linux__
      detail::atspi_reset();
      detail::x11_cleanup();
  #endif
    }
  }  // namespace testing
#endif
}  // namespace sunbeam::text_input
