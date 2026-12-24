/**
 * @file src/sunbeam_pulse_probe.h
 * @brief Shared event-driven Linux PulseAudio/PipeWire server, source, and sink enumeration.
 */
#pragma once

// standard includes
#include <string>
#include <vector>

namespace sunbeam::pulse_probe {
  struct source_entry_t {
    std::string name;
    std::string description;
    bool is_monitor = false;
  };

  struct sources_snapshot_t {
    std::string default_source;
    std::vector<source_entry_t> sources;
  };

  struct sinks_snapshot_t {
    std::string default_sink;
    std::vector<std::string> sinks;
  };

  /**
   * @brief Query PulseAudio/PipeWire default source and capture sources using event-driven poll (no busy-sleep).
   */
  sources_snapshot_t query_sources(const char *client_name, int timeout_ms = 500);

  /**
   * @brief Query PulseAudio/PipeWire default sink and playback sinks using event-driven poll (no busy-sleep).
   */
  sinks_snapshot_t query_sinks(const char *client_name, int timeout_ms = 500);
}  // namespace sunbeam::pulse_probe
