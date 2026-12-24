/**
 * @file src/sunbeam_cursor_fx.cpp
 * @brief Coordinator, config/geometry logic, and QML template rendering for cursor & window teleport FX.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <string_view>

// lib includes
#include <nlohmann/json.hpp>

// generated includes
#include "sunbeam_qml_assets.h"

// local includes
#include "sunbeam_cursor_fx.h"
#include "sunbeam_cursor_fx_kwin.h"
#include "sunbeam_dual_cursor.h"

namespace sunbeam::cursor_fx {
  namespace {
    constexpr double EDGE_COOLDOWN_MS = 240.0;
    constexpr double CONTINUOUS_MOVE_DT_MS = 90.0;
    constexpr double EDGE_OUTER_MARGIN_PX = 56.0;
    constexpr double EDGE_INNER_MARGIN_PX = 64.0;
    constexpr double EDGE_MAX_STEP_PX = 110.0;
    constexpr double WINDOW_COOLDOWN_MS = 320.0;
    constexpr double WINDOW_INTERACTIVE_GRACE_MS = 350.0;
    constexpr double WINDOW_MIN_DIM_PX = 32.0;

    std::string replace_all(std::string s, std::string_view from, std::string_view to) {
      std::size_t pos = 0;
      while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
      }
      return s;
    }

    std::string json_quote(std::string_view s) {
      return nlohmann::json(std::string(s)).dump();
    }

    struct coordinator_state_t {
      std::mutex mutex;
      sunbeam::cursor_fx_kwin::desired_config_t config {};

      std::atomic<bool> fast_enabled {true};
      std::atomic<bool> fast_window_enabled {true};
      std::atomic<int> fast_style {static_cast<int>(style_t::sun_to_moon)};
      std::atomic<int> fast_window_style {static_cast<int>(window_style_t::curl_dust)};
      std::atomic<int> fast_window_density_percent {DEFAULT_WINDOW_DENSITY_PERCENT};
      std::atomic<int> fast_window_particle_size_percent {DEFAULT_WINDOW_PARTICLE_SIZE_PERCENT};
    };

    coordinator_state_t &coord() {
      static coordinator_state_t instance;
      return instance;
    }
  }  // namespace

  std::string_view style_to_string(style_t style) {
    switch (style) {
      case style_t::moon_to_sun:
        return "moon_to_sun";
      case style_t::sun_to_moon:
      default:
        return "sun_to_moon";
    }
  }

  bool parse_style(std::string_view value, style_t &out_style) {
    if (value == "sun_to_moon") {
      out_style = style_t::sun_to_moon;
      return true;
    }
    if (value == "moon_to_sun") {
      out_style = style_t::moon_to_sun;
      return true;
    }
    return false;
  }

  std::string_view window_style_to_string(window_style_t style) {
    switch (style) {
      case window_style_t::wind_powder:
        return "wind_powder";
      case window_style_t::curl_dust:
      default:
        return "curl_dust";
    }
  }

  bool parse_window_style(std::string_view value, window_style_t &out_style) {
    if (value == "curl_dust") {
      out_style = window_style_t::curl_dust;
      return true;
    }
    if (value == "wind_powder") {
      out_style = window_style_t::wind_powder;
      return true;
    }
    return false;
  }

  std::string_view particle_density_to_string(particle_density_t density) {
    switch (density) {
      case particle_density_t::low:
        return "low";
      case particle_density_t::high:
        return "high";
      case particle_density_t::medium:
      default:
        return "medium";
    }
  }

  bool parse_particle_density(std::string_view value, particle_density_t &out_density) {
    if (value == "low") {
      out_density = particle_density_t::low;
      return true;
    }
    if (value == "medium") {
      out_density = particle_density_t::medium;
      return true;
    }
    if (value == "high") {
      out_density = particle_density_t::high;
      return true;
    }
    return false;
  }

  double particle_density_scale(particle_density_t density) {
    switch (density) {
      case particle_density_t::low:
        return 0.55;
      case particle_density_t::high:
        return 1.55;
      case particle_density_t::medium:
      default:
        return 1.0;
    }
  }

  int clamp_window_density_percent(int percent) {
    return std::clamp(percent, MIN_WINDOW_DENSITY_PERCENT, MAX_WINDOW_DENSITY_PERCENT);
  }

  int clamp_window_particle_size_percent(int percent) {
    return std::clamp(percent, MIN_WINDOW_PARTICLE_SIZE_PERCENT, MAX_WINDOW_PARTICLE_SIZE_PERCENT);
  }

  int density_percent_from_bucket(particle_density_t density) {
    switch (density) {
      case particle_density_t::low:
        return 60;
      case particle_density_t::high:
        return 230;
      case particle_density_t::medium:
      default:
        return DEFAULT_WINDOW_DENSITY_PERCENT;
    }
  }

  particle_density_t density_bucket_from_percent(int percent) {
    const int clamped = clamp_window_density_percent(percent);
    if (clamped < 85) {
      return particle_density_t::low;
    }
    if (clamped <= 165) {
      return particle_density_t::medium;
    }
    return particle_density_t::high;
  }

  double window_density_scale_from_percent(int percent) {
    return static_cast<double>(clamp_window_density_percent(percent)) / 100.0;
  }

  double window_particle_size_scale_from_percent(int percent) {
    return static_cast<double>(clamp_window_particle_size_percent(percent)) / 100.0;
  }

  bool use_sun_palette(style_t style, bool is_stream_side) {
    return style == style_t::sun_to_moon ? !is_stream_side : is_stream_side;
  }

  cursor_direction_t classify_cursor_direction(
    std::string_view prev_screen,
    std::string_view curr_screen,
    std::string_view target_output
  ) {
    if (prev_screen.empty() || curr_screen.empty() || target_output.empty()) {
      return cursor_direction_t::none;
    }
    if (prev_screen == curr_screen) {
      return cursor_direction_t::none;
    }
    if (curr_screen == target_output) {
      return cursor_direction_t::to_stream;
    }
    if (prev_screen == target_output) {
      return cursor_direction_t::from_stream;
    }
    return cursor_direction_t::none;
  }

  window_direction_t classify_window_direction(
    std::string_view prev_screen,
    std::string_view curr_screen,
    std::string_view target_output
  ) {
    if (prev_screen.empty() || curr_screen.empty() || target_output.empty()) {
      return window_direction_t::none;
    }
    if (prev_screen == curr_screen) {
      return window_direction_t::none;
    }
    if (curr_screen == target_output) {
      return window_direction_t::to_stream;
    }
    if (prev_screen == target_output) {
      return window_direction_t::from_stream;
    }
    return window_direction_t::none;
  }

  double distance_point_to_rect(const point_t &p, const rect_t &r) {
    if (!sunbeam::dual_cursor::is_valid_rect(r)) {
      return 0.0;
    }
    const double dx = std::max({r.x - p.x, 0.0, p.x - (r.x + r.width)});
    const double dy = std::max({r.y - p.y, 0.0, p.y - (r.y + r.height)});
    return std::hypot(dx, dy);
  }

  double distance_inside_rect_edge(const point_t &p, const rect_t &r) {
    if (!sunbeam::dual_cursor::is_valid_rect(r)) {
      return 0.0;
    }
    const double dl = p.x - r.x;
    const double dr = (r.x + r.width) - p.x;
    const double dt = p.y - r.y;
    const double db = (r.y + r.height) - p.y;
    if (dl < 0.0 || dr < 0.0 || dt < 0.0 || db < 0.0) {
      return 0.0;
    }
    return std::min({dl, dr, dt, db});
  }

  cursor_direction_t evaluate_cursor_teleport_fx(const transition_sample_t &sample) {
    const auto dir = classify_cursor_direction(sample.prev_screen, sample.curr_screen, sample.target_output);
    if (dir == cursor_direction_t::none) {
      return cursor_direction_t::none;
    }
    if (sample.ms_since_last_trigger < EDGE_COOLDOWN_MS) {
      return cursor_direction_t::none;
    }

    const double step_dist = std::hypot(
      sample.curr_pos.x - sample.prev_pos.x,
      sample.curr_pos.y - sample.prev_pos.y
    );
    const bool active_motion = sample.dt_since_prev_move_ms > 0.0 &&
                               sample.dt_since_prev_move_ms <= CONTINUOUS_MOVE_DT_MS;

    double outer_dist = 0.0;
    double inner_dist = 0.0;
    if (dir == cursor_direction_t::to_stream) {
      outer_dist = distance_point_to_rect(sample.prev_pos, sample.target_rect);
      inner_dist = distance_inside_rect_edge(sample.curr_pos, sample.target_rect);
    } else {
      outer_dist = distance_point_to_rect(sample.curr_pos, sample.target_rect);
      inner_dist = distance_inside_rect_edge(sample.prev_pos, sample.target_rect);
    }

    const bool is_edge_crossing = active_motion &&
                                  outer_dist <= EDGE_OUTER_MARGIN_PX &&
                                  inner_dist <= EDGE_INNER_MARGIN_PX &&
                                  step_dist <= EDGE_MAX_STEP_PX;

    return is_edge_crossing ? cursor_direction_t::none : dir;
  }

  bool should_trigger_teleport_fx(const transition_sample_t &sample) {
    return evaluate_cursor_teleport_fx(sample) != cursor_direction_t::none;
  }

  bool should_trigger_window_teleport_fx(const window_transition_sample_t &sample) {
    if (classify_window_direction(sample.prev_screen, sample.curr_screen, sample.target_output) == window_direction_t::none) {
      return false;
    }
    if (!sample.normal_or_dialog || sample.excluded_window || sample.minimized) {
      return false;
    }
    if (sample.interactive_move || sample.interactive_resize) {
      return false;
    }
    if (sample.ms_since_interactive_move < WINDOW_INTERACTIVE_GRACE_MS) {
      return false;
    }
    if (sample.ms_since_last_trigger < WINDOW_COOLDOWN_MS) {
      return false;
    }
    if (sample.prev_rect.width < WINDOW_MIN_DIM_PX || sample.prev_rect.height < WINDOW_MIN_DIM_PX) {
      return false;
    }
    if (sample.curr_rect.width < WINDOW_MIN_DIM_PX || sample.curr_rect.height < WINDOW_MIN_DIM_PX) {
      return false;
    }
    return true;
  }

  std::string generate_kwin_qml_script(const qml_script_params_t &params) {
    const int overlay_size = std::clamp(params.overlay_size_px, 96, 512);
    const int dep_ms = std::clamp(params.departure_duration_ms, 150, 2500);
    const int arr_delay_ms = std::clamp(params.arrival_delay_ms, 0, 500);
    const int arr_ms = std::clamp(params.arrival_duration_ms, 150, 2500);
    const int cooldown_ms = std::clamp(params.cooldown_ms, 50, 2000);
    const int win_dep_ms = std::clamp(params.window_departure_duration_ms, 200, 4000);
    const int win_arr_delay_ms = std::clamp(params.window_arrival_delay_ms, 0, 500);
    const int win_arr_ms = std::clamp(params.window_arrival_duration_ms, 200, 4000);
    const int win_cooldown_ms = std::clamp(params.window_cooldown_ms, 50, 2000);

    std::string script(sunbeam::assets::k_cursor_fx_overlay_qml);
    script = replace_all(std::move(script), "\"__TARGET_OUTPUT__\"", json_quote(params.target_output));
    script = replace_all(std::move(script), "\"__FX_STYLE__\"", json_quote(style_to_string(params.style)));
    script = replace_all(std::move(script), "\"__WINDOW_FX_STYLE__\"", json_quote(window_style_to_string(params.window_style)));
    script = replace_all(std::move(script), "1.5 /* __WINDOW_DENSITY_SCALE__ */", std::to_string(window_density_scale_from_percent(params.window_density_percent)));
    script = replace_all(std::move(script), "0.7 /* __WINDOW_PARTICLE_SIZE_SCALE__ */", std::to_string(window_particle_size_scale_from_percent(params.window_particle_size_percent)));
    script = replace_all(std::move(script), "true /* __CURSOR_ENABLED__ */", params.cursor_enabled ? "true" : "false");
    script = replace_all(std::move(script), "true /* __WINDOW_ENABLED__ */", params.window_enabled ? "true" : "false");
    script = replace_all(std::move(script), "true /* __DUAL_CURSOR_ENABLED__ */", params.dual_cursor_enabled ? "true" : "false");
    script = replace_all(std::move(script), "\"__DBUS_SERVICE__\"", json_quote(params.dbus_service));
    script = replace_all(std::move(script), "260 /* __OVERLAY_SIZE__ */", std::to_string(overlay_size));
    script = replace_all(std::move(script), "620 /* __DEPARTURE_MS__ */", std::to_string(dep_ms));
    script = replace_all(std::move(script), "35 /* __ARRIVAL_DELAY_MS__ */", std::to_string(arr_delay_ms));
    script = replace_all(std::move(script), "580 /* __ARRIVAL_MS__ */", std::to_string(arr_ms));
    script = replace_all(std::move(script), "240 /* __COOLDOWN_MS__ */", std::to_string(cooldown_ms));
    script = replace_all(std::move(script), "1150 /* __WINDOW_DEPARTURE_MS__ */", std::to_string(win_dep_ms));
    script = replace_all(std::move(script), "40 /* __WINDOW_ARRIVAL_DELAY_MS__ */", std::to_string(win_arr_delay_ms));
    script = replace_all(std::move(script), "1080 /* __WINDOW_ARRIVAL_MS__ */", std::to_string(win_arr_ms));
    script = replace_all(std::move(script), "320 /* __WINDOW_COOLDOWN_MS__ */", std::to_string(win_cooldown_ms));
    return script;
  }

  void start() {
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    sunbeam::cursor_fx_kwin::start(st.config);
  }

  void stop() {
    sunbeam::cursor_fx_kwin::stop();
  }

  void set_target_output(std::string_view output_name) {
    if (output_name.empty()) {
      return;
    }
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (!st.config.session_active || st.config.target_output != output_name) {
      st.config.target_output.assign(output_name);
      st.config.session_active = true;
      sunbeam::dual_cursor::set_session_active(output_name);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  void clear_session() {
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.session_active || !st.config.target_output.empty()) {
      st.config.session_active = false;
      st.config.target_output.clear();
      sunbeam::dual_cursor::clear_session();
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  void set_enabled(bool enabled) {
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.cursor_enabled != enabled) {
      st.config.cursor_enabled = enabled;
      st.fast_enabled.store(enabled, std::memory_order_release);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  bool is_enabled() {
    return coord().fast_enabled.load(std::memory_order_acquire);
  }

  void set_window_enabled(bool enabled) {
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.window_enabled != enabled) {
      st.config.window_enabled = enabled;
      st.fast_window_enabled.store(enabled, std::memory_order_release);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  bool is_window_enabled() {
    return coord().fast_window_enabled.load(std::memory_order_acquire);
  }

  void set_dual_cursor_enabled(bool enabled) {
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.dual_cursor_enabled != enabled) {
      st.config.dual_cursor_enabled = enabled;
      sunbeam::dual_cursor::set_enabled(enabled);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  bool is_dual_cursor_enabled() {
    return sunbeam::dual_cursor::is_enabled();
  }

  void set_desk_warp_callback(desk_warp_callback_t cb) {
    sunbeam::dual_cursor::set_desk_warp_callback(std::move(cb));
  }

  void notify_stream_pointer_abs(double global_x, double global_y) {
    sunbeam::dual_cursor::notify_stream_pointer_abs(global_x, global_y);
  }

  std::optional<point_t> notify_stream_pointer_activity() {
    return sunbeam::dual_cursor::notify_stream_pointer_activity();
  }

  void set_style(style_t style) {
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.style != style) {
      st.config.style = style;
      st.fast_style.store(static_cast<int>(style), std::memory_order_release);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  style_t get_style() {
    return static_cast<style_t>(coord().fast_style.load(std::memory_order_acquire));
  }

  void set_window_style(window_style_t style) {
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.window_style != style) {
      st.config.window_style = style;
      st.fast_window_style.store(static_cast<int>(style), std::memory_order_release);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  window_style_t get_window_style() {
    return static_cast<window_style_t>(coord().fast_window_style.load(std::memory_order_acquire));
  }

  void set_window_density(particle_density_t density) {
    set_window_density_percent(density_percent_from_bucket(density));
  }

  particle_density_t get_window_density() {
    return density_bucket_from_percent(get_window_density_percent());
  }

  void set_window_density_percent(int percent) {
    const int clamped = clamp_window_density_percent(percent);
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.window_density_percent != clamped) {
      st.config.window_density_percent = clamped;
      st.fast_window_density_percent.store(clamped, std::memory_order_release);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  int get_window_density_percent() {
    return coord().fast_window_density_percent.load(std::memory_order_acquire);
  }

  void set_window_particle_size_percent(int percent) {
    const int clamped = clamp_window_particle_size_percent(percent);
    auto &st = coord();
    std::lock_guard lg {st.mutex};
    if (st.config.window_particle_size_percent != clamped) {
      st.config.window_particle_size_percent = clamped;
      st.fast_window_particle_size_percent.store(clamped, std::memory_order_release);
      sunbeam::cursor_fx_kwin::reconcile(st.config);
    }
  }

  int get_window_particle_size_percent() {
    return coord().fast_window_particle_size_percent.load(std::memory_order_acquire);
  }
}  // namespace sunbeam::cursor_fx
