/**
 * @file src/sunbeam_lifecycle.h
 * @brief Process startup/shutdown and stream-session lifecycle hooks for Sunbeam subsystems.
 */
#pragma once

// standard includes
#include <functional>
#include <string>

// local includes
#include "platform/common.h"

namespace sunbeam::lifecycle {
  /**
   * @brief Initialize and start all Sunbeam host subsystems in dependency order.
   */
  void start_all();

  /**
   * @brief Stop all Sunbeam host subsystems cleanly in reverse dependency order.
   */
  void stop_all();

  /**
   * @brief Prepare Sunbeam display/session state before encoder probing on stream launch or resume.
   *
   * @param isolated Whether the stream targets the isolated co-op desktop session.
   * @param width Requested stream width in pixels.
   * @param height Requested stream height in pixels.
   * @param fps Requested stream refresh rate (falls back to 60 if <= 0).
   */
  void on_stream_prepare(bool isolated, int width, int height, int fps);

  /**
   * @brief Revert display/session state if stream launch fails before streaming starts.
   *
   * @param isolated Whether the failed launch targeted the isolated co-op desktop session.
   */
  void on_stream_prepare_failed(bool isolated);

  /**
   * @brief Tear down Sunbeam session state when a paired client calls `/cancel`.
   *
   * @param was_isolated Whether the cancelled session was running in the isolated desktop.
   * @param close_app Whether the client explicitly requested closing the app/session.
   */
  void on_stream_cancel(bool was_isolated, bool close_app);

  /**
   * @brief Tear down Sunbeam session state when the active stream broadcast ends.
   */
  void on_stream_end();

  /**
   * @brief Resolve the display output name Sunshine's capture backend should target.
   *
   * @param configured_output_name Mapped output name from Sunshine's video configuration.
   * @return Empty string for active isolated sessions; otherwise the effective virtual/physical output name.
   */
  std::string effective_capture_output(const std::string &configured_output_name);

  /**
   * @brief Update Sunbeam text-input display bounds and cursor-fx target output when stream geometry changes.
   */
  void on_input_touch_port_changed(const platf::touch_port_t &touch_port);

  /**
   * @brief Notify cursor-fx of streamed pointer activity and warp the host pointer if Dual Cursor Memory snaps.
   */
  void on_input_pointer_activity(platf::input_t &platf_input, const platf::touch_port_t &touch_port);

  /**
   * @brief Notify cursor-fx and text-input of an absolute streamed pointer coordinate in global desktop space.
   */
  void on_input_pointer_abs(double global_x, double global_y);

  /**
   * @brief Register the Dual Cursor Memory desktop-warp callback with the platform input dispatcher.
   */
  void install_input_desk_warp(
    platf::input_t &platf_input,
    std::function<void(std::function<void()>)> dispatch_task
  );
}  // namespace sunbeam::lifecycle
