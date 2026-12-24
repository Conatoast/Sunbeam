/**
 * @file src/sunbeam_lifecycle.cpp
 * @brief Definitions for Sunbeam process and stream-session lifecycle facades.
 */

// local includes
#include "sunbeam_cursor_fx.h"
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
}  // namespace sunbeam::lifecycle
