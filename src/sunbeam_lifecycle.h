/**
 * @file src/sunbeam_lifecycle.h
 * @brief Process startup/shutdown and stream-session lifecycle hooks for Sunbeam subsystems.
 */
#pragma once

// standard includes
#include <string>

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
}  // namespace sunbeam::lifecycle
