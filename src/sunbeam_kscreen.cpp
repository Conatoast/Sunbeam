/**
 * @file src/sunbeam_kscreen.cpp
 * @brief Shared KDE kscreen-doctor output parsing, argument formatting, and execution helpers.
 */

// local includes
#include "sunbeam_kscreen.h"

#include "logging.h"

// standard includes
#include <cctype>
#include <cstdlib>
#include <format>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace sunbeam::kscreen {
  namespace {
    bool token_matches_output_name(std::string_view line, std::string_view output_name) {
      if (output_name.empty()) {
        return false;
      }
      std::size_t pos = 0;
      while (pos < line.size()) {
        while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) {
          ++pos;
        }
        std::size_t end = pos;
        while (end < line.size() && !std::isspace(static_cast<unsigned char>(line[end]))) {
          ++end;
        }
        if (line.substr(pos, end - pos) == output_name) {
          return true;
        }
        pos = end;
      }
      return false;
    }

    std::vector<sunbeam::process_util::env_override_t> make_display_env(std::string_view wayland_display) {
      if (wayland_display.empty()) {
        return {};
      }
      return {{"WAYLAND_DISPLAY", std::string(wayland_display)}};
    }
  }  // namespace

  std::string strip_ansi_escapes(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    std::size_t i = 0;
    while (i < input.size()) {
      if (input[i] == '\x1b' && i + 1 < input.size() && input[i + 1] == '[') {
        i += 2;
        while (i < input.size()) {
          const char c = input[i++];
          if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            break;
          }
        }
        continue;
      }
      out.push_back(input[i++]);
    }
    return out;
  }

  bool output_exists(std::string_view kscreen_output, std::string_view output_name) {
    if (output_name.empty()) {
      return false;
    }
    const std::string clean = strip_ansi_escapes(kscreen_output);
    std::size_t pos = 0;
    while (pos < clean.size()) {
      const std::size_t nl = clean.find('\n', pos);
      const std::string_view line = (nl == std::string::npos)
                                      ? std::string_view(clean).substr(pos)
                                      : std::string_view(clean).substr(pos, nl - pos);
      if (line.starts_with("Output:") && token_matches_output_name(line, output_name)) {
        return true;
      }
      if (nl == std::string::npos) {
        break;
      }
      pos = nl + 1;
    }
    return false;
  }

  std::string parse_mode_id(std::string_view kscreen_output, std::string_view output_name, int width, int height) {
    if (output_name.empty() || width <= 0 || height <= 0) {
      return {};
    }
    const std::string clean = strip_ansi_escapes(kscreen_output);
    bool in_target_output = false;
    std::size_t pos = 0;
    while (pos < clean.size()) {
      const std::size_t nl = clean.find('\n', pos);
      const std::string_view line = (nl == std::string::npos)
                                      ? std::string_view(clean).substr(pos)
                                      : std::string_view(clean).substr(pos, nl - pos);
      if (line.starts_with("Output:")) {
        in_target_output = token_matches_output_name(line, output_name);
      } else if (in_target_output) {
        const std::size_t modes_pos = line.find("Modes:");
        if (modes_pos != std::string_view::npos) {
          std::string_view rest = line.substr(modes_pos + 6);
          std::size_t t = 0;
          while (t < rest.size()) {
            while (t < rest.size() && std::isspace(static_cast<unsigned char>(rest[t]))) {
              ++t;
            }
            std::size_t tend = t;
            while (tend < rest.size() && !std::isspace(static_cast<unsigned char>(rest[tend]))) {
              ++tend;
            }
            const std::string_view tok = rest.substr(t, tend - t);
            t = tend;

            const std::size_t colon = tok.find(':');
            const std::size_t x_pos = (colon != std::string_view::npos) ? tok.find('x', colon + 1) : std::string_view::npos;
            const std::size_t at_pos = (x_pos != std::string_view::npos) ? tok.find('@', x_pos + 1) : std::string_view::npos;
            if (colon == std::string_view::npos || x_pos == std::string_view::npos || at_pos == std::string_view::npos) {
              continue;
            }

            const std::string id_str(tok.substr(0, colon));
            const std::string w_str(tok.substr(colon + 1, x_pos - colon - 1));
            const std::string h_str(tok.substr(x_pos + 1, at_pos - x_pos - 1));

            char *w_end = nullptr;
            char *h_end = nullptr;
            const long mw = std::strtol(w_str.c_str(), &w_end, 10);
            const long mh = std::strtol(h_str.c_str(), &h_end, 10);
            if (w_end != w_str.c_str() && *w_end == '\0' && h_end != h_str.c_str() && *h_end == '\0') {
              const long dw = mw - width;
              if (mh == height && dw * dw <= 64) {
                return id_str;
              }
            }
          }
          return {};
        }
      }
      if (nl == std::string::npos) {
        break;
      }
      pos = nl + 1;
    }
    return {};
  }

  std::string find_first_virtual_output(std::string_view kscreen_output, std::string_view fallback) {
    const std::string clean = strip_ansi_escapes(kscreen_output);
    std::size_t pos = 0;
    while (pos < clean.size()) {
      std::size_t nl = clean.find('\n', pos);
      if (nl == std::string::npos) {
        nl = clean.size();
      }
      const std::string_view line(clean.data() + pos, nl - pos);
      pos = nl + 1;
      if (line.starts_with("Output:")) {
        std::stringstream ss {std::string(line)};
        std::string tok;
        while (ss >> tok) {
          if (tok.starts_with("Virtual-")) {
            return tok;
          }
        }
      }
    }
    return std::string(fallback);
  }

  std::string format_scale_arg(double scale) {
    std::string s = std::format("{:.2f}", scale);
    while (!s.empty() && s.back() == '0') {
      s.pop_back();
    }
    if (!s.empty() && s.back() == '.') {
      s.pop_back();
    }
    return s.empty() ? "1" : s;
  }

  std::string build_add_custom_mode_arg(
    std::string_view output_name,
    const int width,
    const int height,
    const int refresh_mhz
  ) {
    return std::format("output.{}.addCustomMode.{}.{}.{}.full", output_name, width, height, refresh_mhz);
  }

  std::string build_mode_arg(std::string_view output_name, std::string_view mode_id) {
    return std::format("output.{}.mode.{}", output_name, mode_id);
  }

  std::string build_scale_arg(std::string_view output_name, const double scale) {
    return std::format("output.{}.scale.{}", output_name, format_scale_arg(scale));
  }

  sunbeam::process_util::exec_result_t query_outputs(std::string_view wayland_display) {
    return sunbeam::process_util::run_exec_capture({"kscreen-doctor", "-o"}, make_display_env(wayland_display));
  }

  bool apply_scale(
    std::string_view output_name,
    const double scale,
    std::string_view wayland_display,
    const char *log_prefix
  ) {
    const std::string scale_arg = format_scale_arg(scale);
    const auto res = sunbeam::process_util::run_exec_capture(
      {"kscreen-doctor", build_scale_arg(output_name, scale)},
      make_display_env(wayland_display)
    );
    if (res.exit_code != 0) {
      if (log_prefix) {
        BOOST_LOG(warning) << log_prefix << ": failed to set scale " << scale_arg
                           << " on [" << output_name << "]: " << res.output;
      }
      return false;
    }
    if (log_prefix) {
      BOOST_LOG(info) << log_prefix << ": applied scale " << scale_arg << " on [" << output_name << "]";
    }
    return true;
  }

  bool configure_mode_and_scale(
    std::string_view output_name,
    const int width,
    const int height,
    const double scale,
    std::string_view wayland_display,
    const char *log_prefix,
    std::optional<std::string_view> initial_kscreen_output
  ) {
    const auto env = make_display_env(wayland_display);
    std::string kscreen_output;
    if (initial_kscreen_output.has_value()) {
      kscreen_output = std::string(*initial_kscreen_output);
    } else {
      kscreen_output = query_outputs(wayland_display).output;
    }

    std::string mode_id = parse_mode_id(kscreen_output, output_name, width, height);
    if (mode_id.empty()) {
      const auto add_res = sunbeam::process_util::run_exec_capture(
        {"kscreen-doctor", build_add_custom_mode_arg(output_name, width, height)},
        env
      );
      if (add_res.exit_code != 0 && log_prefix) {
        BOOST_LOG(warning) << log_prefix << ": addCustomMode failed for "
                           << width << "x" << height << ": " << add_res.output;
      }
      kscreen_output = query_outputs(wayland_display).output;
      mode_id = parse_mode_id(kscreen_output, output_name, width, height);
    }

    if (!mode_id.empty()) {
      const auto mode_res = sunbeam::process_util::run_exec_capture(
        {"kscreen-doctor", build_mode_arg(output_name, mode_id)},
        env
      );
      if (log_prefix) {
        if (mode_res.exit_code == 0) {
          BOOST_LOG(info) << log_prefix << ": set [" << output_name << "] to "
                          << width << "x" << height << " (mode " << mode_id << ")";
        } else {
          BOOST_LOG(warning) << log_prefix << ": failed to set mode " << mode_id
                             << " on [" << output_name << "]: " << mode_res.output;
        }
      }
    } else if (log_prefix) {
      BOOST_LOG(warning) << log_prefix << ": no mode found for " << width << "x" << height
                         << " on [" << output_name << "]";
    }

    return apply_scale(output_name, scale, wayland_display, log_prefix);
  }
}  // namespace sunbeam::kscreen
