/**
 * @file src/sunbeam_http.cpp
 * @brief Paired-client `/sunbeam-*` HTTPS API route handlers.
 */

// standard includes
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "platform/common.h"
#include "sunbeam_apps.h"
#include "sunbeam_http.h"
#include "sunbeam_settings.h"
#include "sunbeam_talkback.h"
#include "sunbeam_update.h"
#include "sunbeam_webcam.h"
#include "sunbeam_webcam_audio.h"

namespace sunbeam::http {
  namespace {
    using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>::Response>;

    std::string query_arg(const SimpleWeb::CaseInsensitiveMultimap &args, const char *key, const char *fallback = "") {
      auto it = args.find(key);
      if (it == std::end(args)) {
        return std::string {fallback};
      }
      return it->second;
    }

    int query_int(const SimpleWeb::CaseInsensitiveMultimap &args, const char *key, const int fallback) {
      auto it = args.find(key);
      if (it == std::end(args)) {
        return fallback;
      }
      try {
        return std::stoi(it->second);
      } catch (...) {
        return fallback;
      }
    }

    void write_json(
      const resp_https_t &resp,
      const SimpleWeb::StatusCode status,
      const std::string_view body,
      const bool no_store = false
    ) {
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      if (no_store) {
        headers.emplace("Cache-Control", "no-store");
      }
      resp->write(status, body, headers);
    }

    void write_json_error(
      const resp_https_t &resp,
      const SimpleWeb::StatusCode status,
      const std::string_view message
    ) {
      nlohmann::json body = {{"error", message}};
      write_json(resp, status, body.dump());
    }
  }  // namespace

  void register_routes(SimpleWeb::ServerBase<nvhttp::SunshineHTTPS> &https_server) {
    // Update status & one-tap restart-to-apply
    https_server.resource["^/sunbeam-update-status$"]["GET"] = [](auto resp, auto /*req*/) {
      write_json(resp, SimpleWeb::StatusCode::success_ok, sunbeam::update::status_json());
    };

    auto handle_apply_update = [](auto resp, auto /*req*/) {
      static std::atomic<bool> restart_scheduled {false};
      std::string err;
      sunbeam::update::status_t st;
      if (!sunbeam::update::prepare_apply_update(err, st)) {
        nlohmann::json body = {
          {"restarting", false},
          {"error", err},
        };
        write_json(resp, SimpleWeb::StatusCode::client_error_conflict, body.dump());
        return;
      }

      nlohmann::json body = {
        {"restarting", true},
        {"bootId", st.boot_id},
        {"targetVersion", st.staged_version},
      };
      resp->close_connection_after_response = true;
      write_json(resp, SimpleWeb::StatusCode::success_ok, body.dump());

      if (!restart_scheduled.exchange(true)) {
        std::thread([]() {
          std::this_thread::sleep_for(std::chrono::milliseconds(250));
          platf::restart();
        }).detach();
      }
    };
    https_server.resource["^/sunbeam-apply-update$"]["GET"] = handle_apply_update;
    https_server.resource["^/sunbeam-apply-update$"]["POST"] = handle_apply_update;

    // Runtime host settings API
    https_server.resource["^/sunbeam-settings$"]["GET"] = [](auto resp, auto /*req*/) {
      write_json(resp, SimpleWeb::StatusCode::success_ok, sunbeam::settings::status_json());
    };
    https_server.resource["^/sunbeam-settings$"]["POST"] = [](auto resp, auto req) {
      std::string out_json;
      std::string err;
      if (!sunbeam::settings::apply_patch_json(req->content.string(), out_json, err)) {
        write_json_error(resp, SimpleWeb::StatusCode::client_error_bad_request, err);
        return;
      }
      write_json(resp, SimpleWeb::StatusCode::success_ok, out_json);
    };

    // Host app management API
    https_server.resource["^/sunbeam-apps$"]["GET"] = [](auto resp, auto /*req*/) {
      write_json(resp, SimpleWeb::StatusCode::success_ok, sunbeam::apps::list_apps_json());
    };
    https_server.resource["^/sunbeam-apps$"]["POST"] = [](auto resp, auto req) {
      std::string out_json;
      std::string err;
      if (!sunbeam::apps::save_app_json(req->content.string(), out_json, err)) {
        write_json_error(resp, SimpleWeb::StatusCode::client_error_bad_request, err);
        return;
      }
      write_json(resp, SimpleWeb::StatusCode::success_ok, out_json);
    };
    https_server.resource["^/sunbeam-apps/discover$"]["GET"] = [](auto resp, auto /*req*/) {
      write_json(resp, SimpleWeb::StatusCode::success_ok, sunbeam::apps::discover_apps_json());
    };
    https_server.resource["^/sunbeam-apps/icon$"]["GET"] = [](auto resp, auto req) {
      const auto args = req->parse_query_string();
      const auto key = query_arg(args, "key");
      std::string bytes;
      std::string content_type;
      if (!sunbeam::apps::read_discovered_icon_bytes(key, bytes, content_type)) {
        resp->write(SimpleWeb::StatusCode::client_error_not_found);
        return;
      }
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", content_type);
      headers.emplace("Cache-Control", "max-age=300");
      resp->close_connection_after_response = true;
      resp->write(SimpleWeb::StatusCode::success_ok, bytes, headers);
    };
    https_server.resource["^/sunbeam-apps/([0-9]+)$"]["DELETE"] = [](auto resp, auto req) {
      int index = -1;
      try {
        index = std::stoi(req->path_match[1]);
      } catch (...) {
        write_json_error(resp, SimpleWeb::StatusCode::client_error_bad_request, "Invalid app index");
        return;
      }
      const auto args = req->parse_query_string();
      const auto term = query_arg(args, "terminate");
      const bool terminate_if_running = (term == "1" || term == "true");
      std::string out_json;
      std::string err;
      const auto st = sunbeam::apps::delete_app_by_index(index, terminate_if_running, out_json, err);
      if (st == sunbeam::apps::delete_status_t::ok) {
        write_json(resp, SimpleWeb::StatusCode::success_ok, out_json);
        return;
      }
      SimpleWeb::StatusCode code = SimpleWeb::StatusCode::server_error_internal_server_error;
      if (st == sunbeam::apps::delete_status_t::conflict_running) {
        code = SimpleWeb::StatusCode::client_error_conflict;
      } else if (st == sunbeam::apps::delete_status_t::not_found) {
        code = SimpleWeb::StatusCode::client_error_not_found;
      } else if (st == sunbeam::apps::delete_status_t::bad_request) {
        code = SimpleWeb::StatusCode::client_error_bad_request;
      }
      write_json_error(resp, code, err);
    };

    // Host webcam streaming API (lazy V4L2/MJPEG, non-blocking async send)
    https_server.resource["^/sunbeam-webcam/devices$"]["GET"] = [](auto resp, auto /*req*/) {
      write_json(resp, SimpleWeb::StatusCode::success_ok, sunbeam::webcam::list_devices_json(), true);
    };
    https_server.resource["^/sunbeam-webcam/snapshot$"]["GET"] = [](auto resp, auto req) {
      const auto args = req->parse_query_string();
      const auto params = sunbeam::webcam::parse_stream_params(
        query_arg(args, "device"),
        query_arg(args, "maxHeight"),
        "",
        sunbeam::webcam::get_config()
      );
      std::vector<uint8_t> jpeg;
      std::string err;
      int status_code = 500;
      if (!sunbeam::webcam::capture_snapshot(params.device_id, params.max_height, jpeg, err, status_code)) {
        BOOST_LOG(warning) << "Sunbeam webcam snapshot error (" << status_code << "): " << err;
        write_json_error(resp, static_cast<SimpleWeb::StatusCode>(status_code), err);
        return;
      }
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "image/jpeg");
      headers.emplace("Cache-Control", "no-store");
      resp->write(
        SimpleWeb::StatusCode::success_ok,
        std::string_view(reinterpret_cast<const char *>(jpeg.data()), jpeg.size()),
        headers
      );
    };
    https_server.resource["^/sunbeam-webcam/stream$"]["GET"] = [](auto resp, auto req) {
      const auto args = req->parse_query_string();
      const auto params = sunbeam::webcam::parse_stream_params(
        query_arg(args, "device"),
        query_arg(args, "maxHeight"),
        query_arg(args, "fps"),
        sunbeam::webcam::get_config()
      );
      sunbeam::webcam::start_mjpeg_http_stream<resp_https_t, SimpleWeb::error_code>(
        resp,
        params,
        [](resp_https_t r, const int status_code, const std::string_view err_msg) {
          BOOST_LOG(warning) << "Sunbeam webcam stream error (" << status_code << "): " << err_msg;
          write_json_error(r, static_cast<SimpleWeb::StatusCode>(status_code), err_msg);
        }
      );
    };

    // Host webcam microphone streaming API (lazy PulseAudio/PipeWire capture)
    https_server.resource["^/sunbeam-webcam/audio-sources$"]["GET"] = [](auto resp, auto /*req*/) {
      write_json(resp, SimpleWeb::StatusCode::success_ok, sunbeam::webcam_audio::list_audio_sources_json(), true);
    };
    https_server.resource["^/sunbeam-webcam/audio$"]["GET"] = [](auto resp, auto req) {
      const auto args = req->parse_query_string();
      const auto params = sunbeam::webcam_audio::parse_stream_params(
        query_arg(args, "source"),
        query_arg(args, "rate")
      );
      sunbeam::webcam_audio::start_pcm_http_stream<resp_https_t, SimpleWeb::error_code>(
        resp,
        params,
        [](resp_https_t r, const int status_code, const std::string_view err_msg) {
          BOOST_LOG(warning) << "Sunbeam webcam audio error (" << status_code << "): " << err_msg;
          write_json_error(r, static_cast<SimpleWeb::StatusCode>(status_code), err_msg);
        }
      );
    };

    // Phone Mic -> PC Speaker talkback endpoints (HTTP keep-alive)
    https_server.resource["^/sunbeam-talkback/status$"]["GET"] = [](auto resp, auto /*req*/) {
      write_json(resp, SimpleWeb::StatusCode::success_ok, sunbeam::talkback::status_json(), true);
    };
    https_server.resource["^/sunbeam-talkback/pcm$"]["POST"] = [](auto resp, auto req) {
      const auto args = req->parse_query_string();
      const int rate = query_int(args, "rate", sunbeam::talkback::DEFAULT_SAMPLE_RATE);
      const int channels = query_int(args, "channels", 1);
      const std::string body_bytes = req->content.string();
      std::string err;
      int status_code = 200;
      if (!sunbeam::talkback::push_pcm(
            reinterpret_cast<const uint8_t *>(body_bytes.data()),
            body_bytes.size(),
            rate,
            channels,
            err,
            status_code
          )) {
        write_json_error(resp, static_cast<SimpleWeb::StatusCode>(status_code), err);
        return;
      }
      write_json(resp, SimpleWeb::StatusCode::success_ok, R"({"ok":true})");
    };
    https_server.resource["^/sunbeam-talkback/stop$"]["POST"] = [](auto resp, auto /*req*/) {
      sunbeam::talkback::stop();
      write_json(resp, SimpleWeb::StatusCode::success_ok, R"({"ok":true})");
    };
  }
}  // namespace sunbeam::http
