/**
 * @file src/sunbeam_cursor_fx.cpp
 * @brief Bundled KWin 6 declarative QML cursor-teleport smoke dissolve & coalescence effect.
 */

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#ifdef __linux__
  #include <cerrno>
  #include <fcntl.h>
  #include <signal.h>
  #include <sys/stat.h>
  #include <unistd.h>
  #ifdef SUNBEAM_HAS_GIO
    #include <gio/gio.h>
  #endif
  #ifdef SUNSHINE_BUILD_KWIN
    #include <wayland-client.h>
    #include <fake-input.h>
  #endif
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "sunbeam_cursor_fx.h"

namespace fs = std::filesystem;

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
    if (r.width <= 0.0 || r.height <= 0.0) {
      return 0.0;
    }
    const double dx = std::max({r.x - p.x, 0.0, p.x - (r.x + r.width)});
    const double dy = std::max({r.y - p.y, 0.0, p.y - (r.y + r.height)});
    return std::hypot(dx, dy);
  }

  double distance_inside_rect_edge(const point_t &p, const rect_t &r) {
    if (r.width <= 0.0 || r.height <= 0.0) {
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

  void dual_cursor_state_t::reset_session(std::string_view output_name) {
    target_output.assign(output_name);
    target_rect = {};
    desktop_rect = {};
    last_desk_pos.reset();
    last_stream_pos.reset();
    stream_anchor_pos.reset();
    last_stream_seen_pos.reset();
    owner = owner_t::unknown;
    last_stream_input_ms = 0;
    suppress_until_ms = 0;
    desk_accum_dist = 0.0;
  }

  std::optional<point_t> dual_cursor_state_t::on_stream_input(std::int64_t now_ms, std::optional<point_t> abs_pos) {
    last_stream_input_ms = now_ms;
    desk_accum_dist = 0.0;

    if (abs_pos.has_value()) {
      last_stream_pos = *abs_pos;
      stream_anchor_pos = *abs_pos;
      last_stream_seen_pos = *abs_pos;
      owner = owner_t::stream;
      return std::nullopt;
    }

    if (enabled && owner == owner_t::desk) {
      point_t target {};
      if (last_stream_pos.has_value()) {
        target = *last_stream_pos;
      } else if (target_rect.width > 0.0 && target_rect.height > 0.0) {
        target = {
          target_rect.x + target_rect.width * 0.5,
          target_rect.y + target_rect.height * 0.5,
        };
      } else {
        owner = owner_t::stream;
        return std::nullopt;
      }
      last_stream_pos = target;
      stream_anchor_pos = target;
      last_stream_seen_pos = target;
      owner = owner_t::stream;
      suppress_until_ms = now_ms + WARP_SUPPRESS_MS;
      return target;
    }

    if (owner == owner_t::unknown || owner == owner_t::desk_on_stream) {
      owner = owner_t::stream;
    }
    return std::nullopt;
  }

  dual_cursor_state_t::snap_event_t dual_cursor_state_t::on_kwin_cursor_moved(
    std::int64_t now_ms,
    std::string_view screen_name,
    point_t pos,
    bool was_edge_crossing_to_stream,
    const rect_t &target_r,
    const rect_t &desktop_r
  ) {
    if (target_r.width > 0.0 && target_r.height > 0.0) {
      target_rect = target_r;
    }
    if (desktop_r.width > 0.0 && desktop_r.height > 0.0) {
      desktop_rect = desktop_r;
    }

    if (now_ms < suppress_until_ms) {
      if (screen_name == target_output) {
        last_stream_seen_pos = pos;
      } else if (!screen_name.empty()) {
        last_desk_pos = pos;
      }
      return {};
    }

    if (target_output.empty()) {
      return {};
    }

    if (screen_name != target_output) {
      if (!screen_name.empty()) {
        last_desk_pos = pos;
        desk_accum_dist = 0.0;
        owner = owner_t::desk;
      }
      return {};
    }

    // Cursor is on target_output (Virtual-Stream).
    if (was_edge_crossing_to_stream) {
      owner = owner_t::desk_on_stream;
      desk_accum_dist = 0.0;
      last_stream_seen_pos = pos;
      return {};
    }

    if (now_ms - last_stream_input_ms <= STREAM_INPUT_HOLD_MS) {
      owner = owner_t::stream;
      last_stream_pos = pos;
      stream_anchor_pos = pos;
      last_stream_seen_pos = pos;
      desk_accum_dist = 0.0;
      return {};
    }

    if (enabled && owner == owner_t::stream && last_desk_pos.has_value()) {
      if (last_stream_seen_pos.has_value()) {
        desk_accum_dist += std::hypot(
          pos.x - last_stream_seen_pos->x,
          pos.y - last_stream_seen_pos->y
        );
      }
      last_stream_seen_pos = pos;
      if (desk_accum_dist >= DESK_SNAP_THRESHOLD_PX) {
        const point_t from = stream_anchor_pos.value_or(pos);
        const point_t to = *last_desk_pos;
        last_stream_pos = from;
        owner = owner_t::desk;
        desk_accum_dist = 0.0;
        suppress_until_ms = now_ms + WARP_SUPPRESS_MS;
        return {true, from, to};
      }
      return {};
    }

    last_stream_seen_pos = pos;
    return {};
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
    const int win_dep_ms = std::clamp(params.window_departure_duration_ms, 200, 2500);
    const int win_arr_delay_ms = std::clamp(params.window_arrival_delay_ms, 0, 500);
    const int win_arr_ms = std::clamp(params.window_arrival_duration_ms, 200, 2500);
    const int win_cooldown_ms = std::clamp(params.window_cooldown_ms, 50, 2000);

    static constexpr const char *tmpl = R"QML(
import QtQuick
import QtQuick.Window as QuickWindow
import org.kde.kwin

QtObject {
    id: root

    readonly property string targetOutput: __TARGET_OUTPUT__
    readonly property string fxStyle: __FX_STYLE__
    readonly property bool cursorEnabled: __CURSOR_ENABLED__
    readonly property bool windowEnabled: __WINDOW_ENABLED__
    readonly property bool dualCursorEnabled: __DUAL_CURSOR_ENABLED__
    readonly property string dbusService: __DBUS_SERVICE__
    readonly property string dbusPath: "/dev/lizardbyte/sunbeam/CursorFx"
    readonly property string dbusInterface: "dev.lizardbyte.sunbeam.CursorFx"
    readonly property int overlaySize: __OVERLAY_SIZE__
    readonly property int departureDurationMs: __DEPARTURE_MS__
    readonly property int arrivalDelayMs: __ARRIVAL_DELAY_MS__
    readonly property int arrivalDurationMs: __ARRIVAL_MS__
    readonly property int cooldownMs: __COOLDOWN_MS__
    readonly property int windowDepartureDurationMs: __WINDOW_DEPARTURE_MS__
    readonly property int windowArrivalDelayMs: __WINDOW_ARRIVAL_DELAY_MS__
    readonly property int windowArrivalDurationMs: __WINDOW_ARRIVAL_MS__
    readonly property int windowCooldownMs: __WINDOW_COOLDOWN_MS__

    // Pure GPU scene-graph sprites using inline SVG data URIs ('%23' encodes '#' for url(#id)).
    // Cursor tip in *CursorGhostSvg sits at exact center (32,32) so placing centered at (cx,cy) locks to hotspot.

    // Sunbeam golden sunlight palette
    readonly property string sunCursorGhostSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><defs><linearGradient id='scg' x1='32' y1='32' x2='48' y2='54' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,248,220)' stop-opacity='0.96'/><stop offset='0.48' stop-color='rgb(248,202,88)' stop-opacity='0.90'/><stop offset='1' stop-color='rgb(186,122,34)' stop-opacity='0.82'/></linearGradient></defs><path d='M32 32 L32 51.5 L36.6 47.0 L39.9 54.0 L43.0 52.5 L39.7 45.6 L46.2 45.2 Z' fill='url(%23scg)' stroke='rgb(32,20,8)' stroke-width='1.8' stroke-linejoin='round'/></svg>"
    readonly property string sunCursorMistSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 96 96'><defs><radialGradient id='scm1' cx='51' cy='54' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,232,148)' stop-opacity='0.72'/><stop offset='0.45' stop-color='rgb(232,174,62)' stop-opacity='0.44'/><stop offset='1' stop-color='rgb(168,108,28)' stop-opacity='0'/></radialGradient><radialGradient id='scm2' cx='55' cy='62' r='18' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(232,174,62)' stop-opacity='0.64'/><stop offset='0.52' stop-color='rgb(168,108,28)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(78,48,14)' stop-opacity='0'/></radialGradient><radialGradient id='scm3' cx='63' cy='70' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(208,144,44)' stop-opacity='0.56'/><stop offset='0.55' stop-color='rgb(122,76,20)' stop-opacity='0.28'/><stop offset='1' stop-color='rgb(48,28,8)' stop-opacity='0'/></radialGradient><radialGradient id='scm4' cx='58' cy='76' r='12' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(246,198,86)' stop-opacity='0.48'/><stop offset='1' stop-color='rgb(78,48,14)' stop-opacity='0'/></radialGradient></defs><circle cx='51' cy='54' r='16' fill='url(%23scm1)'/><circle cx='55' cy='62' r='18' fill='url(%23scm2)'/><circle cx='63' cy='70' r='16' fill='url(%23scm3)'/><circle cx='58' cy='76' r='12' fill='url(%23scm4)'/></svg>"
    readonly property string sunSmokePuffSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='sa' cx='52' cy='54' r='48' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(236,184,72)' stop-opacity='0.72'/><stop offset='0.40' stop-color='rgb(208,144,44)' stop-opacity='0.42'/><stop offset='0.72' stop-color='rgb(252,226,138)' stop-opacity='0.16'/><stop offset='1' stop-color='rgb(252,226,138)' stop-opacity='0'/></radialGradient><radialGradient id='sb' cx='78' cy='62' r='38' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(218,158,52)' stop-opacity='0.60'/><stop offset='0.48' stop-color='rgb(186,120,32)' stop-opacity='0.32'/><stop offset='0.80' stop-color='rgb(246,204,104)' stop-opacity='0.12'/><stop offset='1' stop-color='rgb(246,204,104)' stop-opacity='0'/></radialGradient><radialGradient id='sc' cx='60' cy='78' r='34' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(188,128,36)' stop-opacity='0.52'/><stop offset='0.55' stop-color='rgb(232,178,66)' stop-opacity='0.24'/><stop offset='1' stop-color='rgb(252,226,138)' stop-opacity='0'/></radialGradient></defs><circle cx='52' cy='54' r='48' fill='url(%23sa)'/><circle cx='78' cy='62' r='38' fill='url(%23sb)'/><circle cx='60' cy='78' r='34' fill='url(%23sc)'/></svg>"
    readonly property string sunShadowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='ss' cx='64' cy='64' r='56' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(30,18,6)' stop-opacity='0.68'/><stop offset='0.45' stop-color='rgb(78,48,14)' stop-opacity='0.34'/><stop offset='0.78' stop-color='rgb(78,48,14)' stop-opacity='0.10'/><stop offset='1' stop-color='rgb(78,48,14)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='56' fill='url(%23ss)'/></svg>"
    readonly property string sunTendrilSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><linearGradient id='stm' x1='16' y1='102' x2='112' y2='22' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(252,222,126)' stop-opacity='0'/><stop offset='0.22' stop-color='rgb(252,222,126)' stop-opacity='0.28'/><stop offset='0.65' stop-color='rgb(232,170,58)' stop-opacity='0.18'/><stop offset='1' stop-color='rgb(232,170,58)' stop-opacity='0'/></linearGradient><linearGradient id='std' x1='20' y1='98' x2='106' y2='26' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(74,44,12)' stop-opacity='0'/><stop offset='0.26' stop-color='rgb(74,44,12)' stop-opacity='0.34'/><stop offset='0.68' stop-color='rgb(112,68,18)' stop-opacity='0.16'/><stop offset='1' stop-color='rgb(112,68,18)' stop-opacity='0'/></linearGradient></defs><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23stm)' stroke-width='26' stroke-linecap='round'/><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23stm)' stroke-width='14' stroke-linecap='round'/><path d='M18 100 C 32 74, 56 54, 80 38 C 94 30, 104 26, 108 24' fill='none' stroke='url(%23std)' stroke-width='7' stroke-linecap='round'/></svg>"
    readonly property string sunGlowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='sg' cx='64' cy='64' r='60' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,250,224)' stop-opacity='0.90'/><stop offset='0.28' stop-color='rgb(246,198,86)' stop-opacity='0.56'/><stop offset='0.64' stop-color='rgb(156,96,24)' stop-opacity='0.22'/><stop offset='1' stop-color='rgb(78,48,14)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='60' fill='url(%23sg)'/></svg>"
    readonly property string sunPlumeSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 256 160'><defs><radialGradient id='spl1' cx='92' cy='76' r='82' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(66,38,10)' stop-opacity='0.86'/><stop offset='0.42' stop-color='rgb(186,120,28)' stop-opacity='0.64'/><stop offset='0.78' stop-color='rgb(252,216,112)' stop-opacity='0.24'/><stop offset='1' stop-color='rgb(252,216,112)' stop-opacity='0'/></radialGradient><radialGradient id='spl2' cx='158' cy='70' r='76' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,232,148)' stop-opacity='0.82'/><stop offset='0.36' stop-color='rgb(232,166,52)' stop-opacity='0.56'/><stop offset='0.72' stop-color='rgb(148,90,22)' stop-opacity='0.22'/><stop offset='1' stop-color='rgb(92,54,12)' stop-opacity='0'/></radialGradient><radialGradient id='spl3' cx='126' cy='102' r='62' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(36,20,6)' stop-opacity='0.72'/><stop offset='0.50' stop-color='rgb(128,78,20)' stop-opacity='0.42'/><stop offset='1' stop-color='rgb(246,198,86)' stop-opacity='0'/></radialGradient><radialGradient id='spl4' cx='194' cy='90' r='54' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,244,196)' stop-opacity='0.68'/><stop offset='0.48' stop-color='rgb(236,174,62)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(196,132,36)' stop-opacity='0'/></radialGradient></defs><ellipse cx='92' cy='76' rx='82' ry='64' fill='url(%23spl1)'/><ellipse cx='158' cy='70' rx='76' ry='56' fill='url(%23spl2)'/><ellipse cx='126' cy='102' rx='62' ry='46' fill='url(%23spl3)'/><ellipse cx='194' cy='90' rx='54' ry='40' fill='url(%23spl4)'/></svg>"
    readonly property string sunStreamerSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 256 96'><defs><linearGradient id='sst1' x1='8' y1='56' x2='248' y2='40' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,232,148)' stop-opacity='0'/><stop offset='0.22' stop-color='rgb(242,184,64)' stop-opacity='0.58'/><stop offset='0.62' stop-color='rgb(196,128,32)' stop-opacity='0.38'/><stop offset='1' stop-color='rgb(255,244,196)' stop-opacity='0'/></linearGradient><linearGradient id='sst2' x1='16' y1='52' x2='240' y2='44' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,250,224)' stop-opacity='0'/><stop offset='0.28' stop-color='rgb(255,246,204)' stop-opacity='0.88'/><stop offset='0.68' stop-color='rgb(246,198,86)' stop-opacity='0.44'/><stop offset='1' stop-color='rgb(246,198,86)' stop-opacity='0'/></linearGradient><linearGradient id='sst3' x1='12' y1='64' x2='244' y2='48' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(56,32,8)' stop-opacity='0'/><stop offset='0.26' stop-color='rgb(56,32,8)' stop-opacity='0.56'/><stop offset='0.68' stop-color='rgb(112,68,18)' stop-opacity='0.28'/><stop offset='1' stop-color='rgb(112,68,18)' stop-opacity='0'/></linearGradient></defs><path d='M8 58 C 68 22, 140 76, 248 38' fill='none' stroke='url(%23sst1)' stroke-width='34' stroke-linecap='round'/><path d='M12 64 C 74 34, 148 78, 244 48' fill='none' stroke='url(%23sst3)' stroke-width='16' stroke-linecap='round'/><path d='M16 54 C 72 24, 142 70, 240 40' fill='none' stroke='url(%23sst2)' stroke-width='6' stroke-linecap='round'/></svg>"
    readonly property string sunMoteColor: "#fff0b8"

    // Moonbeam darker shadow-purple palette
    readonly property string moonCursorGhostSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><defs><linearGradient id='mcg' x1='32' y1='32' x2='48' y2='54' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(214,206,236)' stop-opacity='0.94'/><stop offset='0.48' stop-color='rgb(122,102,174)' stop-opacity='0.88'/><stop offset='1' stop-color='rgb(58,42,96)' stop-opacity='0.84'/></linearGradient></defs><path d='M32 32 L32 51.5 L36.6 47.0 L39.9 54.0 L43.0 52.5 L39.7 45.6 L46.2 45.2 Z' fill='url(%23mcg)' stroke='rgb(10,7,18)' stroke-width='1.8' stroke-linejoin='round'/></svg>"
    readonly property string moonCursorMistSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 96 96'><defs><radialGradient id='mcm1' cx='51' cy='54' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(142,122,192)' stop-opacity='0.64'/><stop offset='0.45' stop-color='rgb(74,54,116)' stop-opacity='0.44'/><stop offset='1' stop-color='rgb(32,20,56)' stop-opacity='0'/></radialGradient><radialGradient id='mcm2' cx='55' cy='62' r='18' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(74,54,116)' stop-opacity='0.70'/><stop offset='0.52' stop-color='rgb(38,26,64)' stop-opacity='0.42'/><stop offset='1' stop-color='rgb(14,10,24)' stop-opacity='0'/></radialGradient><radialGradient id='mcm3' cx='63' cy='70' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(50,36,82)' stop-opacity='0.64'/><stop offset='0.55' stop-color='rgb(24,16,42)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(8,6,16)' stop-opacity='0'/></radialGradient><radialGradient id='mcm4' cx='58' cy='76' r='12' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(64,46,104)' stop-opacity='0.54'/><stop offset='1' stop-color='rgb(16,10,28)' stop-opacity='0'/></radialGradient></defs><circle cx='51' cy='54' r='16' fill='url(%23mcm1)'/><circle cx='55' cy='62' r='18' fill='url(%23mcm2)'/><circle cx='63' cy='70' r='16' fill='url(%23mcm3)'/><circle cx='58' cy='76' r='12' fill='url(%23mcm4)'/></svg>"
    readonly property string moonSmokePuffSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='ma' cx='52' cy='54' r='48' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(44,32,74)' stop-opacity='0.82'/><stop offset='0.40' stop-color='rgb(74,56,118)' stop-opacity='0.48'/><stop offset='0.72' stop-color='rgb(112,92,164)' stop-opacity='0.18'/><stop offset='1' stop-color='rgb(112,92,164)' stop-opacity='0'/></radialGradient><radialGradient id='mb' cx='78' cy='62' r='38' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(36,24,62)' stop-opacity='0.72'/><stop offset='0.48' stop-color='rgb(78,60,122)' stop-opacity='0.38'/><stop offset='0.80' stop-color='rgb(116,96,168)' stop-opacity='0.12'/><stop offset='1' stop-color='rgb(116,96,168)' stop-opacity='0'/></radialGradient><radialGradient id='mc' cx='60' cy='78' r='34' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(30,20,52)' stop-opacity='0.64'/><stop offset='0.55' stop-color='rgb(68,50,108)' stop-opacity='0.30'/><stop offset='1' stop-color='rgb(112,92,164)' stop-opacity='0'/></radialGradient></defs><circle cx='52' cy='54' r='48' fill='url(%23ma)'/><circle cx='78' cy='62' r='38' fill='url(%23mb)'/><circle cx='60' cy='78' r='34' fill='url(%23mc)'/></svg>"
    readonly property string moonShadowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='ms' cx='64' cy='64' r='56' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(6,4,12)' stop-opacity='0.90'/><stop offset='0.45' stop-color='rgb(22,14,38)' stop-opacity='0.56'/><stop offset='0.78' stop-color='rgb(22,14,38)' stop-opacity='0.16'/><stop offset='1' stop-color='rgb(22,14,38)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='56' fill='url(%23ms)'/></svg>"
    readonly property string moonTendrilSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><linearGradient id='mtm' x1='16' y1='102' x2='112' y2='22' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(112,92,164)' stop-opacity='0'/><stop offset='0.22' stop-color='rgb(112,92,164)' stop-opacity='0.24'/><stop offset='0.65' stop-color='rgb(84,64,132)' stop-opacity='0.14'/><stop offset='1' stop-color='rgb(84,64,132)' stop-opacity='0'/></linearGradient><linearGradient id='mtd' x1='20' y1='98' x2='106' y2='26' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(10,7,20)' stop-opacity='0'/><stop offset='0.26' stop-color='rgb(10,7,20)' stop-opacity='0.52'/><stop offset='0.68' stop-color='rgb(20,14,36)' stop-opacity='0.24'/><stop offset='1' stop-color='rgb(20,14,36)' stop-opacity='0'/></linearGradient></defs><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23mtm)' stroke-width='26' stroke-linecap='round'/><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23mtm)' stroke-width='14' stroke-linecap='round'/><path d='M18 100 C 32 74, 56 54, 80 38 C 94 30, 104 26, 108 24' fill='none' stroke='url(%23mtd)' stroke-width='7' stroke-linecap='round'/></svg>"
    readonly property string moonGlowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='mg' cx='64' cy='64' r='60' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(206,196,238)' stop-opacity='0.78'/><stop offset='0.28' stop-color='rgb(116,96,168)' stop-opacity='0.44'/><stop offset='0.64' stop-color='rgb(16,10,28)' stop-opacity='0.28'/><stop offset='1' stop-color='rgb(6,4,12)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='60' fill='url(%23mg)'/></svg>"
    readonly property string moonPlumeSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 256 160'><defs><radialGradient id='mpl1' cx='92' cy='76' r='82' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(10,7,20)' stop-opacity='0.92'/><stop offset='0.42' stop-color='rgb(56,38,96)' stop-opacity='0.72'/><stop offset='0.78' stop-color='rgb(138,116,196)' stop-opacity='0.26'/><stop offset='1' stop-color='rgb(138,116,196)' stop-opacity='0'/></radialGradient><radialGradient id='mpl2' cx='158' cy='70' r='76' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(186,170,232)' stop-opacity='0.74'/><stop offset='0.36' stop-color='rgb(92,70,148)' stop-opacity='0.58'/><stop offset='0.72' stop-color='rgb(30,20,54)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(12,8,22)' stop-opacity='0'/></radialGradient><radialGradient id='mpl3' cx='126' cy='102' r='62' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(6,4,14)' stop-opacity='0.88'/><stop offset='0.50' stop-color='rgb(38,26,68)' stop-opacity='0.52'/><stop offset='1' stop-color='rgb(112,92,164)' stop-opacity='0'/></radialGradient><radialGradient id='mpl4' cx='194' cy='90' r='54' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(214,204,242)' stop-opacity='0.64'/><stop offset='0.48' stop-color='rgb(116,96,168)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(68,50,108)' stop-opacity='0'/></radialGradient></defs><ellipse cx='92' cy='76' rx='82' ry='64' fill='url(%23mpl1)'/><ellipse cx='158' cy='70' rx='76' ry='56' fill='url(%23mpl2)'/><ellipse cx='126' cy='102' rx='62' ry='46' fill='url(%23mpl3)'/><ellipse cx='194' cy='90' rx='54' ry='40' fill='url(%23mpl4)'/></svg>"
    readonly property string moonStreamerSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 256 96'><defs><linearGradient id='mst1' x1='8' y1='56' x2='248' y2='40' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(156,134,214)' stop-opacity='0'/><stop offset='0.22' stop-color='rgb(98,74,158)' stop-opacity='0.62'/><stop offset='0.62' stop-color='rgb(48,34,84)' stop-opacity='0.46'/><stop offset='1' stop-color='rgb(192,178,236)' stop-opacity='0'/></linearGradient><linearGradient id='mst2' x1='16' y1='52' x2='240' y2='44' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(228,220,250)' stop-opacity='0'/><stop offset='0.28' stop-color='rgb(212,202,244)' stop-opacity='0.86'/><stop offset='0.68' stop-color='rgb(122,102,174)' stop-opacity='0.44'/><stop offset='1' stop-color='rgb(122,102,174)' stop-opacity='0'/></linearGradient><linearGradient id='mst3' x1='12' y1='64' x2='244' y2='48' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(8,6,18)' stop-opacity='0'/><stop offset='0.26' stop-color='rgb(8,6,18)' stop-opacity='0.72'/><stop offset='0.68' stop-color='rgb(24,16,44)' stop-opacity='0.38'/><stop offset='1' stop-color='rgb(24,16,44)' stop-opacity='0'/></linearGradient></defs><path d='M8 58 C 68 22, 140 76, 248 38' fill='none' stroke='url(%23mst1)' stroke-width='34' stroke-linecap='round'/><path d='M12 64 C 74 34, 148 78, 244 48' fill='none' stroke='url(%23mst3)' stroke-width='16' stroke-linecap='round'/><path d='M16 54 C 72 24, 142 70, 240 40' fill='none' stroke='url(%23mst2)' stroke-width='6' stroke-linecap='round'/></svg>"
    readonly property string moonMoteColor: "#c8bce8"

    property point lastPos: Qt.point(0, 0)
    property string lastScreenName: ""
    property real lastMoveMs: 0
    property real lastTriggerMs: -10000
    property real lastDualReportMs: 0
    property bool initialized: false
    property var trackedWindows: ({})
    property var pendingWindowArrival: null

    function useSunPalette(isStreamSide) {
        return root.fxStyle === "sun_to_moon" ? !isStreamSide : isStreamSide;
    }

    function classifyWindowDirection(prevScreen, currScreen) {
        if (!prevScreen || !currScreen || !root.targetOutput) {
            return "none";
        }
        if (prevScreen === currScreen) {
            return "none";
        }
        if (currScreen === root.targetOutput) {
            return "to_stream";
        }
        if (prevScreen === root.targetOutput) {
            return "from_stream";
        }
        return "none";
    }

    function isExcludedWindow(w) {
        return !w || !!w.deleted || !!w.desktopWindow || !!w.dock || !!w.popupWindow ||
            !!w.tooltip || !!w.notification || !!w.criticalNotification ||
            !!w.onScreenDisplay || !!w.appletPopup || !!w.menu ||
            !!w.dropdownMenu || !!w.popupMenu || !!w.comboBox ||
            !!w.dndIcon || !!w.inputMethod || !!w.specialWindow;
    }

    function copyRect(fg) {
        if (!fg) {
            return null;
        }
        var x = Number(fg.x);
        var y = Number(fg.y);
        var w = Number(fg.width);
        var h = Number(fg.height);
        if (isNaN(x) || isNaN(y) || isNaN(w) || isNaN(h) || w < 32 || h < 32) {
            return null;
        }
        return { x: x, y: y, width: w, height: h };
    }

    function screenNameForRect(r, fallbackName) {
        if (r && r.width > 0 && r.height > 0) {
            try {
                var s = Workspace.screenAt(Qt.point(r.x + r.width * 0.5, r.y + r.height * 0.5));
                if (s && s.name) {
                    return String(s.name);
                }
            } catch (e) {}
        }
        return fallbackName || "";
    }

    function enumerateWindows() {
        try {
            if (Workspace.stackingOrder !== undefined && Workspace.stackingOrder !== null && typeof Workspace.stackingOrder.length === "number") {
                return Workspace.stackingOrder;
            }
        } catch (e) {}
        try {
            if (Workspace.windows !== undefined && Workspace.windows !== null && typeof Workspace.windows.length === "number") {
                return Workspace.windows;
            }
        } catch (e) {}
        try {
            if (typeof Workspace.windowList === "function") {
                return Workspace.windowList();
            }
        } catch (e) {}
        return [];
    }

    function untrackWindow(id) {
        var entry = root.trackedWindows[id];
        if (!entry) {
            return;
        }
        var w = entry.win;
        if (w) {
            try { if (w.frameGeometryChanged && entry.onGeom) w.frameGeometryChanged.disconnect(entry.onGeom); } catch (e) {}
            try { if (w.outputChanged && entry.onOut) w.outputChanged.disconnect(entry.onOut); } catch (e) {}
            try { if (w.minimizedChanged && entry.onMinChanged) w.minimizedChanged.disconnect(entry.onMinChanged); } catch (e) {}
            try { if (w.interactiveMoveResizeStarted && entry.onMoveStart) w.interactiveMoveResizeStarted.disconnect(entry.onMoveStart); } catch (e) {}
            try { if (w.interactiveMoveResizeFinished && entry.onMoveEnd) w.interactiveMoveResizeFinished.disconnect(entry.onMoveEnd); } catch (e) {}
            try { if (w.closed && entry.onClosed) w.closed.disconnect(entry.onClosed); } catch (e) {}
        }
        delete root.trackedWindows[id];
    }

    function untrackAllWindows() {
        var keys = Object.keys(root.trackedWindows);
        for (var i = 0; i < keys.length; ++i) {
            root.untrackWindow(keys[i]);
        }
    }

    function trackWindow(w) {
        if (!root.windowEnabled || !w || w.deleted) {
            return;
        }
        if (root.isExcludedWindow(w) || !(w.normalWindow || w.dialog)) {
            return;
        }
        var id = String(w.internalId);
        if (!id || root.trackedWindows[id]) {
            return;
        }
        var currOut = (w.output && w.output.name) ? String(w.output.name) : "";
        var entry = {
            win: w,
            lastOutput: currOut,
            rectByOutput: {},
            lastInteractiveMs: -10000,
            lastTriggerMs: -10000,
            onGeom: null,
            onOut: null,
            onMinChanged: null,
            onMoveStart: null,
            onMoveEnd: null,
            onClosed: null
        };
        if (!w.minimized && currOut) {
            var initRect = root.copyRect(w.frameGeometry);
            if (initRect) {
                var initOut = root.screenNameForRect(initRect, currOut);
                if (initOut) {
                    entry.rectByOutput[initOut] = initRect;
                }
            }
        }

        entry.onGeom = function(oldGeom) {
            if (!w || w.deleted) {
                return;
            }
            if (w.move || w.resize) {
                entry.lastInteractiveMs = Date.now();
                return;
            }
            if (oldGeom) {
                var prevR = root.copyRect(oldGeom);
                if (prevR) {
                    var oldGeomOut = root.screenNameForRect(prevR, "");
                    if (oldGeomOut) {
                        entry.rectByOutput[oldGeomOut] = prevR;
                    }
                }
            }
            if (w.minimized) {
                return;
            }
            var r = root.copyRect(w.frameGeometry);
            if (!r) {
                return;
            }
            var fallback = (w.output && w.output.name) ? String(w.output.name) : entry.lastOutput;
            var geomOut = root.screenNameForRect(r, fallback);
            if (geomOut) {
                entry.rectByOutput[geomOut] = r;
            }
        };

        entry.onMinChanged = function() {
            if (!w || w.deleted || w.minimized) {
                return;
            }
            var r = root.copyRect(w.frameGeometry);
            if (!r) {
                return;
            }
            var fallback = (w.output && w.output.name) ? String(w.output.name) : entry.lastOutput;
            var out = root.screenNameForRect(r, fallback);
            if (out) {
                entry.rectByOutput[out] = r;
            }
        };

        entry.onMoveStart = function() {
            entry.lastInteractiveMs = Date.now();
        };

        entry.onMoveEnd = function() {
            entry.lastInteractiveMs = Date.now();
        };

        entry.onClosed = function() {
            root.untrackWindow(id);
        };

        entry.onOut = function(oldOutput) {
            if (!w || w.deleted) {
                return;
            }
            var prevOut = (oldOutput && oldOutput.name) ? String(oldOutput.name) : entry.lastOutput;
            var currOutNow = (w.output && w.output.name) ? String(w.output.name) : "";
            entry.lastOutput = currOutNow;

            var dir = root.classifyWindowDirection(prevOut, currOutNow);
            if (dir === "none") {
                return;
            }
            var nowMs = Date.now();
            if (root.isExcludedWindow(w) || !(w.normalWindow || w.dialog)) {
                return;
            }
            if (w.minimized || w.move || w.resize) {
                return;
            }
            if ((nowMs - entry.lastInteractiveMs) < 350) {
                return;
            }
            if ((nowMs - entry.lastTriggerMs) < root.windowCooldownMs) {
                return;
            }
            var prevRect = entry.rectByOutput[prevOut];
            var currRect = root.copyRect(w.frameGeometry);
            if (!prevRect || !currRect) {
                return;
            }

            entry.lastTriggerMs = nowMs;
            entry.rectByOutput[currOutNow] = currRect;
            var depUseSun = root.useSunPalette(dir === "from_stream");
            var arrUseSun = root.useSunPalette(dir === "to_stream");
            console.info(
                "Sunbeam window FX: teleport",
                prevOut,
                "->",
                currOutNow,
                "(" + dir + ")",
                Math.round(prevRect.x) + "," + Math.round(prevRect.y),
                Math.round(prevRect.width) + "x" + Math.round(prevRect.height),
                "=>",
                Math.round(currRect.x) + "," + Math.round(currRect.y),
                Math.round(currRect.width) + "x" + Math.round(currRect.height)
            );
            var departAngle = Math.atan2(
                (currRect.y + currRect.height * 0.5) - (prevRect.y + prevRect.height * 0.5),
                (currRect.x + currRect.width * 0.5) - (prevRect.x + prevRect.width * 0.5)
            );
            windowDepartureWindow.trigger(prevRect, departAngle, depUseSun);
            root.pendingWindowArrival = {
                win: w,
                targetOut: currOutNow,
                fallbackRect: currRect,
                prevCenterX: prevRect.x + prevRect.width * 0.5,
                prevCenterY: prevRect.y + prevRect.height * 0.5,
                useSun: arrUseSun
            };
            windowArrivalDelayTimer.restart();
        };

        try { if (w.frameGeometryChanged) w.frameGeometryChanged.connect(entry.onGeom); } catch (e) {}
        try { if (w.outputChanged) w.outputChanged.connect(entry.onOut); } catch (e) {}
        try { if (w.minimizedChanged) w.minimizedChanged.connect(entry.onMinChanged); } catch (e) {}
        try { if (w.interactiveMoveResizeStarted) w.interactiveMoveResizeStarted.connect(entry.onMoveStart); } catch (e) {}
        try { if (w.interactiveMoveResizeFinished) w.interactiveMoveResizeFinished.connect(entry.onMoveEnd); } catch (e) {}
        try { if (w.closed) w.closed.connect(entry.onClosed); } catch (e) {}
        root.trackedWindows[id] = entry;
    }

    function distancePointToRect(px, py, rect) {
        if (!rect || rect.width <= 0 || rect.height <= 0) {
            return 0;
        }
        var dx = Math.max(rect.x - px, 0, px - (rect.x + rect.width));
        var dy = Math.max(rect.y - py, 0, py - (rect.y + rect.height));
        return Math.sqrt(dx * dx + dy * dy);
    }

    function distanceInsideRectEdge(px, py, rect) {
        if (!rect || rect.width <= 0 || rect.height <= 0) {
            return 0;
        }
        var dl = px - rect.x;
        var dr = (rect.x + rect.width) - px;
        var dt = py - rect.y;
        var db = (rect.y + rect.height) - py;
        if (dl < 0 || dr < 0 || dt < 0 || db < 0) {
            return 0;
        }
        return Math.min(dl, dr, dt, db);
    }

    function classifyCursorDirection(prevScreen, currScreen) {
        if (!prevScreen || !currScreen || !root.targetOutput) {
            return "none";
        }
        if (prevScreen === currScreen) {
            return "none";
        }
        if (currScreen === root.targetOutput) {
            return "to_stream";
        }
        if (prevScreen === root.targetOutput) {
            return "from_stream";
        }
        return "none";
    }

    function computeDesktopBounds() {
        var minX = 0, minY = 0, maxX = 0, maxY = 0;
        var found = false;
        var targetR = null;
        try {
            var screens = Workspace.screens;
            for (var i = 0; i < screens.length; ++i) {
                var sc = screens[i];
                if (!sc || !sc.geometry) continue;
                var g = sc.geometry;
                if (!found) {
                    minX = g.x; minY = g.y; maxX = g.x + g.width; maxY = g.y + g.height;
                    found = true;
                } else {
                    if (g.x < minX) minX = g.x;
                    if (g.y < minY) minY = g.y;
                    if (g.x + g.width > maxX) maxX = g.x + g.width;
                    if (g.y + g.height > maxY) maxY = g.y + g.height;
                }
                if (sc.name === root.targetOutput) {
                    targetR = g;
                }
            }
        } catch (e) {}
        return {
            desktop: found ? { x: minX, y: minY, width: maxX - minX, height: maxY - minY } : { x: 0, y: 0, width: 0, height: 0 },
            target: targetR ? { x: targetR.x, y: targetR.y, width: targetR.width, height: targetR.height } : { x: 0, y: 0, width: 0, height: 0 }
        };
    }

    function playCursorPoof(fromX, fromY, toX, toY, dir) {
        if (!root.cursorEnabled) {
            return;
        }
        var now = Date.now();
        if ((now - root.lastTriggerMs) < root.cooldownMs) {
            return;
        }
        root.lastTriggerMs = now;
        var depUseSun = root.useSunPalette(dir === "from_stream");
        var arrUseSun = root.useSunPalette(dir === "to_stream");
        var approachAngle = Math.atan2(fromY - toY, fromX - toX);
        departureWindow.trigger(fromX, fromY, depUseSun);
        arrivalWindow.trigger(toX, toY, approachAngle, arrUseSun);
    }

    function isEdgeCrossing(dir, prevPos, currPos, targetRect, dtMoveMs) {
        var dx = currPos.x - prevPos.x;
        var dy = currPos.y - prevPos.y;
        var stepDist = Math.sqrt(dx * dx + dy * dy);
        var outerDist = dir === "to_stream"
            ? root.distancePointToRect(prevPos.x, prevPos.y, targetRect)
            : root.distancePointToRect(currPos.x, currPos.y, targetRect);
        var innerDist = dir === "to_stream"
            ? root.distanceInsideRectEdge(currPos.x, currPos.y, targetRect)
            : root.distanceInsideRectEdge(prevPos.x, prevPos.y, targetRect);
        var activeMotion = dtMoveMs > 0 && dtMoveMs <= 90;
        return activeMotion && outerDist <= 56 && innerDist <= 64 && stepDist <= 110;
    }

    function shouldTriggerTeleport(prevScreen, currScreen, prevPos, currPos, targetRect, dtMoveMs, dtTriggerMs) {
        var dir = root.classifyCursorDirection(prevScreen, currScreen);
        if (dir === "none" || dtTriggerMs < root.cooldownMs) {
            return "none";
        }
        return root.isEdgeCrossing(dir, prevPos, currPos, targetRect, dtMoveMs) ? "none" : dir;
    }

    function easeOutCubic(t) {
        var u = 1 - Math.max(0, Math.min(1, t));
        return 1 - u * u * u;
    }

    function easeInOutCubic(t) {
        var x = Math.max(0, Math.min(1, t));
        return x < 0.5 ? 4 * x * x * x : 1 - Math.pow(-2 * x + 2, 3) / 2;
    }

    function easeInCubic(t) {
        var x = Math.max(0, Math.min(1, t));
        return x * x * x;
    }

    function smoothFade(t, peakAt) {
        var x = Math.max(0, Math.min(1, t));
        if (x < peakAt) {
            return peakAt > 0 ? root.easeOutCubic(x / peakAt) : 1;
        }
        var rem = 1 - peakAt;
        if (rem <= 0) {
            return 0;
        }
        var u = (x - peakAt) / rem;
        return Math.pow(1 - u, 1.75);
    }

    property QuickWindow.Window departureOverlay: QuickWindow.Window {
        id: departureWindow
        flags: Qt.ToolTip | Qt.BypassWindowManagerHint | Qt.FramelessWindowHint | Qt.WindowTransparentForInput
        color: "transparent"
        width: root.overlaySize
        height: root.overlaySize
        visible: false

        property real progress: 0
        property real driftDir: 1.0
        property real seedA: 0
        property real seedB: 0
        property bool loggedFrame: false
        property bool useSun: root.fxStyle === "sun_to_moon"
        readonly property real cx: width * 0.5
        readonly property real cy: height * 0.5
        // Smoke erupts from the cursor body just down-right of the exact arrow hotspot.
        readonly property real bodyX: cx + 7
        readonly property real bodyY: cy + 10

        // Hand-crafted non-uniform smoke puffs: asymmetric angles, distances, sizes, lifts, lags, lifetimes.
        readonly property var puffDefs: [
            { a: -1.78, d: 66, r0: 22, r1: 70, lift: 42, lag: 0.02, end: 1.00, tw:  0.34, op: 0.72, ox:  2, oy: -4 },
            { a: -1.24, d: 48, r0: 28, r1: 86, lift: 32, lag: 0.00, end: 0.94, tw: -0.22, op: 0.84, ox: -3, oy:  2 },
            { a: -2.42, d: 34, r0: 20, r1: 58, lift: 28, lag: 0.07, end: 0.86, tw:  0.40, op: 0.68, ox:  0, oy: -2 },
            { a: -0.38, d: 58, r0: 24, r1: 74, lift: 20, lag: 0.04, end: 0.92, tw: -0.36, op: 0.76, ox:  5, oy:  1 },
            { a:  0.24, d: 28, r0: 32, r1: 66, lift: 14, lag: 0.01, end: 0.76, tw:  0.25, op: 0.78, ox:  6, oy:  5 },
            { a:  0.96, d: 42, r0: 19, r1: 54, lift: 16, lag: 0.11, end: 0.88, tw: -0.44, op: 0.66, ox:  3, oy:  8 },
            { a:  1.72, d: 22, r0: 26, r1: 62, lift: 18, lag: 0.05, end: 0.72, tw:  0.18, op: 0.74, ox: -1, oy:  6 },
            { a:  2.48, d: 52, r0: 18, r1: 48, lift: 24, lag: 0.13, end: 0.90, tw: -0.28, op: 0.58, ox: -4, oy:  4 },
            { a: -2.86, d: 74, r0: 20, r1: 60, lift: 36, lag: 0.09, end: 0.98, tw:  0.30, op: 0.56, ox: -2, oy: -5 },
            { a: -0.88, d: 14, r0: 36, r1: 82, lift: 22, lag: 0.03, end: 0.80, tw: -0.15, op: 0.82, ox:  2, oy:  3 },
            { a:  0.62, d: 68, r0: 18, r1: 46, lift: 19, lag: 0.15, end: 0.96, tw:  0.48, op: 0.50, ox:  4, oy:  7 }
        ]

        // 3 irregular, staggered curling mist ribbons (not a symmetric pinwheel).
        readonly property var tendrilDefs: [
            { a: -1.62, d0: 10, d1: 58, s0: 32, s1: 96, lift: 30, lag: 0.04, end: 0.96, rotOff:  28, curl:  0.58, op: 0.82 },
            { a: -0.28, d0: 14, d1: 46, s0: 28, s1: 76, lift: 16, lag: 0.10, end: 0.88, rotOff:  86, curl: -0.52, op: 0.68 },
            { a:  2.08, d0: 12, d1: 38, s0: 24, s1: 64, lift: 18, lag: 0.16, end: 0.82, rotOff: 196, curl:  0.44, op: 0.58 }
        ]

        // 6 scattered pale ghostly motes with non-uniform offsets and drift speeds.
        readonly property var moteDefs: [
            { ox: -14, oy: -6,  dx: -26, dy: -56, lag: 0.03, end: 0.92, d: 3.2, sway:  7 },
            { ox:   8, oy:  4,  dx:  22, dy: -42, lag: 0.08, end: 0.84, d: 2.4, sway: -5 },
            { ox:  16, oy: 12,  dx:  38, dy: -28, lag: 0.12, end: 0.96, d: 2.8, sway:  6 },
            { ox:  -4, oy: 18,  dx: -14, dy: -48, lag: 0.06, end: 0.78, d: 2.2, sway: -8 },
            { ox:   2, oy: -2,  dx:  10, dy: -66, lag: 0.14, end: 1.00, d: 3.0, sway:  5 },
            { ox: -22, oy: 10,  dx: -34, dy: -32, lag: 0.17, end: 0.90, d: 2.5, sway:  4 }
        ]

        function placeAt(px, py) {
            departureWindow.x = Math.round(px - departureWindow.width / 2);
            departureWindow.y = Math.round(py - departureWindow.height / 2);
        }

        function stopAnimation() {
            departureSeq.stop();
            departureWindow.visible = false;
        }

        function trigger(px, py, useSunPaletteFlag) {
            departureSeq.stop();
            departureWindow.progress = 0;
            if (typeof useSunPaletteFlag === "boolean") {
                departureWindow.useSun = useSunPaletteFlag;
            }
            departureWindow.driftDir = (Math.random() < 0.5 ? -1 : 1) * (0.55 + Math.random() * 0.75);
            departureWindow.seedA = (Math.random() - 0.5) * 0.34;
            departureWindow.seedB = (Math.random() - 0.5) * 0.28;
            departureWindow.loggedFrame = false;
            departureWindow.placeAt(px, py);
            departureWindow.visible = true;
            departureWindow.placeAt(px, py);
            departureSeq.restart();
        }

        onSceneGraphError: (error, message) => {
            console.warn("Sunbeam cursor FX: departure sceneGraphError:", message);
        }

        onFrameSwapped: {
            if (departureWindow.visible && !departureWindow.loggedFrame) {
                departureWindow.loggedFrame = true;
                console.info("Sunbeam cursor FX: departure frameSwapped at", departureWindow.x, departureWindow.y);
            }
        }

        SequentialAnimation {
            id: departureSeq
            NumberAnimation {
                target: departureWindow
                property: "progress"
                from: 0.0
                to: 1.0
                duration: root.departureDurationMs
                easing.type: Easing.Linear
            }
            ScriptAction {
                script: {
                    departureWindow.visible = false;
                }
            }
        }

        // 1. Abyssal obsidian shadow core emerging from cursor body (0.02 -> 0.85)
        Image {
            readonly property real t: Math.max(0, Math.min(1, (departureWindow.progress - 0.02) / 0.83))
            readonly property real e: root.easeOutCubic(t)
            readonly property real sz: 44 + 62 * e
            source: departureWindow.useSun ? root.sunShadowCoreSvg : root.moonShadowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: departureWindow.progress >= 0.02 && t < 1
            width: sz
            height: sz
            x: departureWindow.bodyX + departureWindow.driftDir * 10 * e - width / 2
            y: departureWindow.bodyY - 12 * e - height / 2
            opacity: root.smoothFade(t, 0.14) * 0.80
        }

        // 2. Cursor-shaped shadow mist blooming straight off the pointer silhouette (0.03 -> 0.44)
        Image {
            readonly property real t: Math.max(0, Math.min(1, (departureWindow.progress - 0.03) / 0.41))
            readonly property real e: root.easeOutCubic(t)
            readonly property real sc: 0.92 + 0.80 * e
            source: departureWindow.useSun ? root.sunCursorMistSvg : root.moonCursorMistSvg
            sourceSize: Qt.size(96, 96)
            smooth: true
            visible: departureWindow.progress >= 0.03 && departureWindow.progress <= 0.44
            width: 96
            height: 96
            scale: sc
            x: departureWindow.cx + departureWindow.driftDir * 8 * e - width / 2
            y: departureWindow.cy - 10 * e - height / 2
            rotation: -12 * departureWindow.driftDir * e
            opacity: root.smoothFade(t, 0.18) * 0.92
        }

        // 3. Subtle cold pinpoint glimmer at the dissolving tip (0.02 -> 0.24)
        Image {
            readonly property real p: Math.max(0, Math.min(1, (departureWindow.progress - 0.02) / 0.22))
            readonly property real sz: 18 + 20 * root.easeOutCubic(p)
            source: departureWindow.useSun ? root.sunGlowCoreSvg : root.moonGlowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: departureWindow.progress >= 0.02 && departureWindow.progress < 0.24
            width: sz
            height: sz
            x: departureWindow.cx + 3 - width / 2
            y: departureWindow.cy + 4 - height / 2
            opacity: Math.sin(p * Math.PI) * 0.62
        }

        // 4. 11 asymmetric billowing shadow-smoke puffs rising irregularly off the cursor body
        Repeater {
            model: departureWindow.puffDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (departureWindow.progress - modelData.lag) / span))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real ang: modelData.a + departureWindow.seedA + modelData.tw * e
                readonly property real dist: modelData.d * e
                readonly property real sz: modelData.r0 + (modelData.r1 - modelData.r0) * e
                source: departureWindow.useSun ? root.sunSmokePuffSvg : root.moonSmokePuffSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: departureWindow.progress > modelData.lag && departureWindow.progress < modelData.end
                width: sz
                height: sz
                x: departureWindow.bodyX + modelData.ox + Math.cos(ang) * dist + departureWindow.driftDir * 14 * e - width / 2
                y: departureWindow.bodyY + modelData.oy + Math.sin(ang) * dist - modelData.lift * e - height / 2
                rotation: (modelData.a + departureWindow.seedB + modelData.tw * e * 1.4) * 57.2958
                opacity: root.smoothFade(lt, 0.16) * modelData.op
            }
        }

        // 5. 3 irregular, staggered curling mist ribbons
        Repeater {
            model: departureWindow.tendrilDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (departureWindow.progress - modelData.lag) / span))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real ang: modelData.a + departureWindow.seedA * 0.8 + modelData.curl * e
                readonly property real dist: modelData.d0 + (modelData.d1 - modelData.d0) * e
                readonly property real sz: modelData.s0 + (modelData.s1 - modelData.s0) * e
                source: departureWindow.useSun ? root.sunTendrilSvg : root.moonTendrilSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: departureWindow.progress > modelData.lag && departureWindow.progress < modelData.end
                width: sz
                height: sz
                x: departureWindow.bodyX + Math.cos(ang) * dist + departureWindow.driftDir * 12 * e - width / 2
                y: departureWindow.bodyY + Math.sin(ang) * dist - modelData.lift * e - height / 2
                rotation: modelData.rotOff + modelData.curl * e * 52 + departureWindow.seedB * 40
                opacity: root.smoothFade(lt, 0.22) * modelData.op
            }
        }

        // 6. 6 scattered pale ghostly motes drifting upward with gentle sway
        Repeater {
            model: departureWindow.moteDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real mt: Math.max(0, Math.min(1, (departureWindow.progress - modelData.lag) / span))
                readonly property real me: root.easeOutCubic(mt)
                visible: departureWindow.progress > modelData.lag && departureWindow.progress < modelData.end
                width: modelData.d
                height: modelData.d
                radius: modelData.d / 2
                color: departureWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: departureWindow.bodyX + modelData.ox + modelData.dx * me + departureWindow.driftDir * 10 * me + Math.sin(mt * Math.PI * 2) * modelData.sway - width / 2
                y: departureWindow.bodyY + modelData.oy + modelData.dy * me - height / 2
                opacity: root.smoothFade(mt, 0.22) * 0.78
            }
        }

        // 7. Phantom mouse cursor rendered above early smoke so it clearly starts in mouse shape (0.00 -> 0.28)
        Image {
            readonly property real p: Math.max(0, Math.min(1, departureWindow.progress / 0.28))
            readonly property real e: root.easeOutCubic(p)
            source: departureWindow.useSun ? root.sunCursorGhostSvg : root.moonCursorGhostSvg
            sourceSize: Qt.size(64, 64)
            smooth: true
            visible: departureWindow.progress < 0.28
            width: 64
            height: 64
            scale: 1.0 + 0.18 * e
            x: departureWindow.cx - width / 2
            y: departureWindow.cy - 6 * e - height / 2
            rotation: -8 * departureWindow.driftDir * e
            opacity: (1 - Math.pow(p, 1.35)) * 0.96
        }
    }

    property QuickWindow.Window arrivalOverlay: QuickWindow.Window {
        id: arrivalWindow
        flags: Qt.ToolTip | Qt.BypassWindowManagerHint | Qt.FramelessWindowHint | Qt.WindowTransparentForInput
        color: "transparent"
        width: root.overlaySize
        height: root.overlaySize
        visible: false

        property real progress: 0
        property real approachAngle: Math.PI
        property real seedA: 0
        property real seedB: 0
        property bool loggedFrame: false
        property bool useSun: root.fxStyle === "moon_to_sun"
        readonly property real cx: width * 0.5
        readonly property real cy: height * 0.5

        // 9 irregular inward-sweeping puffs biased toward approachAngle, converging along cursor body.
        readonly property var puffDefs: [
            { aOff: -0.22, r0: 92, s0: 66, s1: 24, lag: 0.00, end: 0.58, curl:  0.42, tx:  5, ty:  8, op: 0.76 },
            { aOff:  0.34, r0: 78, s0: 58, s1: 22, lag: 0.02, end: 0.54, curl: -0.36, tx:  8, ty: 12, op: 0.80 },
            { aOff: -0.92, r0: 66, s0: 52, s1: 20, lag: 0.06, end: 0.62, curl:  0.55, tx:  3, ty:  5, op: 0.72 },
            { aOff:  1.12, r0: 84, s0: 48, s1: 18, lag: 0.04, end: 0.60, curl: -0.48, tx: 12, ty: 16, op: 0.66 },
            { aOff: -1.68, r0: 54, s0: 46, s1: 20, lag: 0.10, end: 0.64, curl:  0.34, tx:  6, ty:  7, op: 0.68 },
            { aOff:  2.26, r0: 62, s0: 44, s1: 18, lag: 0.12, end: 0.63, curl: -0.52, tx: 14, ty: 18, op: 0.58 },
            { aOff:  0.05, r0: 58, s0: 72, s1: 28, lag: 0.05, end: 0.56, curl:  0.18, tx:  7, ty: 10, op: 0.78 },
            { aOff: -2.84, r0: 44, s0: 42, s1: 16, lag: 0.14, end: 0.62, curl:  0.60, tx: 11, ty: 15, op: 0.52 },
            { aOff:  0.68, r0: 48, s0: 50, s1: 22, lag: 0.08, end: 0.59, curl: -0.28, tx:  4, ty:  6, op: 0.74 }
        ]

        // 3 uneven inward-curling mist ribbons from the incoming side.
        readonly property var tendrilDefs: [
            { aOff: -0.35, r0: 72, r1: 10, s0: 86, s1: 28, lag: 0.00, end: 0.58, curl:  0.68, rotOff:  24, op: 0.80 },
            { aOff:  0.88, r0: 58, r1:  8, s0: 70, s1: 24, lag: 0.06, end: 0.62, curl: -0.62, rotOff: 150, op: 0.66 },
            { aOff: -1.85, r0: 48, r1:  9, s0: 58, s1: 22, lag: 0.11, end: 0.60, curl:  0.54, rotOff: 278, op: 0.54 }
        ]

        // 5 scattered pale ghostly motes drawn unevenly into the coalescing cursor.
        readonly property var moteDefs: [
            { aOff: -0.18, r0: 82, lag: 0.04, end: 0.60, tx:  4, ty:  5, curl:  0.45, d: 3.0 },
            { aOff:  0.52, r0: 64, lag: 0.08, end: 0.62, tx:  9, ty: 13, curl: -0.38, d: 2.5 },
            { aOff: -1.24, r0: 56, lag: 0.10, end: 0.64, tx:  6, ty:  8, curl:  0.52, d: 2.8 },
            { aOff:  1.78, r0: 48, lag: 0.12, end: 0.63, tx: 13, ty: 16, curl: -0.44, d: 2.2 },
            { aOff:  0.14, r0: 70, lag: 0.06, end: 0.58, tx:  7, ty: 10, curl:  0.30, d: 2.6 }
        ]

        function placeAt(px, py) {
            arrivalWindow.x = Math.round(px - arrivalWindow.width / 2);
            arrivalWindow.y = Math.round(py - arrivalWindow.height / 2);
        }

        function stopAnimation() {
            arrivalSeq.stop();
            arrivalWindow.visible = false;
        }

        function trigger(px, py, incomingAngle, useSunPaletteFlag) {
            arrivalSeq.stop();
            arrivalWindow.progress = 0;
            if (typeof useSunPaletteFlag === "boolean") {
                arrivalWindow.useSun = useSunPaletteFlag;
            }
            arrivalWindow.approachAngle = (typeof incomingAngle === "number" && !isNaN(incomingAngle)) ? incomingAngle : Math.PI;
            arrivalWindow.seedA = (Math.random() - 0.5) * 0.28;
            arrivalWindow.seedB = (Math.random() - 0.5) * 0.24;
            arrivalWindow.loggedFrame = false;
            arrivalWindow.placeAt(px, py);
            arrivalWindow.visible = true;
            arrivalWindow.placeAt(px, py);
            arrivalSeq.restart();
        }

        onSceneGraphError: (error, message) => {
            console.warn("Sunbeam cursor FX: arrival sceneGraphError:", message);
        }

        onFrameSwapped: {
            if (arrivalWindow.visible && !arrivalWindow.loggedFrame) {
                arrivalWindow.loggedFrame = true;
                console.info("Sunbeam cursor FX: arrival frameSwapped at", arrivalWindow.x, arrivalWindow.y);
            }
        }

        SequentialAnimation {
            id: arrivalSeq
            PauseAnimation {
                duration: root.arrivalDelayMs
            }
            NumberAnimation {
                target: arrivalWindow
                property: "progress"
                from: 0.0
                to: 1.0
                duration: root.arrivalDurationMs
                easing.type: Easing.Linear
            }
            ScriptAction {
                script: {
                    arrivalWindow.visible = false;
                }
            }
        }

        // 1. Dark shadow pool gathering unevenly along the cursor body (0.04 -> 0.78)
        Image {
            readonly property real gt: Math.max(0, Math.min(1, (arrivalWindow.progress - 0.04) / 0.74))
            readonly property real e: root.easeInOutCubic(gt)
            readonly property real sz: 68 * (1 - e * 0.36) + 18
            source: arrivalWindow.useSun ? root.sunShadowCoreSvg : root.moonShadowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: arrivalWindow.progress >= 0.04 && arrivalWindow.progress <= 0.78
            width: sz
            height: sz
            x: arrivalWindow.cx + 7 + Math.cos(arrivalWindow.approachAngle) * 14 * (1 - e) - width / 2
            y: arrivalWindow.cy + 10 + Math.sin(arrivalWindow.approachAngle) * 14 * (1 - e) - height / 2
            opacity: Math.sin(gt * Math.PI) * 0.72
        }

        // 2. 9 directional asymmetric shadow-smoke puffs sweeping inward from approachAngle
        Repeater {
            model: arrivalWindow.puffDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (arrivalWindow.progress - modelData.lag) / span))
                readonly property real pull: root.easeInOutCubic(lt)
                readonly property real ang: arrivalWindow.approachAngle + modelData.aOff + arrivalWindow.seedA + (1 - pull) * modelData.curl
                readonly property real r: modelData.r0 * (1 - pull)
                readonly property real sz: modelData.s0 + (modelData.s1 - modelData.s0) * pull
                readonly property real alphaIn: Math.min(1, lt * 3.0)
                readonly property real alphaOut: lt > 0.74 ? (1 - lt) / 0.26 : 1
                source: arrivalWindow.useSun ? root.sunSmokePuffSvg : root.moonSmokePuffSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: arrivalWindow.progress > modelData.lag && arrivalWindow.progress < modelData.end
                width: sz
                height: sz
                x: arrivalWindow.cx + modelData.tx + Math.cos(ang) * r - width / 2
                y: arrivalWindow.cy + modelData.ty + Math.sin(ang) * r - height / 2
                rotation: (ang + pull * 0.9 + arrivalWindow.seedB) * 57.2958
                opacity: alphaIn * alphaOut * modelData.op
            }
        }

        // 3. 3 uneven inward-curling mist ribbons sweeping in toward the cursor silhouette
        Repeater {
            model: arrivalWindow.tendrilDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (arrivalWindow.progress - modelData.lag) / span))
                readonly property real tIn: root.easeInOutCubic(lt)
                readonly property real ang: arrivalWindow.approachAngle + modelData.aOff + arrivalWindow.seedA * 0.7 + (1 - tIn) * modelData.curl
                readonly property real dist: modelData.r0 + (modelData.r1 - modelData.r0) * tIn
                readonly property real sz: modelData.s0 + (modelData.s1 - modelData.s0) * tIn
                source: arrivalWindow.useSun ? root.sunTendrilSvg : root.moonTendrilSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: arrivalWindow.progress > modelData.lag && arrivalWindow.progress < modelData.end
                width: sz
                height: sz
                x: arrivalWindow.cx + 7 + Math.cos(ang) * dist - width / 2
                y: arrivalWindow.cy + 10 + Math.sin(ang) * dist - height / 2
                rotation: modelData.rotOff + (ang - arrivalWindow.approachAngle) * 57.2958
                opacity: Math.sin(lt * Math.PI) * modelData.op
            }
        }

        // 4. Cursor-shaped mist silhouette condensing from a loose cloud into pointer shape (0.28 -> 0.78)
        Image {
            readonly property real t: Math.max(0, Math.min(1, (arrivalWindow.progress - 0.28) / 0.50))
            readonly property real e: root.easeInOutCubic(t)
            readonly property real sc: 1.85 - 0.89 * e
            source: arrivalWindow.useSun ? root.sunCursorMistSvg : root.moonCursorMistSvg
            sourceSize: Qt.size(96, 96)
            smooth: true
            visible: arrivalWindow.progress >= 0.28 && arrivalWindow.progress <= 0.78
            width: 96
            height: 96
            scale: sc
            x: arrivalWindow.cx + Math.cos(arrivalWindow.approachAngle) * 16 * (1 - e) - width / 2
            y: arrivalWindow.cy + Math.sin(arrivalWindow.approachAngle) * 10 * (1 - e) - height / 2
            rotation: -14 * (1 - e)
            opacity: Math.sin(t * Math.PI) * 0.96
        }

        // 5. Scattered pale ghostly motes pulled unevenly into the coalescing cursor (0.04 -> 0.64)
        Repeater {
            model: arrivalWindow.moteDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real mot: Math.max(0, Math.min(1, (arrivalWindow.progress - modelData.lag) / span))
                readonly property real mPull: root.easeInCubic(mot)
                readonly property real ma: arrivalWindow.approachAngle + modelData.aOff + arrivalWindow.seedB + (1 - mPull) * modelData.curl
                readonly property real mr: modelData.r0 * (1 - mPull)
                visible: arrivalWindow.progress > modelData.lag && arrivalWindow.progress < modelData.end
                width: modelData.d
                height: modelData.d
                radius: modelData.d / 2
                color: arrivalWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: arrivalWindow.cx + modelData.tx + Math.cos(ma) * mr - width / 2
                y: arrivalWindow.cy + modelData.ty + Math.sin(ma) * mr - height / 2
                opacity: Math.sin(mot * Math.PI) * 0.78
            }
        }

        // 6. Restrained cold pinpoint glimmer at the coalescing tip (0.56 -> 0.86)
        Image {
            readonly property real pt: Math.max(0, Math.min(1, (arrivalWindow.progress - 0.56) / 0.30))
            readonly property real sz: 12 + 30 * root.easeOutCubic(pt)
            source: arrivalWindow.useSun ? root.sunGlowCoreSvg : root.moonGlowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: arrivalWindow.progress >= 0.56 && arrivalWindow.progress <= 0.86
            width: sz
            height: sz
            x: arrivalWindow.cx + 2 - width / 2
            y: arrivalWindow.cy + 3 - height / 2
            opacity: Math.sin(pt * Math.PI) * 0.68
        }

        // 7. Spectral mouse cursor materializing directly over exact hotspot (0.48 -> 1.00)
        Image {
            readonly property real ct: Math.max(0, Math.min(1, (arrivalWindow.progress - 0.48) / 0.52))
            readonly property real settle: root.easeOutCubic(Math.min(1, ct / 0.45))
            readonly property real fadeIn: root.easeOutCubic(Math.min(1, ct / 0.42))
            readonly property real fadeOut: ct > 0.48 ? Math.pow(1 - (ct - 0.48) / 0.52, 1.45) : 1
            source: arrivalWindow.useSun ? root.sunCursorGhostSvg : root.moonCursorGhostSvg
            sourceSize: Qt.size(64, 64)
            smooth: true
            visible: arrivalWindow.progress >= 0.48 && ct < 1
            width: 64
            height: 64
            scale: 1.18 - 0.18 * settle
            x: arrivalWindow.cx - width / 2
            y: arrivalWindow.cy - height / 2
            rotation: 9 * (1 - settle)
            opacity: fadeIn * fadeOut * 0.96
        }
    }

    property Timer windowArrivalDelayTimer: Timer {
        id: windowArrivalDelayTimer
        interval: root.windowArrivalDelayMs
        repeat: false
        onTriggered: {
            var p = root.pendingWindowArrival;
            root.pendingWindowArrival = null;
            if (!p) {
                return;
            }
            var arrRect = p.fallbackRect;
            if (p.win && !p.win.deleted && !p.win.minimized) {
                var settled = root.copyRect(p.win.frameGeometry);
                if (settled) {
                    var settledOut = root.screenNameForRect(settled, "");
                    if (!p.targetOut || settledOut === p.targetOut) {
                        arrRect = settled;
                    }
                }
            }
            if (!arrRect) {
                return;
            }
            var arrCx = arrRect.x + arrRect.width * 0.5;
            var arrCy = arrRect.y + arrRect.height * 0.5;
            var approachAngle = Math.atan2(p.prevCenterY - arrCy, p.prevCenterX - arrCx);
            windowArrivalWindow.trigger(arrRect, approachAngle, p.useSun);
        }
    }

    property QuickWindow.Window windowDepartureOverlay: QuickWindow.Window {
        id: windowDepartureWindow
        flags: Qt.ToolTip | Qt.BypassWindowManagerHint | Qt.FramelessWindowHint | Qt.WindowTransparentForInput
        color: "transparent"
        width: 600
        height: 400
        visible: false

        readonly property int pad: 140
        property real progress: 0
        property real winX: pad
        property real winY: pad
        property real winW: 200
        property real winH: 100
        property real spanScale: 1.0
        property real departAngle: 0
        property bool sweepRight: true
        property real seedA: 0
        property real seedB: 0
        property bool useSun: true
        property bool loggedFrame: false
        readonly property real wipe: root.easeInOutCubic(Math.min(1, progress / 0.44))
        readonly property real riftX: sweepRight ? (winX + winW * wipe) : (winX + winW * (1 - wipe))

        // Layer 2: 6 massive contiguous billows forming a rolling smoke veil across the full window.
        readonly property var veilDefs: [
            { u: 0.14, v: 0.28, s0: 480, s1: 860, travel: 220, lift: 44, jit: 0.00, end: 0.80, tilt: -6,  op: 0.72 },
            { u: 0.18, v: 0.74, s0: 500, s1: 900, travel: 240, lift: 32, jit: 0.02, end: 0.82, tilt:  5,  op: 0.70 },
            { u: 0.48, v: 0.34, s0: 520, s1: 920, travel: 280, lift: 48, jit: 0.01, end: 0.84, tilt:  4,  op: 0.74 },
            { u: 0.52, v: 0.72, s0: 460, s1: 840, travel: 260, lift: 36, jit: 0.03, end: 0.82, tilt: -5,  op: 0.70 },
            { u: 0.82, v: 0.30, s0: 470, s1: 850, travel: 340, lift: 52, jit: 0.02, end: 0.84, tilt: -4,  op: 0.72 },
            { u: 0.84, v: 0.74, s0: 450, s1: 820, travel: 360, lift: 34, jit: 0.04, end: 0.84, tilt:  7,  op: 0.68 }
        ]

        // Layer 3: 22 staggered directional billowing plumes ignited as the dissolve rift hits each column.
        readonly property var plumeDefs: [
            { u: 0.04, v: 0.08, s0: 250, s1: 500, travel: 240, cross: -48, lift: 64, jit: 0.01, dur: 0.64, tilt: -14, op: 0.78 },
            { u: 0.08, v: 0.40, s0: 280, s1: 540, travel: 280, cross: -22, lift: 42, jit: 0.03, dur: 0.66, tilt:  10, op: 0.82 },
            { u: 0.06, v: 0.72, s0: 260, s1: 510, travel: 260, cross:  34, lift: 32, jit: 0.02, dur: 0.64, tilt:  -8, op: 0.78 },
            { u: 0.14, v: 0.94, s0: 240, s1: 480, travel: 250, cross:  44, lift: 28, jit: 0.05, dur: 0.62, tilt:  12, op: 0.74 },
            { u: 0.24, v: 0.16, s0: 270, s1: 520, travel: 320, cross: -54, lift: 58, jit: 0.00, dur: 0.66, tilt: -10, op: 0.80 },
            { u: 0.28, v: 0.52, s0: 290, s1: 540, travel: 360, cross:  14, lift: 40, jit: 0.04, dur: 0.68, tilt:   6, op: 0.82 },
            { u: 0.26, v: 0.84, s0: 260, s1: 500, travel: 300, cross:  42, lift: 30, jit: 0.02, dur: 0.65, tilt: -12, op: 0.76 },
            { u: 0.38, v: 0.05, s0: 250, s1: 490, travel: 340, cross: -60, lift: 68, jit: 0.03, dur: 0.66, tilt:  16, op: 0.76 },
            { u: 0.42, v: 0.36, s0: 290, s1: 530, travel: 390, cross: -18, lift: 44, jit: 0.01, dur: 0.68, tilt:  -6, op: 0.84 },
            { u: 0.44, v: 0.68, s0: 280, s1: 520, travel: 380, cross:  26, lift: 34, jit: 0.05, dur: 0.66, tilt:   9, op: 0.80 },
            { u: 0.48, v: 0.96, s0: 245, s1: 480, travel: 330, cross:  52, lift: 24, jit: 0.04, dur: 0.62, tilt: -14, op: 0.74 },
            { u: 0.58, v: 0.14, s0: 270, s1: 520, travel: 410, cross: -46, lift: 62, jit: 0.02, dur: 0.66, tilt:  12, op: 0.80 },
            { u: 0.62, v: 0.48, s0: 300, s1: 540, travel: 440, cross:   8, lift: 42, jit: 0.00, dur: 0.70, tilt:  -9, op: 0.84 },
            { u: 0.60, v: 0.82, s0: 265, s1: 500, travel: 390, cross:  38, lift: 32, jit: 0.03, dur: 0.64, tilt:  11, op: 0.78 },
            { u: 0.72, v: 0.06, s0: 250, s1: 490, travel: 420, cross: -56, lift: 66, jit: 0.05, dur: 0.66, tilt: -16, op: 0.76 },
            { u: 0.76, v: 0.34, s0: 285, s1: 530, travel: 460, cross: -24, lift: 46, jit: 0.02, dur: 0.68, tilt:   8, op: 0.82 },
            { u: 0.74, v: 0.66, s0: 275, s1: 515, travel: 450, cross:  28, lift: 36, jit: 0.04, dur: 0.65, tilt: -10, op: 0.80 },
            { u: 0.78, v: 0.94, s0: 240, s1: 470, travel: 400, cross:  48, lift: 26, jit: 0.01, dur: 0.62, tilt:  14, op: 0.74 },
            { u: 0.88, v: 0.16, s0: 265, s1: 510, travel: 470, cross: -42, lift: 58, jit: 0.03, dur: 0.66, tilt:  10, op: 0.78 },
            { u: 0.92, v: 0.46, s0: 295, s1: 540, travel: 480, cross: -10, lift: 40, jit: 0.00, dur: 0.68, tilt:  -8, op: 0.82 },
            { u: 0.90, v: 0.76, s0: 260, s1: 500, travel: 460, cross:  36, lift: 30, jit: 0.04, dur: 0.64, tilt:  12, op: 0.76 },
            { u: 0.96, v: 0.92, s0: 240, s1: 470, travel: 430, cross:  44, lift: 24, jit: 0.02, dur: 0.62, tilt: -12, op: 0.74 }
        ]

        // Layer 4: 10 long wind-sheared smoke & light streamers whipping toward the destination monitor.
        readonly property var streamerDefs: [
            { u: 0.16, v: 0.10, w0: 360, w1: 720, h0: 110, h1: 180, travel: 300, cross: -36, jit: 0.02, dur: 0.68, tilt: -10, op: 0.80 },
            { u: 0.30, v: 0.28, w0: 400, w1: 780, h0: 120, h1: 196, travel: 380, cross: -18, jit: 0.05, dur: 0.70, tilt:   6, op: 0.84 },
            { u: 0.20, v: 0.56, w0: 350, w1: 690, h0: 108, h1: 174, travel: 340, cross:  16, jit: 0.01, dur: 0.66, tilt:  -8, op: 0.76 },
            { u: 0.36, v: 0.84, w0: 370, w1: 730, h0: 112, h1: 182, travel: 360, cross:  32, jit: 0.06, dur: 0.68, tilt:  11, op: 0.78 },
            { u: 0.50, v: 0.18, w0: 420, w1: 780, h0: 126, h1: 204, travel: 460, cross: -28, jit: 0.00, dur: 0.72, tilt:  -6, op: 0.86 },
            { u: 0.56, v: 0.48, w0: 410, w1: 760, h0: 122, h1: 198, travel: 500, cross:   6, jit: 0.04, dur: 0.70, tilt:   8, op: 0.84 },
            { u: 0.62, v: 0.78, w0: 360, w1: 710, h0: 110, h1: 178, travel: 440, cross:  26, jit: 0.03, dur: 0.68, tilt: -12, op: 0.78 },
            { u: 0.76, v: 0.22, w0: 390, w1: 750, h0: 118, h1: 192, travel: 520, cross: -22, jit: 0.05, dur: 0.70, tilt:   9, op: 0.82 },
            { u: 0.82, v: 0.58, w0: 400, w1: 770, h0: 120, h1: 196, travel: 540, cross:  14, jit: 0.02, dur: 0.70, tilt:  -7, op: 0.84 },
            { u: 0.88, v: 0.88, w0: 340, w1: 680, h0: 104, h1: 168, travel: 480, cross:  28, jit: 0.06, dur: 0.66, tilt:  12, op: 0.74 }
        ]

        // Layer 5: 24 fast embers & directional streak sparks erupting from the dissolve front.
        readonly property var sparkDefs: [
            { u: 0.08, v: 0.08, len: 24, th: 3.0, travel: 340, cross: -48, jit: 0.02, dur: 0.58, streak: true },
            { u: 0.14, v: 0.24, len: 5,  th: 5.0, travel: 280, cross: -26, jit: 0.05, dur: 0.62, streak: false },
            { u: 0.12, v: 0.44, len: 30, th: 3.2, travel: 420, cross: -10, jit: 0.01, dur: 0.60, streak: true },
            { u: 0.18, v: 0.62, len: 4,  th: 4.0, travel: 310, cross:  18, jit: 0.06, dur: 0.64, streak: false },
            { u: 0.16, v: 0.82, len: 22, th: 2.8, travel: 360, cross:  42, jit: 0.03, dur: 0.58, streak: true },
            { u: 0.26, v: 0.14, len: 28, th: 3.4, travel: 400, cross: -38, jit: 0.04, dur: 0.60, streak: true },
            { u: 0.32, v: 0.36, len: 6,  th: 6.0, travel: 320, cross: -14, jit: 0.00, dur: 0.64, streak: false },
            { u: 0.34, v: 0.54, len: 32, th: 3.5, travel: 480, cross:  12, jit: 0.02, dur: 0.62, streak: true },
            { u: 0.30, v: 0.74, len: 5,  th: 5.0, travel: 300, cross:  30, jit: 0.07, dur: 0.60, streak: false },
            { u: 0.38, v: 0.90, len: 20, th: 2.6, travel: 380, cross:  48, jit: 0.03, dur: 0.58, streak: true },
            { u: 0.46, v: 0.08, len: 26, th: 3.0, travel: 440, cross: -44, jit: 0.05, dur: 0.60, streak: true },
            { u: 0.50, v: 0.30, len: 6,  th: 6.0, travel: 360, cross: -18, jit: 0.01, dur: 0.62, streak: false },
            { u: 0.52, v: 0.50, len: 32, th: 4.0, travel: 520, cross:   4, jit: 0.04, dur: 0.64, streak: true },
            { u: 0.48, v: 0.70, len: 5,  th: 5.0, travel: 340, cross:  24, jit: 0.06, dur: 0.60, streak: false },
            { u: 0.56, v: 0.88, len: 24, th: 3.0, travel: 420, cross:  40, jit: 0.02, dur: 0.58, streak: true },
            { u: 0.64, v: 0.16, len: 30, th: 3.2, travel: 480, cross: -34, jit: 0.03, dur: 0.62, streak: true },
            { u: 0.68, v: 0.40, len: 4,  th: 4.0, travel: 350, cross:  -8, jit: 0.00, dur: 0.60, streak: false },
            { u: 0.66, v: 0.64, len: 28, th: 3.4, travel: 460, cross:  20, jit: 0.05, dur: 0.62, streak: true },
            { u: 0.72, v: 0.84, len: 5,  th: 5.0, travel: 330, cross:  36, jit: 0.04, dur: 0.58, streak: false },
            { u: 0.80, v: 0.12, len: 22, th: 2.8, travel: 500, cross: -36, jit: 0.02, dur: 0.60, streak: true },
            { u: 0.84, v: 0.34, len: 6,  th: 6.0, travel: 380, cross: -12, jit: 0.06, dur: 0.62, streak: false },
            { u: 0.86, v: 0.56, len: 30, th: 3.6, travel: 540, cross:  14, jit: 0.01, dur: 0.64, streak: true },
            { u: 0.88, v: 0.78, len: 18, th: 2.6, travel: 440, cross:  32, jit: 0.05, dur: 0.58, streak: true },
            { u: 0.94, v: 0.48, len: 26, th: 3.0, travel: 520, cross:  -4, jit: 0.03, dur: 0.60, streak: true }
        ]

        readonly property var riftGlowYs: [0.18, 0.50, 0.82]

        function stopAnimation() {
            windowDepartureSeq.stop();
            windowDepartureWindow.visible = false;
        }

        function trigger(rect, outAngle, depUseSun) {
            if (!rect) {
                return;
            }
            windowDepartureSeq.stop();
            var clampedW = Math.max(32, Math.min(3200 - pad * 2, rect.width));
            var clampedH = Math.max(32, Math.min(2000 - pad * 2, rect.height));
            var ang = (typeof outAngle === "number" && !isNaN(outAngle)) ? outAngle : 0;
            windowDepartureWindow.winX = pad;
            windowDepartureWindow.winY = pad;
            windowDepartureWindow.winW = clampedW;
            windowDepartureWindow.winH = clampedH;
            windowDepartureWindow.spanScale = Math.max(0.48, Math.min(1.38, Math.sqrt(clampedW * clampedH) / 1400));
            windowDepartureWindow.departAngle = ang;
            windowDepartureWindow.sweepRight = Math.cos(ang) >= 0;
            windowDepartureWindow.useSun = !!depUseSun;
            windowDepartureWindow.seedA = (Math.random() - 0.5) * 0.16;
            windowDepartureWindow.seedB = (Math.random() - 0.5) * 14.0;
            windowDepartureWindow.progress = 0;
            windowDepartureWindow.loggedFrame = false;
            var targetX = Math.round(rect.x - pad);
            var targetY = Math.round(rect.y - pad);
            windowDepartureWindow.width = Math.round(clampedW + pad * 2);
            windowDepartureWindow.height = Math.round(clampedH + pad * 2);
            windowDepartureWindow.x = targetX;
            windowDepartureWindow.y = targetY;
            windowDepartureWindow.visible = true;
            windowDepartureWindow.x = targetX;
            windowDepartureWindow.y = targetY;
            windowDepartureSeq.restart();
        }

        onSceneGraphError: (error, message) => {
            console.warn("Sunbeam window FX: departure sceneGraphError:", message);
        }

        onFrameSwapped: {
            if (windowDepartureWindow.visible && !windowDepartureWindow.loggedFrame) {
                windowDepartureWindow.loggedFrame = true;
                console.info("Sunbeam window FX: departure frameSwapped at", windowDepartureWindow.x, windowDepartureWindow.y);
            }
        }

        SequentialAnimation {
            id: windowDepartureSeq
            NumberAnimation {
                target: windowDepartureWindow
                property: "progress"
                from: 0.0
                to: 1.0
                duration: root.windowDepartureDurationMs
                easing.type: Easing.Linear
            }
            ScriptAction {
                script: {
                    windowDepartureWindow.visible = false;
                }
            }
        }

        // Layer 1a: Clipped spectral window ghost wiping away along the travel direction (0.00 -> 0.48)
        Item {
            clip: true
            visible: windowDepartureWindow.progress < 0.48
            x: windowDepartureWindow.sweepRight ? windowDepartureWindow.riftX : windowDepartureWindow.winX
            y: windowDepartureWindow.winY - 12
            width: Math.max(0, windowDepartureWindow.sweepRight
                ? (windowDepartureWindow.winX + windowDepartureWindow.winW - windowDepartureWindow.riftX)
                : (windowDepartureWindow.riftX - windowDepartureWindow.winX))
            height: windowDepartureWindow.winH + 24

            Rectangle {
                readonly property real p: Math.max(0, Math.min(1, windowDepartureWindow.progress / 0.48))
                readonly property real e: root.easeInOutCubic(p)
                readonly property real driftX: Math.cos(windowDepartureWindow.departAngle) * 28 * e
                readonly property real driftY: Math.sin(windowDepartureWindow.departAngle) * 16 * e - 8 * e
                x: (windowDepartureWindow.winX - parent.x) + driftX
                y: 12 + driftY
                width: windowDepartureWindow.winW
                height: windowDepartureWindow.winH
                radius: 10
                border.color: windowDepartureWindow.useSun ? "#fff0b8" : "#d0c2f0"
                border.width: 3
                opacity: (1 - Math.pow(p, 1.45)) * 0.92
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0.0; color: windowDepartureWindow.useSun ? "#48f2b846" : "#564a3282" }
                    GradientStop { position: 0.5; color: windowDepartureWindow.useSun ? "#30e8aa38" : "#442c1c54" }
                    GradientStop { position: 1.0; color: windowDepartureWindow.useSun ? "#54ffe89e" : "#5e7454b8" }
                }

                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 3
                    height: Math.min(34, Math.max(14, parent.height * 0.12))
                    radius: 8
                    color: windowDepartureWindow.useSun ? "#58fff0b8" : "#50c8bce8"
                }
            }
        }

        // Layer 1b: Tall luminous dissolve rift curtain riding directly on the wipe boundary (0.00 -> 0.48)
        Rectangle {
            readonly property real p: Math.max(0, Math.min(1, windowDepartureWindow.progress / 0.48))
            readonly property real rw: 180 * windowDepartureWindow.spanScale
            visible: windowDepartureWindow.progress < 0.48
            x: windowDepartureWindow.riftX - rw * 0.5
            y: windowDepartureWindow.winY - 26
            width: rw
            height: windowDepartureWindow.winH + 52
            opacity: Math.sin(p * Math.PI) * 0.88
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0;  color: "transparent" }
                GradientStop { position: 0.28; color: windowDepartureWindow.useSun ? "#66e8aa38" : "#705c3e9e" }
                GradientStop { position: 0.50; color: windowDepartureWindow.useSun ? "#e8fff6d2" : "#e0dcd0ff" }
                GradientStop { position: 0.72; color: windowDepartureWindow.useSun ? "#66e8aa38" : "#705c3e9e" }
                GradientStop { position: 1.0;  color: "transparent" }
            }
        }

        // Layer 1c: 3 overlapping glow hotspots riding along the dissolve rift edge
        Repeater {
            model: windowDepartureWindow.riftGlowYs
            delegate: Image {
                required property real modelData
                readonly property real p: Math.max(0, Math.min(1, windowDepartureWindow.progress / 0.48))
                readonly property real sz: 340 * windowDepartureWindow.spanScale * (0.85 + 0.35 * Math.sin(p * Math.PI))
                source: windowDepartureWindow.useSun ? root.sunGlowCoreSvg : root.moonGlowCoreSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowDepartureWindow.progress < 0.48
                width: sz
                height: sz
                x: windowDepartureWindow.riftX - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData - height * 0.5
                opacity: Math.sin(p * Math.PI) * 0.76
            }
        }

        // Layer 2: 6 massive contiguous smoke veil billows sweeping across the entire window (0.00 -> 0.84)
        Repeater {
            model: windowDepartureWindow.veilDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowDepartureWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.20 + modelData.jit
                readonly property real span: Math.max(0.20, modelData.end - lag)
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - lag) / span))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real dist: modelData.travel * e * windowDepartureWindow.spanScale
                readonly property real w: (modelData.s0 + (modelData.s1 - modelData.s0) * e) * windowDepartureWindow.spanScale
                source: windowDepartureWindow.useSun ? root.sunPlumeSvg : root.moonPlumeSvg
                sourceSize: Qt.size(256, 160)
                smooth: true
                visible: windowDepartureWindow.progress > lag && lt < 1
                width: w
                height: w * 0.64
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + Math.cos(windowDepartureWindow.departAngle) * dist - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + Math.sin(windowDepartureWindow.departAngle) * dist - modelData.lift * e - height * 0.5
                rotation: modelData.tilt + windowDepartureWindow.seedB * 0.5 + (windowDepartureWindow.sweepRight ? 1 : -1) * 10 * e
                opacity: root.smoothFade(lt, 0.20) * modelData.op
            }
        }

        // Layer 3: 22 staggered directional billowing plumes ignited by the dissolve wavefront
        Repeater {
            model: windowDepartureWindow.plumeDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowDepartureWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.24 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - lag) / modelData.dur))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real fwd: modelData.travel * e * windowDepartureWindow.spanScale
                readonly property real lat: modelData.cross * e * windowDepartureWindow.spanScale
                readonly property real c: Math.cos(windowDepartureWindow.departAngle)
                readonly property real s: Math.sin(windowDepartureWindow.departAngle)
                readonly property real w: (modelData.s0 + (modelData.s1 - modelData.s0) * e) * windowDepartureWindow.spanScale
                source: windowDepartureWindow.useSun ? root.sunPlumeSvg : root.moonPlumeSvg
                sourceSize: Qt.size(256, 160)
                smooth: true
                visible: windowDepartureWindow.progress > lag && lt < 1
                width: w
                height: w * 0.625
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + c * fwd - s * lat - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + s * fwd + c * lat - modelData.lift * e - height * 0.5
                rotation: (windowDepartureWindow.departAngle * 57.2958) + modelData.tilt + windowDepartureWindow.seedB + 12 * e * (modelData.cross >= 0 ? 1 : -1)
                opacity: root.smoothFade(lt, 0.16) * modelData.op
            }
        }

        // Layer 4: 10 long wind-sheared smoke & light streamers whipping toward the destination monitor
        Repeater {
            model: windowDepartureWindow.streamerDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowDepartureWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.22 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - lag) / modelData.dur))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real fwd: modelData.travel * e * windowDepartureWindow.spanScale
                readonly property real lat: modelData.cross * e * windowDepartureWindow.spanScale
                readonly property real c: Math.cos(windowDepartureWindow.departAngle)
                readonly property real s: Math.sin(windowDepartureWindow.departAngle)
                source: windowDepartureWindow.useSun ? root.sunStreamerSvg : root.moonStreamerSvg
                sourceSize: Qt.size(256, 96)
                smooth: true
                visible: windowDepartureWindow.progress > lag && lt < 1
                width: (modelData.w0 + (modelData.w1 - modelData.w0) * e) * windowDepartureWindow.spanScale
                height: (modelData.h0 + (modelData.h1 - modelData.h0) * e) * windowDepartureWindow.spanScale
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + c * fwd - s * lat - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + s * fwd + c * lat - height * 0.5
                rotation: (windowDepartureWindow.departAngle * 57.2958) + modelData.tilt + windowDepartureWindow.seedA * 25
                opacity: root.smoothFade(lt, 0.18) * modelData.op
            }
        }

        // Layer 5: 24 fast embers & directional streak sparks shooting off the dissolve front
        Repeater {
            model: windowDepartureWindow.sparkDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real wavePos: windowDepartureWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.24 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - lag) / modelData.dur))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real fwd: modelData.travel * e * windowDepartureWindow.spanScale
                readonly property real lat: modelData.cross * e * windowDepartureWindow.spanScale
                readonly property real c: Math.cos(windowDepartureWindow.departAngle)
                readonly property real s: Math.sin(windowDepartureWindow.departAngle)
                visible: windowDepartureWindow.progress > lag && lt < 1
                width: modelData.streak ? (modelData.len * (0.65 + 0.75 * e)) : modelData.len
                height: modelData.th
                radius: height * 0.5
                color: windowDepartureWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + c * fwd - s * lat - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + s * fwd + c * lat + Math.sin(lt * Math.PI * 2) * 8 - height * 0.5
                rotation: modelData.streak ? (windowDepartureWindow.departAngle * 57.2958) : 0
                opacity: root.smoothFade(lt, 0.16) * (modelData.streak ? 0.90 : 0.84)
            }
        }
    }

    property QuickWindow.Window windowArrivalOverlay: QuickWindow.Window {
        id: windowArrivalWindow
        flags: Qt.ToolTip | Qt.BypassWindowManagerHint | Qt.FramelessWindowHint | Qt.WindowTransparentForInput
        color: "transparent"
        width: 600
        height: 400
        visible: false

        readonly property int pad: 140
        property real progress: 0
        property real winX: pad
        property real winY: pad
        property real winW: 200
        property real winH: 100
        property real spanScale: 1.0
        property real approachAngle: Math.PI
        property real travelAngle: 0
        property bool sweepRight: true
        property real seedA: 0
        property real seedB: 0
        property bool useSun: false
        property bool loggedFrame: false
        readonly property real cryst: root.easeInOutCubic(Math.max(0, Math.min(1, (progress - 0.14) / 0.42)))
        readonly property real riftX: sweepRight ? (winX + winW * cryst) : (winX + winW * (1 - cryst))

        // Layer 1: 6 massive contiguous incoming smoke surge billows condensing into the window body.
        readonly property var surgeDefs: [
            { u: 0.14, v: 0.28, s0: 900, s1: 300, r0: 360, jit: 0.00, dur: 0.62, tilt: -6, op: 0.72 },
            { u: 0.18, v: 0.74, s0: 940, s1: 320, r0: 390, jit: 0.02, dur: 0.64, tilt:  5, op: 0.70 },
            { u: 0.48, v: 0.34, s0: 920, s1: 310, r0: 420, jit: 0.01, dur: 0.66, tilt:  4, op: 0.74 },
            { u: 0.52, v: 0.72, s0: 880, s1: 290, r0: 400, jit: 0.03, dur: 0.64, tilt: -5, op: 0.70 },
            { u: 0.82, v: 0.30, s0: 860, s1: 280, r0: 470, jit: 0.02, dur: 0.66, tilt: -4, op: 0.72 },
            { u: 0.84, v: 0.74, s0: 840, s1: 270, r0: 490, jit: 0.04, dur: 0.66, tilt:  7, op: 0.68 }
        ]

        // Layer 2: 22 directional inward-condensing billowing plumes rushing in from approachAngle.
        readonly property var plumeDefs: [
            { u: 0.04, v: 0.08, s0: 500, s1: 160, r0: 290, cross: -44, jit: 0.01, dur: 0.56, tilt: -14, op: 0.78 },
            { u: 0.08, v: 0.40, s0: 540, s1: 175, r0: 320, cross: -18, jit: 0.03, dur: 0.58, tilt:  10, op: 0.82 },
            { u: 0.06, v: 0.72, s0: 510, s1: 165, r0: 300, cross:  30, jit: 0.02, dur: 0.56, tilt:  -8, op: 0.78 },
            { u: 0.14, v: 0.94, s0: 480, s1: 150, r0: 280, cross:  42, jit: 0.04, dur: 0.54, tilt:  12, op: 0.74 },
            { u: 0.24, v: 0.16, s0: 520, s1: 168, r0: 340, cross: -50, jit: 0.00, dur: 0.58, tilt: -10, op: 0.80 },
            { u: 0.28, v: 0.52, s0: 540, s1: 180, r0: 370, cross:  12, jit: 0.03, dur: 0.60, tilt:   6, op: 0.82 },
            { u: 0.26, v: 0.84, s0: 500, s1: 162, r0: 330, cross:  38, jit: 0.02, dur: 0.56, tilt: -12, op: 0.76 },
            { u: 0.38, v: 0.05, s0: 490, s1: 158, r0: 360, cross: -54, jit: 0.03, dur: 0.58, tilt:  16, op: 0.76 },
            { u: 0.42, v: 0.36, s0: 530, s1: 176, r0: 400, cross: -16, jit: 0.01, dur: 0.60, tilt:  -6, op: 0.84 },
            { u: 0.44, v: 0.68, s0: 520, s1: 170, r0: 390, cross:  24, jit: 0.04, dur: 0.58, tilt:   9, op: 0.80 },
            { u: 0.48, v: 0.96, s0: 480, s1: 154, r0: 350, cross:  46, jit: 0.03, dur: 0.54, tilt: -14, op: 0.74 },
            { u: 0.58, v: 0.14, s0: 520, s1: 168, r0: 420, cross: -44, jit: 0.02, dur: 0.58, tilt:  12, op: 0.80 },
            { u: 0.62, v: 0.48, s0: 540, s1: 184, r0: 450, cross:   8, jit: 0.00, dur: 0.60, tilt:  -9, op: 0.84 },
            { u: 0.60, v: 0.82, s0: 500, s1: 162, r0: 410, cross:  36, jit: 0.03, dur: 0.56, tilt:  11, op: 0.78 },
            { u: 0.72, v: 0.06, s0: 490, s1: 158, r0: 430, cross: -52, jit: 0.04, dur: 0.58, tilt: -16, op: 0.76 },
            { u: 0.76, v: 0.34, s0: 530, s1: 174, r0: 460, cross: -22, jit: 0.02, dur: 0.60, tilt:   8, op: 0.82 },
            { u: 0.74, v: 0.66, s0: 515, s1: 168, r0: 440, cross:  26, jit: 0.04, dur: 0.56, tilt: -10, op: 0.80 },
            { u: 0.78, v: 0.94, s0: 470, s1: 148, r0: 400, cross:  44, jit: 0.01, dur: 0.54, tilt:  14, op: 0.74 },
            { u: 0.88, v: 0.16, s0: 510, s1: 164, r0: 470, cross: -40, jit: 0.03, dur: 0.58, tilt:  10, op: 0.78 },
            { u: 0.92, v: 0.46, s0: 540, s1: 180, r0: 480, cross: -10, jit: 0.00, dur: 0.60, tilt:  -8, op: 0.82 },
            { u: 0.90, v: 0.76, s0: 500, s1: 160, r0: 460, cross:  34, jit: 0.04, dur: 0.56, tilt:  12, op: 0.76 },
            { u: 0.96, v: 0.92, s0: 470, s1: 148, r0: 430, cross:  40, jit: 0.02, dur: 0.54, tilt: -12, op: 0.74 }
        ]

        // Layer 3: 10 fast incoming wind-sheared streamers collapsing into the coalescing wavefront.
        readonly property var streamerDefs: [
            { u: 0.16, v: 0.10, w0: 760, w1: 220, h0: 184, h1: 68, r0: 340, cross: -32, jit: 0.01, dur: 0.54, tilt: -10, op: 0.80 },
            { u: 0.30, v: 0.28, w0: 820, w1: 240, h0: 198, h1: 72, r0: 390, cross: -16, jit: 0.03, dur: 0.56, tilt:   6, op: 0.84 },
            { u: 0.20, v: 0.56, w0: 720, w1: 200, h0: 176, h1: 64, r0: 360, cross:  14, jit: 0.00, dur: 0.52, tilt:  -8, op: 0.76 },
            { u: 0.36, v: 0.84, w0: 760, w1: 215, h0: 184, h1: 68, r0: 380, cross:  28, jit: 0.04, dur: 0.54, tilt:  11, op: 0.78 },
            { u: 0.50, v: 0.18, w0: 820, w1: 240, h0: 202, h1: 74, r0: 450, cross: -24, jit: 0.00, dur: 0.58, tilt:  -6, op: 0.86 },
            { u: 0.56, v: 0.48, w0: 800, w1: 230, h0: 196, h1: 72, r0: 470, cross:   6, jit: 0.03, dur: 0.56, tilt:   8, op: 0.84 },
            { u: 0.62, v: 0.78, w0: 740, w1: 210, h0: 180, h1: 66, r0: 430, cross:  22, jit: 0.02, dur: 0.54, tilt: -12, op: 0.78 },
            { u: 0.76, v: 0.22, w0: 780, w1: 225, h0: 190, h1: 70, r0: 490, cross: -20, jit: 0.04, dur: 0.56, tilt:   9, op: 0.82 },
            { u: 0.82, v: 0.58, w0: 800, w1: 235, h0: 196, h1: 72, r0: 510, cross:  12, jit: 0.01, dur: 0.56, tilt:  -7, op: 0.84 },
            { u: 0.88, v: 0.88, w0: 700, w1: 195, h0: 170, h1: 62, r0: 460, cross:  24, jit: 0.05, dur: 0.52, tilt:  12, op: 0.74 }
        ]

        // Layer 6: 24 fast incoming streak sparks & motes snapping into the coalescing border.
        readonly property var sparkDefs: [
            { u: 0.08, v: 0.08, len: 24, th: 3.0, r0: 340, cross: -44, jit: 0.02, dur: 0.52, streak: true },
            { u: 0.14, v: 0.24, len: 5,  th: 5.0, r0: 290, cross: -24, jit: 0.04, dur: 0.54, streak: false },
            { u: 0.12, v: 0.44, len: 30, th: 3.2, r0: 400, cross: -10, jit: 0.01, dur: 0.54, streak: true },
            { u: 0.18, v: 0.62, len: 4,  th: 4.0, r0: 310, cross:  16, jit: 0.05, dur: 0.56, streak: false },
            { u: 0.16, v: 0.82, len: 22, th: 2.8, r0: 350, cross:  38, jit: 0.03, dur: 0.52, streak: true },
            { u: 0.26, v: 0.14, len: 28, th: 3.4, r0: 390, cross: -34, jit: 0.03, dur: 0.54, streak: true },
            { u: 0.32, v: 0.36, len: 6,  th: 6.0, r0: 320, cross: -12, jit: 0.00, dur: 0.56, streak: false },
            { u: 0.34, v: 0.54, len: 32, th: 3.5, r0: 450, cross:  10, jit: 0.02, dur: 0.56, streak: true },
            { u: 0.30, v: 0.74, len: 5,  th: 5.0, r0: 300, cross:  26, jit: 0.06, dur: 0.54, streak: false },
            { u: 0.38, v: 0.90, len: 20, th: 2.6, r0: 370, cross:  44, jit: 0.03, dur: 0.52, streak: true },
            { u: 0.46, v: 0.08, len: 26, th: 3.0, r0: 430, cross: -40, jit: 0.04, dur: 0.54, streak: true },
            { u: 0.50, v: 0.30, len: 6,  th: 6.0, r0: 350, cross: -16, jit: 0.01, dur: 0.56, streak: false },
            { u: 0.52, v: 0.50, len: 32, th: 4.0, r0: 490, cross:   4, jit: 0.03, dur: 0.56, streak: true },
            { u: 0.48, v: 0.70, len: 5,  th: 5.0, r0: 330, cross:  22, jit: 0.05, dur: 0.54, streak: false },
            { u: 0.56, v: 0.88, len: 24, th: 3.0, r0: 410, cross:  36, jit: 0.02, dur: 0.52, streak: true },
            { u: 0.64, v: 0.16, len: 30, th: 3.2, r0: 460, cross: -32, jit: 0.03, dur: 0.54, streak: true },
            { u: 0.68, v: 0.40, len: 4,  th: 4.0, r0: 340, cross:  -8, jit: 0.00, dur: 0.54, streak: false },
            { u: 0.66, v: 0.64, len: 28, th: 3.4, r0: 440, cross:  18, jit: 0.04, dur: 0.56, streak: true },
            { u: 0.72, v: 0.84, len: 5,  th: 5.0, r0: 320, cross:  32, jit: 0.03, dur: 0.52, streak: false },
            { u: 0.80, v: 0.12, len: 22, th: 2.8, r0: 480, cross: -32, jit: 0.02, dur: 0.54, streak: true },
            { u: 0.84, v: 0.34, len: 6,  th: 6.0, r0: 370, cross: -10, jit: 0.05, dur: 0.56, streak: false },
            { u: 0.86, v: 0.56, len: 30, th: 3.6, r0: 510, cross:  12, jit: 0.01, dur: 0.56, streak: true },
            { u: 0.88, v: 0.78, len: 18, th: 2.6, r0: 430, cross:  28, jit: 0.04, dur: 0.52, streak: true },
            { u: 0.94, v: 0.48, len: 26, th: 3.0, r0: 500, cross:  -4, jit: 0.02, dur: 0.54, streak: true }
        ]

        readonly property var riftGlowYs: [0.18, 0.50, 0.82]

        readonly property var cornerDefs: [
            { u: 0.0, v: 0.0 },
            { u: 1.0, v: 0.0 },
            { u: 0.0, v: 1.0 },
            { u: 1.0, v: 1.0 }
        ]

        function stopAnimation() {
            windowArrivalSeq.stop();
            windowArrivalWindow.visible = false;
        }

        function trigger(rect, incomingAngle, arrUseSun) {
            if (!rect) {
                return;
            }
            windowArrivalSeq.stop();
            var clampedW = Math.max(32, Math.min(3200 - pad * 2, rect.width));
            var clampedH = Math.max(32, Math.min(2000 - pad * 2, rect.height));
            var inAng = (typeof incomingAngle === "number" && !isNaN(incomingAngle)) ? incomingAngle : Math.PI;
            var travAng = inAng + Math.PI;
            windowArrivalWindow.winX = pad;
            windowArrivalWindow.winY = pad;
            windowArrivalWindow.winW = clampedW;
            windowArrivalWindow.winH = clampedH;
            windowArrivalWindow.spanScale = Math.max(0.48, Math.min(1.38, Math.sqrt(clampedW * clampedH) / 1400));
            windowArrivalWindow.useSun = !!arrUseSun;
            windowArrivalWindow.approachAngle = inAng;
            windowArrivalWindow.travelAngle = travAng;
            windowArrivalWindow.sweepRight = Math.cos(travAng) >= 0;
            windowArrivalWindow.seedA = (Math.random() - 0.5) * 0.16;
            windowArrivalWindow.seedB = (Math.random() - 0.5) * 14.0;
            windowArrivalWindow.progress = 0;
            windowArrivalWindow.loggedFrame = false;
            var targetX = Math.round(rect.x - pad);
            var targetY = Math.round(rect.y - pad);
            windowArrivalWindow.width = Math.round(clampedW + pad * 2);
            windowArrivalWindow.height = Math.round(clampedH + pad * 2);
            windowArrivalWindow.x = targetX;
            windowArrivalWindow.y = targetY;
            windowArrivalWindow.visible = true;
            windowArrivalWindow.x = targetX;
            windowArrivalWindow.y = targetY;
            windowArrivalSeq.restart();
        }

        onSceneGraphError: (error, message) => {
            console.warn("Sunbeam window FX: arrival sceneGraphError:", message);
        }

        onFrameSwapped: {
            if (windowArrivalWindow.visible && !windowArrivalWindow.loggedFrame) {
                windowArrivalWindow.loggedFrame = true;
                console.info("Sunbeam window FX: arrival frameSwapped at", windowArrivalWindow.x, windowArrivalWindow.y);
            }
        }

        SequentialAnimation {
            id: windowArrivalSeq
            NumberAnimation {
                target: windowArrivalWindow
                property: "progress"
                from: 0.0
                to: 1.0
                duration: root.windowArrivalDurationMs
                easing.type: Easing.Linear
            }
            ScriptAction {
                script: {
                    windowArrivalWindow.visible = false;
                }
            }
        }

        // Layer 1: 6 massive contiguous incoming smoke surge billows condensing into the window body
        Repeater {
            model: windowArrivalWindow.surgeDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowArrivalWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.12 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - lag) / modelData.dur))
                readonly property real pull: root.easeInOutCubic(lt)
                readonly property real dist: modelData.r0 * (1 - pull) * windowArrivalWindow.spanScale
                readonly property real w: (modelData.s0 + (modelData.s1 - modelData.s0) * pull) * windowArrivalWindow.spanScale
                readonly property real alphaIn: Math.min(1, lt * 3.2)
                readonly property real alphaOut: lt > 0.72 ? (1 - lt) / 0.28 : 1
                source: windowArrivalWindow.useSun ? root.sunPlumeSvg : root.moonPlumeSvg
                sourceSize: Qt.size(256, 160)
                smooth: true
                visible: windowArrivalWindow.progress > lag && lt < 1
                width: w
                height: w * 0.64
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + Math.cos(windowArrivalWindow.approachAngle) * dist - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + Math.sin(windowArrivalWindow.approachAngle) * dist - height * 0.5
                rotation: modelData.tilt + windowArrivalWindow.seedB * 0.4 + (windowArrivalWindow.sweepRight ? -1 : 1) * 10 * (1 - pull)
                opacity: alphaIn * alphaOut * modelData.op
            }
        }

        // Layer 2: 22 directional inward-condensing billowing plumes rushing in from approachAngle
        Repeater {
            model: windowArrivalWindow.plumeDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowArrivalWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.18 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - lag) / modelData.dur))
                readonly property real pull: root.easeInOutCubic(lt)
                readonly property real rem: 1 - pull
                readonly property real fwd: modelData.r0 * rem * windowArrivalWindow.spanScale
                readonly property real lat: modelData.cross * rem * windowArrivalWindow.spanScale
                readonly property real c: Math.cos(windowArrivalWindow.approachAngle)
                readonly property real s: Math.sin(windowArrivalWindow.approachAngle)
                readonly property real w: (modelData.s0 + (modelData.s1 - modelData.s0) * pull) * windowArrivalWindow.spanScale
                readonly property real alphaIn: Math.min(1, lt * 3.0)
                readonly property real alphaOut: lt > 0.72 ? (1 - lt) / 0.28 : 1
                source: windowArrivalWindow.useSun ? root.sunPlumeSvg : root.moonPlumeSvg
                sourceSize: Qt.size(256, 160)
                smooth: true
                visible: windowArrivalWindow.progress > lag && lt < 1
                width: w
                height: w * 0.625
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + c * fwd - s * lat - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + s * fwd + c * lat - height * 0.5
                rotation: (windowArrivalWindow.travelAngle * 57.2958) + modelData.tilt + windowArrivalWindow.seedB + 12 * rem * (modelData.cross >= 0 ? 1 : -1)
                opacity: alphaIn * alphaOut * modelData.op
            }
        }

        // Layer 3: 10 fast incoming wind-sheared streamers collapsing into the coalescing wavefront
        Repeater {
            model: windowArrivalWindow.streamerDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowArrivalWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.16 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - lag) / modelData.dur))
                readonly property real pull: root.easeInOutCubic(lt)
                readonly property real rem: 1 - pull
                readonly property real fwd: modelData.r0 * rem * windowArrivalWindow.spanScale
                readonly property real lat: modelData.cross * rem * windowArrivalWindow.spanScale
                readonly property real c: Math.cos(windowArrivalWindow.approachAngle)
                readonly property real s: Math.sin(windowArrivalWindow.approachAngle)
                source: windowArrivalWindow.useSun ? root.sunStreamerSvg : root.moonStreamerSvg
                sourceSize: Qt.size(256, 96)
                smooth: true
                visible: windowArrivalWindow.progress > lag && lt < 1
                width: (modelData.w0 + (modelData.w1 - modelData.w0) * pull) * windowArrivalWindow.spanScale
                height: (modelData.h0 + (modelData.h1 - modelData.h0) * pull) * windowArrivalWindow.spanScale
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + c * fwd - s * lat - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + s * fwd + c * lat - height * 0.5
                rotation: (windowArrivalWindow.travelAngle * 57.2958) + modelData.tilt + windowArrivalWindow.seedA * 25
                opacity: Math.sin(lt * Math.PI) * modelData.op
            }
        }

        // Layer 4a: Clipped coalescing spectral window unveiling behind the crystallization rift (0.14 -> 0.56)
        Item {
            clip: true
            visible: windowArrivalWindow.progress >= 0.14 && windowArrivalWindow.progress < 0.56
            x: windowArrivalWindow.sweepRight ? windowArrivalWindow.winX : windowArrivalWindow.riftX
            y: windowArrivalWindow.winY - 12
            width: Math.max(0, windowArrivalWindow.sweepRight
                ? (windowArrivalWindow.riftX - windowArrivalWindow.winX)
                : (windowArrivalWindow.winX + windowArrivalWindow.winW - windowArrivalWindow.riftX))
            height: windowArrivalWindow.winH + 24

            Rectangle {
                readonly property real p: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.14) / 0.42))
                x: windowArrivalWindow.winX - parent.x
                y: 12
                width: windowArrivalWindow.winW
                height: windowArrivalWindow.winH
                radius: 10
                border.color: windowArrivalWindow.useSun ? "#fff0b8" : "#d0c2f0"
                border.width: 3
                opacity: 0.35 + 0.58 * root.easeOutCubic(p)
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0.0; color: windowArrivalWindow.useSun ? "#40e8aa38" : "#4c5c3e9e" }
                    GradientStop { position: 0.5; color: windowArrivalWindow.useSun ? "#28f2b846" : "#382c1c54" }
                    GradientStop { position: 1.0; color: windowArrivalWindow.useSun ? "#48ffe89e" : "#547454b8" }
                }

                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 3
                    height: Math.min(34, Math.max(14, parent.height * 0.12))
                    radius: 8
                    color: windowArrivalWindow.useSun ? "#48fff0b8" : "#48c8bce8"
                }
            }
        }

        // Layer 4b: Sweeping crystallization rift curtain riding on the unveil boundary (0.14 -> 0.56)
        Rectangle {
            readonly property real p: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.14) / 0.42))
            readonly property real rw: 180 * windowArrivalWindow.spanScale
            visible: windowArrivalWindow.progress >= 0.14 && windowArrivalWindow.progress < 0.56
            x: windowArrivalWindow.riftX - rw * 0.5
            y: windowArrivalWindow.winY - 26
            width: rw
            height: windowArrivalWindow.winH + 52
            opacity: Math.sin(p * Math.PI) * 0.90
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0;  color: "transparent" }
                GradientStop { position: 0.28; color: windowArrivalWindow.useSun ? "#66e8aa38" : "#705c3e9e" }
                GradientStop { position: 0.50; color: windowArrivalWindow.useSun ? "#eefff6d2" : "#e6dcd0ff" }
                GradientStop { position: 0.72; color: windowArrivalWindow.useSun ? "#66e8aa38" : "#705c3e9e" }
                GradientStop { position: 1.0;  color: "transparent" }
            }
        }

        // Layer 4c: 3 overlapping glow hotspots riding along the crystallization rift edge
        Repeater {
            model: windowArrivalWindow.riftGlowYs
            delegate: Image {
                required property real modelData
                readonly property real p: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.14) / 0.42))
                readonly property real sz: 340 * windowArrivalWindow.spanScale * (0.85 + 0.35 * Math.sin(p * Math.PI))
                source: windowArrivalWindow.useSun ? root.sunGlowCoreSvg : root.moonGlowCoreSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowArrivalWindow.progress >= 0.14 && windowArrivalWindow.progress < 0.56
                width: sz
                height: sz
                x: windowArrivalWindow.riftX - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData - height * 0.5
                opacity: Math.sin(p * Math.PI) * 0.78
            }
        }

        // Layer 4d: Crisp full-perimeter luminous rim flash & lock-in settle (0.56 -> 1.00)
        Rectangle {
            readonly property real ct: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.56) / 0.44))
            readonly property real settle: root.easeOutCubic(Math.min(1, ct / 0.45))
            readonly property real fadeOut: Math.pow(1 - ct, 1.55)
            visible: windowArrivalWindow.progress >= 0.56 && ct < 1
            x: windowArrivalWindow.winX
            y: windowArrivalWindow.winY
            width: windowArrivalWindow.winW
            height: windowArrivalWindow.winH
            radius: 10
            scale: 1.022 - 0.022 * settle
            color: windowArrivalWindow.useSun ? "#24e8aa38" : "#2c6b4fa8"
            border.color: windowArrivalWindow.useSun ? "#fff4c8" : "#dcd0ff"
            border.width: 3.5
            opacity: fadeOut * 0.94

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 3
                height: Math.min(34, Math.max(14, parent.height * 0.12))
                radius: 8
                color: windowArrivalWindow.useSun ? "#40ffeaa0" : "#40c8bce8"
            }
        }

        // Layer 5: 4 corner lock-in flares blooming as the window locks in (0.46 -> 0.86)
        Repeater {
            model: windowArrivalWindow.cornerDefs
            delegate: Image {
                required property var modelData
                readonly property real pt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.46) / 0.40))
                readonly property real sz: (80 + 180 * root.easeOutCubic(pt)) * windowArrivalWindow.spanScale
                source: windowArrivalWindow.useSun ? root.sunGlowCoreSvg : root.moonGlowCoreSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowArrivalWindow.progress >= 0.46 && windowArrivalWindow.progress <= 0.86
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v - height * 0.5
                opacity: Math.sin(pt * Math.PI) * 0.72
            }
        }

        // Layer 6: 24 fast incoming streak sparks & motes snapping into the coalescing border
        Repeater {
            model: windowArrivalWindow.sparkDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real wavePos: windowArrivalWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.18 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - lag) / modelData.dur))
                readonly property real pull: root.easeInCubic(lt)
                readonly property real rem: 1 - pull
                readonly property real fwd: modelData.r0 * rem * windowArrivalWindow.spanScale
                readonly property real lat: modelData.cross * rem * windowArrivalWindow.spanScale
                readonly property real c: Math.cos(windowArrivalWindow.approachAngle)
                readonly property real s: Math.sin(windowArrivalWindow.approachAngle)
                visible: windowArrivalWindow.progress > lag && lt < 1
                width: modelData.streak ? (modelData.len * (0.65 + 0.75 * rem)) : modelData.len
                height: modelData.th
                radius: height * 0.5
                color: windowArrivalWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + c * fwd - s * lat - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + s * fwd + c * lat - height * 0.5
                rotation: modelData.streak ? (windowArrivalWindow.travelAngle * 57.2958) : 0
                opacity: Math.sin(lt * Math.PI) * (modelData.streak ? 0.92 : 0.86)
            }
        }
    }

    property Connections workspaceConnections: Connections {
        target: Workspace
        function onCursorPosChanged() {
            if (!root.cursorEnabled && !root.dualCursorEnabled) {
                return;
            }
            var pos = Workspace.cursorPos;
            var screen = Workspace.screenAt(pos);
            var screenName = screen ? screen.name : "";
            var nowMs = Date.now();

            if (!root.initialized) {
                root.lastPos = pos;
                root.lastScreenName = screenName;
                root.lastMoveMs = nowMs;
                root.initialized = true;
                return;
            }

            var bounds = root.computeDesktopBounds();
            var targetRect = bounds.target.width > 0 ? bounds.target : null;

            var dtMoveMs = root.lastMoveMs > 0 ? (nowMs - root.lastMoveMs) : 0;
            var dtTriggerMs = nowMs - root.lastTriggerMs;
            var dir = root.classifyCursorDirection(root.lastScreenName, screenName);
            var edgeCrossToStream = (dir === "to_stream") && root.isEdgeCrossing(dir, root.lastPos, pos, targetRect, dtMoveMs);

            if (root.cursorEnabled && dir !== "none" && dtTriggerMs >= root.cooldownMs && !root.isEdgeCrossing(dir, root.lastPos, pos, targetRect, dtMoveMs)) {
                console.info(
                    "Sunbeam cursor FX: teleport",
                    root.lastScreenName,
                    "->",
                    screenName,
                    "(" + dir + ")",
                    Math.round(root.lastPos.x) + "," + Math.round(root.lastPos.y),
                    "=>",
                    Math.round(pos.x) + "," + Math.round(pos.y)
                );
                root.playCursorPoof(root.lastPos.x, root.lastPos.y, pos.x, pos.y, dir);
            }

            if (root.dualCursorEnabled && root.dbusService !== "") {
                var minInterval = (screenName === root.targetOutput) ? 35 : 80;
                if (dir !== "none" || (nowMs - root.lastDualReportMs) >= minInterval) {
                    root.lastDualReportMs = nowMs;
                    try {
                        callDBus(
                            root.dbusService,
                            root.dbusPath,
                            root.dbusInterface,
                            "ReportCursor",
                            screenName,
                            pos.x,
                            pos.y,
                            edgeCrossToStream,
                            bounds.target.x,
                            bounds.target.y,
                            bounds.target.width,
                            bounds.target.height,
                            bounds.desktop.x,
                            bounds.desktop.y,
                            bounds.desktop.width,
                            bounds.desktop.height,
                            function(replyJson) {
                                if (!replyJson) return;
                                try {
                                    var r = JSON.parse(replyJson);
                                    if (r && r.snap === "from_stream") {
                                        root.playCursorPoof(r.fromX, r.fromY, r.toX, r.toY, "from_stream");
                                    }
                                } catch (e2) {}
                            }
                        );
                    } catch (e) {}
                }
            }

            root.lastPos = pos;
            root.lastScreenName = screenName;
            root.lastMoveMs = nowMs;
        }

        function onWindowAdded(w) {
            if (!root.windowEnabled) {
                return;
            }
            root.trackWindow(w);
        }

        function onWindowRemoved(w) {
            if (!root.windowEnabled || !w) {
                return;
            }
            try {
                root.untrackWindow(String(w.internalId));
            } catch (e) {}
        }
    }

    Component.onCompleted: {
        var pos = Workspace.cursorPos;
        var s = Workspace.screenAt(pos);
        root.lastPos = pos;
        root.lastScreenName = s ? s.name : "";
        root.lastMoveMs = 0;
        root.initialized = true;
        if (root.windowEnabled) {
            try {
                var wins = root.enumerateWindows();
                for (var i = 0; i < wins.length; ++i) {
                    root.trackWindow(wins[i]);
                }
            } catch (e) {
                console.warn("Sunbeam window FX: failed to enumerate initial windows:", e);
            }
        }
        console.info(
            "Sunbeam cursor FX: QML ready for",
            root.targetOutput,
            "cursor=", root.cursorEnabled,
            "window=", root.windowEnabled,
            "trackedWindows=", Object.keys(root.trackedWindows).length,
            "initialScreen=", root.lastScreenName
        );
    }

    Component.onDestruction: {
        windowArrivalDelayTimer.stop();
        root.pendingWindowArrival = null;
        root.untrackAllWindows();
        departureWindow.stopAnimation();
        arrivalWindow.stopAnimation();
        windowDepartureWindow.stopAnimation();
        windowArrivalWindow.stopAnimation();
    }
}
)QML";

    std::string script(tmpl);
    script = replace_all(std::move(script), "__TARGET_OUTPUT__", json_quote(params.target_output));
    script = replace_all(std::move(script), "__FX_STYLE__", json_quote(style_to_string(params.style)));
    script = replace_all(std::move(script), "__CURSOR_ENABLED__", params.cursor_enabled ? "true" : "false");
    script = replace_all(std::move(script), "__WINDOW_ENABLED__", params.window_enabled ? "true" : "false");
    script = replace_all(std::move(script), "__DUAL_CURSOR_ENABLED__", params.dual_cursor_enabled ? "true" : "false");
    script = replace_all(std::move(script), "__DBUS_SERVICE__", json_quote(params.dbus_service));
    script = replace_all(std::move(script), "__OVERLAY_SIZE__", std::to_string(overlay_size));
    script = replace_all(std::move(script), "__DEPARTURE_MS__", std::to_string(dep_ms));
    script = replace_all(std::move(script), "__ARRIVAL_DELAY_MS__", std::to_string(arr_delay_ms));
    script = replace_all(std::move(script), "__ARRIVAL_MS__", std::to_string(arr_ms));
    script = replace_all(std::move(script), "__COOLDOWN_MS__", std::to_string(cooldown_ms));
    script = replace_all(std::move(script), "__WINDOW_DEPARTURE_MS__", std::to_string(win_dep_ms));
    script = replace_all(std::move(script), "__WINDOW_ARRIVAL_DELAY_MS__", std::to_string(win_arr_delay_ms));
    script = replace_all(std::move(script), "__WINDOW_ARRIVAL_MS__", std::to_string(win_arr_ms));
    script = replace_all(std::move(script), "__WINDOW_COOLDOWN_MS__", std::to_string(win_cooldown_ms));
    return script;
  }

#if defined(__linux__) && defined(SUNBEAM_HAS_GIO)
  namespace {
    constexpr const char *KWIN_PLUGIN_NAME = "sunbeam_cursor_fx";
    constexpr const char *DBUS_PATH = "/dev/lizardbyte/sunbeam/CursorFx";
    constexpr const char *DBUS_INTERFACE = "dev.lizardbyte.sunbeam.CursorFx";
    constexpr const char *DBUS_INTROSPECTION_XML = R"XML(
<node>
  <interface name="dev.lizardbyte.sunbeam.CursorFx">
    <method name="ReportCursor">
      <arg type="s" name="screen" direction="in"/>
      <arg type="d" name="x" direction="in"/>
      <arg type="d" name="y" direction="in"/>
      <arg type="b" name="edgeCross" direction="in"/>
      <arg type="d" name="tx" direction="in"/>
      <arg type="d" name="ty" direction="in"/>
      <arg type="d" name="tw" direction="in"/>
      <arg type="d" name="th" direction="in"/>
      <arg type="d" name="dx" direction="in"/>
      <arg type="d" name="dy" direction="in"/>
      <arg type="d" name="dw" direction="in"/>
      <arg type="d" name="dh" direction="in"/>
      <arg type="s" name="replyJson" direction="out"/>
    </method>
  </interface>
</node>
)XML";

    std::int64_t steady_now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
      ).count();
    }

    struct runtime_state_t {
      std::mutex mutex;
      std::condition_variable cv;
      std::thread worker;

      bool running = false;
      bool stop_requested = false;
      bool reconcile_dirty = false;
      bool enabled = true;
      bool window_enabled = true;
      bool dual_cursor_enabled = true;
      bool session_active = false;
      std::string desired_output;
      style_t desired_style = style_t::sun_to_moon;

      std::atomic<bool> fast_enabled {true};
      std::atomic<bool> fast_window_enabled {true};
      std::atomic<bool> fast_dual_cursor_enabled {true};
      std::atomic<int> fast_style {static_cast<int>(style_t::sun_to_moon)};

      // Dual Cursor Memory state (guarded by mutex)
      dual_cursor_state_t dual_cursor {};
      desk_warp_callback_t desk_warp_cb;

#ifdef SUNSHINE_BUILD_KWIN
      std::mutex desk_wl_mutex;
      struct wl_display *desk_dpy = nullptr;
      struct wl_registry *desk_reg = nullptr;
      struct org_kde_kwin_fake_input *desk_fi = nullptr;
      uint32_t desk_fi_ver = 0;
      bool desk_fi_failed = false;
#endif

      // Worker-owned KWin/GDBus state
      GDBusConnection *dbus_conn = nullptr;
      GDBusNodeInfo *introspection = nullptr;
      GMainContext *main_ctx = nullptr;
      GMainLoop *main_loop = nullptr;
      std::thread loop_thread;
      bool loop_started = false;
      guint registration_id = 0;
      std::string unique_bus_name;
      bool dbus_warned = false;
      int loaded_script_id = -1;
      std::string loaded_output;
      style_t loaded_style = style_t::sun_to_moon;
      bool loaded_cursor_enabled = true;
      bool loaded_window_enabled = true;
      bool loaded_dual_cursor_enabled = true;
      std::string loaded_script_path;
      std::uint64_t load_seq = 0;
    };

    runtime_state_t &rt() {
      static runtime_state_t instance;
      return instance;
    }

    bool has_graphical_session() {
      const char *wayland = std::getenv("WAYLAND_DISPLAY");
      const char *x11 = std::getenv("DISPLAY");
      return (wayland && wayland[0] != '\0') || (x11 && x11[0] != '\0');
    }

    fs::path runtime_base_dir() {
      const char *runtime_dir = std::getenv("XDG_RUNTIME_DIR");
      return (runtime_dir && runtime_dir[0] != '\0') ? fs::path(runtime_dir) : fs::temp_directory_path();
    }

    fs::path script_root_dir() {
      return runtime_base_dir() / "sunbeam-cursor-fx";
    }

    void remove_script_bundle(const std::string &script_path) {
      if (script_path.empty()) {
        return;
      }
      std::error_code ec;
      const fs::path p(script_path);
      const fs::path parent = p.parent_path();
      const fs::path root_dir = script_root_dir();
      unlink(script_path.c_str());
      if (!parent.empty() && parent.parent_path() == root_dir) {
        fs::remove_all(parent, ec);
      }
    }

    bool parse_run_dir_pid(const std::string &name, pid_t &out_pid) {
      constexpr std::string_view prefix = "run-";
      if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) {
        return false;
      }
      const std::size_t dash = name.find('-', prefix.size());
      if (dash == std::string::npos || dash == prefix.size()) {
        return false;
      }
      const std::string pid_str = name.substr(prefix.size(), dash - prefix.size());
      char *end = nullptr;
      errno = 0;
      const long val = std::strtol(pid_str.c_str(), &end, 10);
      if (errno != 0 || !end || *end != '\0' || val <= 0) {
        return false;
      }
      out_pid = static_cast<pid_t>(val);
      return true;
    }

    void cleanup_stale_runtime_files() {
      std::error_code ec;
      const fs::path base = runtime_base_dir();
      const pid_t self_pid = getpid();

      // Remove legacy flat QML files written by older Sunbeam builds (0.2.0-beta.6).
      for (const auto &entry : fs::directory_iterator(base, ec)) {
        if (ec) {
          break;
        }
        const std::string name = entry.path().filename().string();
        if (entry.is_regular_file(ec) && name.rfind("sunbeam-cursor-fx-", 0) == 0 && name.ends_with(".qml")) {
          unlink(entry.path().c_str());
        }
      }

      // Remove stale per-load subdirectories belonging to this process or exited processes.
      ec.clear();
      const fs::path root_dir = script_root_dir();
      if (!fs::is_directory(root_dir, ec)) {
        return;
      }
      for (const auto &entry : fs::directory_iterator(root_dir, ec)) {
        if (ec) {
          break;
        }
        if (!entry.is_directory(ec)) {
          continue;
        }
        pid_t owner_pid = 0;
        if (!parse_run_dir_pid(entry.path().filename().string(), owner_pid)) {
          continue;
        }
        if (owner_pid == self_pid || (kill(owner_pid, 0) != 0 && errno == ESRCH)) {
          std::error_code rm_ec;
          fs::remove_all(entry.path(), rm_ec);
        }
      }
    }

    std::string write_temp_qml(runtime_state_t &st, const std::string &content) {
      std::error_code ec;
      const fs::path root_dir = script_root_dir();
      fs::create_directories(root_dir, ec);
      if (ec) {
        return {};
      }
      chmod(root_dir.c_str(), 0700);

      // Isolate each load in a fresh timestamped directory so Qt6 QQmlTypeLoader never hits
      // stale cached listings ("File name case mismatch" or reused URLs across execv restarts).
      const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count();
      const fs::path load_dir = root_dir / (
        "run-" + std::to_string(getpid()) + "-" + std::to_string(epoch_ms) + "-" + std::to_string(++st.load_seq)
      );
      fs::create_directory(load_dir, ec);
      if (ec) {
        return {};
      }
      chmod(load_dir.c_str(), 0700);

      const fs::path path = load_dir / "main.qml";
      const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (fd < 0) {
        fs::remove_all(load_dir, ec);
        return {};
      }
      const char *ptr = content.data();
      std::size_t remaining = content.size();
      while (remaining > 0) {
        const ssize_t n = write(fd, ptr, remaining);
        if (n <= 0) {
          close(fd);
          fs::remove_all(load_dir, ec);
          return {};
        }
        ptr += n;
        remaining -= static_cast<std::size_t>(n);
      }
      close(fd);
      return path.string();
    }

    void kwin_unload_script(GDBusConnection *conn) {
      if (!conn) {
        return;
      }
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        "/Scripting",
        "org.kde.kwin.Scripting",
        "unloadScript",
        g_variant_new("(s)", KWIN_PLUGIN_NAME),
        G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE,
        500,
        nullptr,
        &err
      );
      if (reply) {
        g_variant_unref(reply);
      }
      if (err) {
        g_error_free(err);
      }
    }

    void kwin_stop_script(GDBusConnection *conn, int script_id) {
      if (!conn || script_id < 0) {
        return;
      }
      const std::string path = "/Scripting/Script" + std::to_string(script_id);
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        path.c_str(),
        "org.kde.kwin.Script",
        "stop",
        nullptr,
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        300,
        nullptr,
        &err
      );
      if (reply) {
        g_variant_unref(reply);
      }
      if (err) {
        g_error_free(err);
      }
    }

    int kwin_load_declarative_script(GDBusConnection *conn, const std::string &script_path) {
      if (!conn) {
        return -1;
      }
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        "/Scripting",
        "org.kde.kwin.Scripting",
        "loadDeclarativeScript",
        g_variant_new("(ss)", script_path.c_str(), KWIN_PLUGIN_NAME),
        G_VARIANT_TYPE("(i)"),
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        nullptr,
        &err
      );
      if (!reply) {
        BOOST_LOG(warning) << "Sunbeam cursor FX: KWin loadDeclarativeScript failed: "
                           << (err ? err->message : "unknown error");
        if (err) {
          g_error_free(err);
        }
        return -1;
      }
      gint32 script_id = -1;
      g_variant_get(reply, "(i)", &script_id);
      g_variant_unref(reply);
      return static_cast<int>(script_id);
    }

    bool kwin_run_script(GDBusConnection *conn, int script_id) {
      if (!conn || script_id < 0) {
        return false;
      }
      const std::string path = "/Scripting/Script" + std::to_string(script_id);
      GError *err = nullptr;
      GVariant *reply = g_dbus_connection_call_sync(
        conn,
        "org.kde.KWin",
        path.c_str(),
        "org.kde.kwin.Script",
        "run",
        nullptr,
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        nullptr,
        &err
      );
      if (!reply) {
        BOOST_LOG(warning) << "Sunbeam cursor FX: KWin script run failed: "
                           << (err ? err->message : "unknown error");
        if (err) {
          g_error_free(err);
        }
        return false;
      }
      g_variant_unref(reply);
      return true;
    }

    GDBusConnection *ensure_dbus_conn(runtime_state_t &st) {
      if (st.dbus_conn) {
        return st.dbus_conn;
      }
      if (!has_graphical_session()) {
        return nullptr;
      }
      GError *err = nullptr;
      st.dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
      if (!st.dbus_conn) {
        if (!st.dbus_warned) {
          BOOST_LOG(warning) << "Sunbeam cursor FX: failed to connect to session D-Bus: "
                             << (err ? err->message : "unknown error");
          st.dbus_warned = true;
        }
        if (err) {
          g_error_free(err);
        }
        return nullptr;
      }
      return st.dbus_conn;
    }

    void unload_current(runtime_state_t &st) {
      if (st.loaded_script_id >= 0 || !st.loaded_output.empty()) {
        if (st.dbus_conn) {
          if (st.loaded_script_id >= 0) {
            kwin_stop_script(st.dbus_conn, st.loaded_script_id);
          }
          kwin_unload_script(st.dbus_conn);
        }
        BOOST_LOG(info) << "Sunbeam cursor FX: unloaded KWin declarative script for output ["
                        << st.loaded_output << "]";
      }
      if (!st.loaded_script_path.empty()) {
        remove_script_bundle(st.loaded_script_path);
        st.loaded_script_path.clear();
      }
      st.loaded_script_id = -1;
      st.loaded_output.clear();
    }

#ifdef SUNSHINE_BUILD_KWIN
    void on_desk_wl_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
      auto *st = static_cast<runtime_state_t *>(data);
      if (std::strcmp(iface, org_kde_kwin_fake_input_interface.name) == 0) {
        st->desk_fi_ver = std::min<uint32_t>(ver, 6);
        st->desk_fi = static_cast<struct org_kde_kwin_fake_input *>(
          wl_registry_bind(reg, name, &org_kde_kwin_fake_input_interface, st->desk_fi_ver)
        );
      }
    }

    void on_desk_wl_remove(void * /*data*/, struct wl_registry * /*reg*/, uint32_t /*name*/) {}

    constexpr struct wl_registry_listener k_desk_wl_listener {
      on_desk_wl_global,
      on_desk_wl_remove,
    };

    void close_desk_fake_input(runtime_state_t &st) {
      std::lock_guard wlg {st.desk_wl_mutex};
      if (st.desk_fi) {
        if (st.desk_fi_ver >= 5) {
          org_kde_kwin_fake_input_destroy(st.desk_fi);
        }
        st.desk_fi = nullptr;
      }
      st.desk_fi_ver = 0;
      if (st.desk_reg) {
        wl_registry_destroy(st.desk_reg);
        st.desk_reg = nullptr;
      }
      if (st.desk_dpy) {
        wl_display_disconnect(st.desk_dpy);
        st.desk_dpy = nullptr;
      }
      st.desk_fi_failed = false;
    }

    bool try_desk_fake_input_warp(runtime_state_t &st, point_t to) {
      std::lock_guard wlg {st.desk_wl_mutex};
      if (st.desk_fi_failed) {
        return false;
      }
      if (!st.desk_dpy) {
        const char *wl = std::getenv("WAYLAND_DISPLAY");
        if (!wl || wl[0] == '\0') {
          st.desk_fi_failed = true;
          return false;
        }
        st.desk_dpy = wl_display_connect(wl);
        if (!st.desk_dpy) {
          st.desk_fi_failed = true;
          return false;
        }
        st.desk_reg = wl_display_get_registry(st.desk_dpy);
        wl_registry_add_listener(st.desk_reg, &k_desk_wl_listener, &st);
        wl_display_roundtrip(st.desk_dpy);
        if (!st.desk_fi || st.desk_fi_ver < 3) {
          if (st.desk_fi && st.desk_fi_ver >= 5) {
            org_kde_kwin_fake_input_destroy(st.desk_fi);
          }
          st.desk_fi = nullptr;
          wl_registry_destroy(st.desk_reg);
          st.desk_reg = nullptr;
          wl_display_disconnect(st.desk_dpy);
          st.desk_dpy = nullptr;
          st.desk_fi_failed = true;
          return false;
        }
        org_kde_kwin_fake_input_authenticate(st.desk_fi, "Sunbeam", "Dual Cursor Memory warp");
        wl_display_flush(st.desk_dpy);
      }
      org_kde_kwin_fake_input_pointer_motion_absolute(
        st.desk_fi,
        wl_fixed_from_double(to.x),
        wl_fixed_from_double(to.y)
      );
      if (wl_display_flush(st.desk_dpy) < 0) {
        st.desk_fi_failed = true;
        return false;
      }
      return true;
    }
#endif

    void execute_desk_warp(runtime_state_t &st, point_t to, rect_t desktop_rect) {
#ifdef SUNSHINE_BUILD_KWIN
      if (try_desk_fake_input_warp(st, to)) {
        return;
      }
#endif
      desk_warp_callback_t cb;
      {
        std::lock_guard lg {st.mutex};
        cb = st.desk_warp_cb;
      }
      if (cb) {
        cb(to, desktop_rect);
      }
    }

    void handle_dbus_method_call(
      GDBusConnection * /*conn*/,
      const gchar * /*sender*/,
      const gchar * /*object_path*/,
      const gchar * /*interface_name*/,
      const gchar *method_name,
      GVariant *parameters,
      GDBusMethodInvocation *invocation,
      gpointer /*user_data*/
    ) {
      if (std::string_view(method_name) != "ReportCursor") {
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", "{}"));
        return;
      }
      const gchar *screen = nullptr;
      gdouble x = 0.0, y = 0.0;
      gboolean edge_cross = FALSE;
      gdouble tx = 0.0, ty = 0.0, tw = 0.0, th = 0.0;
      gdouble dx = 0.0, dy = 0.0, dw = 0.0, dh = 0.0;
      g_variant_get(
        parameters,
        "(&sddbdddddddd)",
        &screen,
        &x,
        &y,
        &edge_cross,
        &tx,
        &ty,
        &tw,
        &th,
        &dx,
        &dy,
        &dw,
        &dh
      );

      auto &st = rt();
      dual_cursor_state_t::snap_event_t snap;
      rect_t desktop_rect {dx, dy, dw, dh};
      {
        std::lock_guard lg {st.mutex};
        snap = st.dual_cursor.on_kwin_cursor_moved(
          steady_now_ms(),
          screen ? std::string_view(screen) : std::string_view {},
          {x, y},
          edge_cross != FALSE,
          {tx, ty, tw, th},
          desktop_rect
        );
        if (desktop_rect.width <= 0.0 || desktop_rect.height <= 0.0) {
          desktop_rect = st.dual_cursor.desktop_rect;
        }
      }

      std::string reply = "{}";
      if (snap.snap_to_desk) {
        BOOST_LOG(info) << "Sunbeam dual cursor: snapping desk cursor "
                        << static_cast<int>(snap.from.x) << "," << static_cast<int>(snap.from.y)
                        << " -> " << static_cast<int>(snap.to.x) << "," << static_cast<int>(snap.to.y);
        execute_desk_warp(st, snap.to, desktop_rect);
        reply = nlohmann::json {
          {"snap", "from_stream"},
          {"fromX", snap.from.x},
          {"fromY", snap.from.y},
          {"toX", snap.to.x},
          {"toY", snap.to.y},
        }.dump();
      }
      g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", reply.c_str()));
    }

    const GDBusInterfaceVTable k_dbus_vtable {
      handle_dbus_method_call,
      nullptr,
      nullptr,
      {nullptr},
    };

    void ensure_dbus_service(runtime_state_t &st) {
      if (!st.dbus_conn) {
        return;
      }
      if (!st.introspection) {
        GError *err = nullptr;
        st.introspection = g_dbus_node_info_new_for_xml(DBUS_INTROSPECTION_XML, &err);
        if (!st.introspection || !st.introspection->interfaces || !st.introspection->interfaces[0]) {
          if (err) {
            g_error_free(err);
          }
          return;
        }
      }
      if (!st.main_ctx) {
        st.main_ctx = g_main_context_new();
      }
      if (!st.main_loop) {
        st.main_loop = g_main_loop_new(st.main_ctx, FALSE);
      }
      if (st.registration_id == 0) {
        g_main_context_push_thread_default(st.main_ctx);
        GError *err = nullptr;
        st.registration_id = g_dbus_connection_register_object(
          st.dbus_conn,
          DBUS_PATH,
          st.introspection->interfaces[0],
          &k_dbus_vtable,
          nullptr,
          nullptr,
          &err
        );
        g_main_context_pop_thread_default(st.main_ctx);
        if (st.registration_id == 0) {
          BOOST_LOG(warning) << "Sunbeam cursor FX: failed to register D-Bus object: "
                             << (err ? err->message : "unknown error");
          if (err) {
            g_error_free(err);
          }
          return;
        }
      }
      const gchar *unique = g_dbus_connection_get_unique_name(st.dbus_conn);
      st.unique_bus_name = unique ? std::string(unique) : std::string {};
      if (!st.loop_started && !st.unique_bus_name.empty()) {
        GMainContext *ctx = st.main_ctx;
        GMainLoop *loop = st.main_loop;
        st.loop_thread = std::thread([ctx, loop]() {
          g_main_context_push_thread_default(ctx);
          g_main_loop_run(loop);
          g_main_context_pop_thread_default(ctx);
        });
        st.loop_started = true;
      }
    }

    void teardown_dbus_service(runtime_state_t &st) {
      if (st.main_loop) {
        g_main_loop_quit(st.main_loop);
      }
      if (st.loop_thread.joinable()) {
        st.loop_thread.join();
      }
      st.loop_started = false;
      if (st.dbus_conn && st.registration_id != 0) {
        g_dbus_connection_unregister_object(st.dbus_conn, st.registration_id);
        st.registration_id = 0;
      }
      if (st.main_loop) {
        g_main_loop_unref(st.main_loop);
        st.main_loop = nullptr;
      }
      if (st.main_ctx) {
        g_main_context_unref(st.main_ctx);
        st.main_ctx = nullptr;
      }
      if (st.introspection) {
        g_dbus_node_info_unref(st.introspection);
        st.introspection = nullptr;
      }
      st.unique_bus_name.clear();
    }

    void load_for_output(
      runtime_state_t &st,
      const std::string &output,
      style_t style,
      bool cursor_enabled,
      bool window_enabled,
      bool dual_cursor_enabled
    ) {
      GDBusConnection *conn = ensure_dbus_conn(st);
      if (!conn) {
        return;
      }
      ensure_dbus_service(st);

      unload_current(st);
      // Clear any stale instance left behind by a previous process.
      kwin_unload_script(conn);

      qml_script_params_t params;
      params.target_output = output;
      params.style = style;
      params.cursor_enabled = cursor_enabled;
      params.window_enabled = window_enabled;
      params.dual_cursor_enabled = dual_cursor_enabled;
      params.dbus_service = st.unique_bus_name;
      const std::string qml = generate_kwin_qml_script(params);
      const std::string path = write_temp_qml(st, qml);
      if (path.empty()) {
        BOOST_LOG(warning) << "Sunbeam cursor FX: failed to write temporary QML script";
        return;
      }

      const int script_id = kwin_load_declarative_script(conn, path);
      if (script_id < 0) {
        remove_script_bundle(path);
        return;
      }

      if (!kwin_run_script(conn, script_id)) {
        kwin_stop_script(conn, script_id);
        kwin_unload_script(conn);
        remove_script_bundle(path);
        return;
      }

      st.loaded_script_id = script_id;
      st.loaded_script_path = path;
      st.loaded_output = output;
      st.loaded_style = style;
      st.loaded_cursor_enabled = cursor_enabled;
      st.loaded_window_enabled = window_enabled;
      st.loaded_dual_cursor_enabled = dual_cursor_enabled;
      BOOST_LOG(info) << "Sunbeam cursor FX: loaded KWin declarative script for output ["
                      << output << "] style [" << style_to_string(style)
                      << "] cursor [" << (cursor_enabled ? "ON" : "OFF")
                      << "] window [" << (window_enabled ? "ON" : "OFF")
                      << "] dualCursor [" << (dual_cursor_enabled ? "ON" : "OFF")
                      << "] from [" << path << "]";
    }

    void worker_loop() {
      auto &st = rt();
      cleanup_stale_runtime_files();
      for (;;) {
        bool want_stop = false;
        bool want_active = false;
        bool want_cursor_enabled = true;
        bool want_window_enabled = true;
        bool want_dual_cursor_enabled = true;
        std::string want_output;
        style_t want_style = style_t::sun_to_moon;

        {
          std::unique_lock lk {st.mutex};
          st.cv.wait(lk, [&st]() {
            return st.stop_requested || st.reconcile_dirty;
          });
          want_stop = st.stop_requested;
          st.reconcile_dirty = false;
          want_cursor_enabled = st.enabled;
          want_window_enabled = st.window_enabled;
          want_dual_cursor_enabled = st.dual_cursor_enabled;
          want_active = !want_stop && (want_cursor_enabled || want_window_enabled || want_dual_cursor_enabled) && st.session_active && !st.desired_output.empty();
          want_output = want_active ? st.desired_output : std::string {};
          want_style = st.desired_style;
        }

        if (want_stop) {
          unload_current(st);
          break;
        }

        if (!want_active) {
          unload_current(st);
        } else if (
          st.loaded_output != want_output ||
          st.loaded_style != want_style ||
          st.loaded_cursor_enabled != want_cursor_enabled ||
          st.loaded_window_enabled != want_window_enabled ||
          st.loaded_dual_cursor_enabled != want_dual_cursor_enabled
        ) {
          load_for_output(st, want_output, want_style, want_cursor_enabled, want_window_enabled, want_dual_cursor_enabled);
        }
      }

      teardown_dbus_service(st);
#ifdef SUNSHINE_BUILD_KWIN
      close_desk_fake_input(st);
#endif
      if (st.dbus_conn) {
        g_object_unref(st.dbus_conn);
        st.dbus_conn = nullptr;
      }
    }
  }  // namespace

  void start() {
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    if (st.running) {
      return;
    }
    st.stop_requested = false;
    st.reconcile_dirty = (st.enabled || st.window_enabled || st.dual_cursor_enabled) && st.session_active && !st.desired_output.empty();
    st.running = true;
    st.worker = std::thread(worker_loop);
  }

  void stop() {
    auto &st = rt();
    std::thread to_join;
    {
      std::lock_guard lg {st.mutex};
      if (!st.running) {
        return;
      }
      st.stop_requested = true;
      to_join = std::move(st.worker);
      st.running = false;
    }
    st.cv.notify_all();
    if (to_join.joinable()) {
      to_join.join();
    }
  }

  void set_target_output(std::string_view output_name) {
    if (output_name.empty()) {
      return;
    }
    auto &st = rt();
    bool changed = false;
    {
      std::lock_guard lg {st.mutex};
      if (!st.session_active || st.desired_output != output_name) {
        st.desired_output.assign(output_name);
        st.session_active = true;
        st.dual_cursor.reset_session(output_name);
        st.dual_cursor.enabled = st.dual_cursor_enabled;
        st.reconcile_dirty = true;
        changed = true;
      }
    }
    if (changed) {
      st.cv.notify_one();
    }
  }

  void clear_session() {
    auto &st = rt();
    bool changed = false;
    {
      std::lock_guard lg {st.mutex};
      if (st.session_active || !st.desired_output.empty()) {
        st.session_active = false;
        st.desired_output.clear();
        st.dual_cursor.reset_session({});
        st.reconcile_dirty = true;
        changed = true;
      }
    }
    if (changed) {
      st.cv.notify_one();
    }
  }

  void set_enabled(bool enabled) {
    auto &st = rt();
    bool changed = false;
    {
      std::lock_guard lg {st.mutex};
      if (st.enabled != enabled) {
        st.enabled = enabled;
        st.fast_enabled.store(enabled, std::memory_order_release);
        st.reconcile_dirty = true;
        changed = true;
      }
    }
    if (changed) {
      st.cv.notify_one();
    }
  }

  bool is_enabled() {
    return rt().fast_enabled.load(std::memory_order_acquire);
  }

  void set_window_enabled(bool enabled) {
    auto &st = rt();
    bool changed = false;
    {
      std::lock_guard lg {st.mutex};
      if (st.window_enabled != enabled) {
        st.window_enabled = enabled;
        st.fast_window_enabled.store(enabled, std::memory_order_release);
        st.reconcile_dirty = true;
        changed = true;
      }
    }
    if (changed) {
      st.cv.notify_one();
    }
  }

  bool is_window_enabled() {
    return rt().fast_window_enabled.load(std::memory_order_acquire);
  }

  void set_dual_cursor_enabled(bool enabled) {
    auto &st = rt();
    bool changed = false;
    {
      std::lock_guard lg {st.mutex};
      if (st.dual_cursor_enabled != enabled) {
        st.dual_cursor_enabled = enabled;
        st.dual_cursor.enabled = enabled;
        st.fast_dual_cursor_enabled.store(enabled, std::memory_order_release);
        st.reconcile_dirty = true;
        changed = true;
      }
    }
    if (changed) {
      st.cv.notify_one();
    }
  }

  bool is_dual_cursor_enabled() {
    return rt().fast_dual_cursor_enabled.load(std::memory_order_acquire);
  }

  void set_desk_warp_callback(desk_warp_callback_t cb) {
    std::lock_guard lg {rt().mutex};
    rt().desk_warp_cb = std::move(cb);
  }

  void notify_stream_pointer_abs(double global_x, double global_y) {
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    if (!st.session_active) {
      return;
    }
    (void) st.dual_cursor.on_stream_input(steady_now_ms(), point_t {global_x, global_y});
  }

  std::optional<point_t> notify_stream_pointer_activity() {
    auto &st = rt();
    std::lock_guard lg {st.mutex};
    if (!st.session_active) {
      return std::nullopt;
    }
    return st.dual_cursor.on_stream_input(steady_now_ms(), std::nullopt);
  }

  void set_style(style_t style) {
    auto &st = rt();
    bool changed = false;
    {
      std::lock_guard lg {st.mutex};
      if (st.desired_style != style) {
        st.desired_style = style;
        st.fast_style.store(static_cast<int>(style), std::memory_order_release);
        st.reconcile_dirty = true;
        changed = true;
      }
    }
    if (changed) {
      st.cv.notify_one();
    }
  }

  style_t get_style() {
    return static_cast<style_t>(rt().fast_style.load(std::memory_order_acquire));
  }
#else
  namespace {
    std::atomic<bool> g_enabled {true};
    std::atomic<bool> g_window_enabled {true};
    std::atomic<bool> g_dual_cursor_enabled {true};
    std::atomic<int> g_style {static_cast<int>(style_t::sun_to_moon)};
  }  // namespace

  void start() {}

  void stop() {}

  void set_target_output(std::string_view /*output_name*/) {}

  void clear_session() {}

  void set_enabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_release);
  }

  bool is_enabled() {
    return g_enabled.load(std::memory_order_acquire);
  }

  void set_window_enabled(bool enabled) {
    g_window_enabled.store(enabled, std::memory_order_release);
  }

  bool is_window_enabled() {
    return g_window_enabled.load(std::memory_order_acquire);
  }

  void set_dual_cursor_enabled(bool enabled) {
    g_dual_cursor_enabled.store(enabled, std::memory_order_release);
  }

  bool is_dual_cursor_enabled() {
    return g_dual_cursor_enabled.load(std::memory_order_acquire);
  }

  void set_desk_warp_callback(desk_warp_callback_t /*cb*/) {}

  void notify_stream_pointer_abs(double /*global_x*/, double /*global_y*/) {}

  std::optional<point_t> notify_stream_pointer_activity() {
    return std::nullopt;
  }

  void set_style(style_t style) {
    g_style.store(static_cast<int>(style), std::memory_order_release);
  }

  style_t get_style() {
    return static_cast<style_t>(g_style.load(std::memory_order_acquire));
  }
#endif
}  // namespace sunbeam::cursor_fx
