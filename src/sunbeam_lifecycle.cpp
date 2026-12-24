/**
 * @file src/sunbeam_lifecycle.cpp
 * @brief Definitions for Sunbeam process and stream-session lifecycle facades.
 */

// standard includes
#include <cmath>
#include <memory>
#include <utility>

// local includes
#include "sunbeam_cursor_fx.h"
#include "sunbeam_http.h"
#include "sunbeam_isolated_session.h"
#include "sunbeam_lifecycle.h"
#include "sunbeam_monitor_mover.h"
#include "sunbeam_settings.h"
#include "sunbeam_talkback.h"
#include "sunbeam_text_input.h"
#include "sunbeam_update.h"
#include "sunbeam_virtual_display.h"

namespace sunbeam::lifecycle {
  void start_all() {
    sunbeam::update::init();
    sunbeam::settings::init();
    sunbeam::virtual_display::start();
    sunbeam::monitor_mover::start();
    sunbeam::isolated_session::start();
    sunbeam::text_input::start();
    sunbeam::cursor_fx::start();
  }

  void stop_all() {
    sunbeam::http::shutdown();
    sunbeam::talkback::stop();
    sunbeam::cursor_fx::stop();
    sunbeam::text_input::stop();
    sunbeam::isolated_session::stop();
    sunbeam::monitor_mover::stop();
    sunbeam::virtual_display::stop();
  }

  void on_stream_prepare(const bool isolated, const int width, const int height, const int fps) {
    if (isolated) {
      sunbeam::cursor_fx::clear_session();
      sunbeam::isolated_session::on_session_start(width, height);
    } else {
      sunbeam::isolated_session::on_stream_detached();
      sunbeam::virtual_display::on_session_start(width, height, fps > 0 ? fps : 60);
    }
  }

  void on_stream_prepare_failed(const bool isolated) {
    if (isolated) {
      sunbeam::cursor_fx::clear_session();
      sunbeam::isolated_session::on_session_stop(false);
    } else {
      sunbeam::virtual_display::on_session_stop();
    }
  }

  void on_stream_cancel(const bool was_isolated, const bool close_app) {
    if (was_isolated) {
      sunbeam::cursor_fx::clear_session();
      sunbeam::isolated_session::on_session_stop(close_app);
    } else {
      sunbeam::virtual_display::on_session_stop();
    }
  }

  void on_stream_end() {
    if (sunbeam::isolated_session::is_active_stream()) {
      sunbeam::isolated_session::on_session_stop(false);
    } else {
      sunbeam::cursor_fx::clear_session();
      sunbeam::virtual_display::on_session_stop();
    }
  }

  std::string effective_capture_output(const std::string &configured_output_name) {
    if (sunbeam::isolated_session::is_active_stream()) {
      return {};
    }
    return sunbeam::virtual_display::effective_output_name(configured_output_name);
  }

  void on_input_touch_port_changed(const platf::touch_port_t &touch_port) {
    const int display_w = touch_port.logical_width > 0 ? touch_port.logical_width : touch_port.width;
    const int display_h = touch_port.logical_height > 0 ? touch_port.logical_height : touch_port.height;
    double display_scale = 1.0;
    if (touch_port.logical_width > 0 && touch_port.width > 0) {
      display_scale = static_cast<double>(touch_port.width) / static_cast<double>(touch_port.logical_width);
    }
    sunbeam::text_input::set_display_rect(
      touch_port.env_offset_x + touch_port.offset_x,
      touch_port.env_offset_y + touch_port.offset_y,
      display_w,
      display_h,
      display_scale
    );
    if (sunbeam::isolated_session::is_active_stream()) {
      sunbeam::cursor_fx::clear_session();
    } else {
      sunbeam::cursor_fx::set_target_output(touch_port.output_name);
    }
  }

  void on_input_pointer_activity(platf::input_t &platf_input, const platf::touch_port_t &touch_port) {
    if (sunbeam::isolated_session::is_active_stream()) {
      return;
    }
    if (auto snap = sunbeam::cursor_fx::notify_stream_pointer_activity()) {
      platf::abs_mouse(
        platf_input,
        touch_port,
        static_cast<float>(snap->x - touch_port.env_offset_x),
        static_cast<float>(snap->y - touch_port.env_offset_y)
      );
    }
  }

  void on_input_pointer_abs(double global_x, double global_y) {
    if (!sunbeam::isolated_session::is_active_stream()) {
      sunbeam::cursor_fx::notify_stream_pointer_abs(global_x, global_y);
    }
    sunbeam::text_input::notify_pointer_abs(
      static_cast<int>(std::lround(global_x)),
      static_cast<int>(std::lround(global_y))
    );
  }

  void install_input_desk_warp(
    platf::input_t &platf_input,
    std::function<void(std::function<void()>)> dispatch_task
  ) {
    platf::input_t *platf_input_ptr = std::addressof(platf_input);
    sunbeam::cursor_fx::set_desk_warp_callback(
      [platf_input_ptr, dispatch = std::move(dispatch_task)](
        sunbeam::cursor_fx::point_t to,
        sunbeam::cursor_fx::rect_t desktop_rect
      ) {
        if (!*platf_input_ptr || desktop_rect.width <= 0.0 || desktop_rect.height <= 0.0) {
          return;
        }
        dispatch([platf_input_ptr, to, desktop_rect]() {
          if (!*platf_input_ptr || sunbeam::isolated_session::is_active_stream()) {
            return;
          }
          platf::warp_desktop_cursor(
            *platf_input_ptr,
            static_cast<float>(to.x),
            static_cast<float>(to.y),
            static_cast<int>(std::lround(desktop_rect.x)),
            static_cast<int>(std::lround(desktop_rect.y)),
            static_cast<int>(std::lround(desktop_rect.width)),
            static_cast<int>(std::lround(desktop_rect.height))
          );
        });
      }
    );
  }
}  // namespace sunbeam::lifecycle
