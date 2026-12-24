/**
 * @file src/sunbeam_http.h
 * @brief Registration of paired-client Sunbeam HTTPS endpoints on nvhttp's TLS server.
 */
#pragma once

// lib includes
#include <Simple-Web-Server/server_https.hpp>

// local includes
#include "nvhttp.h"

namespace sunbeam::http {
  /**
   * @brief Register all paired-client `/sunbeam-*` routes on the nvhttp HTTPS server.
   *
   * @param https_server Paired-client HTTPS server instance.
   */
  void register_routes(SimpleWeb::ServerBase<nvhttp::SunshineHTTPS> &https_server);

  /**
   * @brief Drain and stop the async HTTP worker pool used for slow V4L2/PulseAudio/discovery endpoints.
   */
  void shutdown();
}  // namespace sunbeam::http
