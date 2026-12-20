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
    const int win_dep_ms = std::clamp(params.window_departure_duration_ms, 200, 4000);
    const int win_arr_delay_ms = std::clamp(params.window_arrival_delay_ms, 0, 500);
    const int win_arr_ms = std::clamp(params.window_arrival_duration_ms, 200, 4000);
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
    readonly property string sunDustMistSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 256 256'><defs><radialGradient id='sdm1' cx='106' cy='116' r='96' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,244,202)' stop-opacity='0.34'/><stop offset='0.44' stop-color='rgb(242,194,96)' stop-opacity='0.18'/><stop offset='0.78' stop-color='rgb(196,136,48)' stop-opacity='0.06'/><stop offset='1' stop-color='rgb(196,136,48)' stop-opacity='0'/></radialGradient><radialGradient id='sdm2' cx='158' cy='138' r='88' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,232,164)' stop-opacity='0.28'/><stop offset='0.48' stop-color='rgb(220,164,68)' stop-opacity='0.14'/><stop offset='0.82' stop-color='rgb(148,96,32)' stop-opacity='0.04'/><stop offset='1' stop-color='rgb(148,96,32)' stop-opacity='0'/></radialGradient><radialGradient id='sdm3' cx='128' cy='154' r='68' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(112,72,22)' stop-opacity='0.22'/><stop offset='0.58' stop-color='rgb(186,128,44)' stop-opacity='0.08'/><stop offset='1' stop-color='rgb(255,238,184)' stop-opacity='0'/></radialGradient></defs><circle cx='106' cy='116' r='96' fill='url(%23sdm1)'/><circle cx='158' cy='138' r='88' fill='url(%23sdm2)'/><circle cx='128' cy='154' r='68' fill='url(%23sdm3)'/><circle cx='78' cy='96' r='1.3' fill='rgb(255,248,220)' opacity='0.72'/><circle cx='116' cy='82' r='1.8' fill='rgb(255,240,188)' opacity='0.64'/><circle cx='164' cy='92' r='1.1' fill='rgb(255,250,228)' opacity='0.78'/><circle cx='192' cy='118' r='1.6' fill='rgb(252,228,156)' opacity='0.54'/><circle cx='144' cy='124' r='2.0' fill='rgb(255,246,214)' opacity='0.66'/><circle cx='96' cy='136' r='1.0' fill='rgb(255,250,228)' opacity='0.70'/><circle cx='66' cy='148' r='1.5' fill='rgb(252,226,148)' opacity='0.48'/><circle cx='128' cy='168' r='1.2' fill='rgb(255,244,204)' opacity='0.62'/><circle cx='178' cy='164' r='1.7' fill='rgb(255,236,172)' opacity='0.58'/><circle cx='152' cy='190' r='0.9' fill='rgb(255,250,232)' opacity='0.68'/><circle cx='104' cy='182' r='1.4' fill='rgb(252,224,144)' opacity='0.46'/><circle cx='138' cy='66' r='1.0' fill='rgb(255,248,220)' opacity='0.58'/><circle cx='88' cy='118' r='0.8' fill='rgb(255,252,236)' opacity='0.74'/><circle cx='176' cy='136' r='1.2' fill='rgb(255,242,196)' opacity='0.62'/></svg>"
    readonly property string sunSilkWispSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 384 128'><defs><linearGradient id='sswv' x1='10' y1='64' x2='374' y2='64' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,238,176)' stop-opacity='0'/><stop offset='0.24' stop-color='rgb(246,204,108)' stop-opacity='0.18'/><stop offset='0.58' stop-color='rgb(232,178,78)' stop-opacity='0.14'/><stop offset='0.84' stop-color='rgb(255,244,204)' stop-opacity='0.08'/><stop offset='1' stop-color='rgb(255,248,224)' stop-opacity='0'/></linearGradient><linearGradient id='sswf1' x1='18' y1='64' x2='366' y2='64' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,246,208)' stop-opacity='0'/><stop offset='0.28' stop-color='rgb(255,238,176)' stop-opacity='0.46'/><stop offset='0.62' stop-color='rgb(242,194,92)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(255,248,224)' stop-opacity='0'/></linearGradient><linearGradient id='sswf2' x1='30' y1='64' x2='354' y2='64' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,252,236)' stop-opacity='0'/><stop offset='0.34' stop-color='rgb(255,250,224)' stop-opacity='0.78'/><stop offset='0.70' stop-color='rgb(255,230,152)' stop-opacity='0.38'/><stop offset='1' stop-color='rgb(255,250,224)' stop-opacity='0'/></linearGradient></defs><path d='M10 76 C 92 22, 198 108, 304 42 C 338 24, 358 36, 374 44' fill='none' stroke='url(%23sswv)' stroke-width='15' stroke-linecap='round'/><path d='M18 72 C 98 28, 192 98, 294 46 C 328 28, 352 40, 366 48' fill='none' stroke='url(%23sswf1)' stroke-width='4.8' stroke-linecap='round'/><path d='M28 82 C 118 46, 214 106, 316 54 C 336 44, 348 48, 358 54' fill='none' stroke='url(%23sswf1)' stroke-width='2.4' stroke-linecap='round'/><path d='M34 66 C 114 26, 206 88, 308 42 C 326 34, 342 36, 354 42' fill='none' stroke='url(%23sswf2)' stroke-width='1.3' stroke-linecap='round'/><circle cx='96' cy='48' r='1.6' fill='rgb(255,250,228)' opacity='0.76'/><circle cx='162' cy='70' r='1.2' fill='rgb(255,244,200)' opacity='0.68'/><circle cx='226' cy='82' r='1.8' fill='rgb(255,250,224)' opacity='0.74'/><circle cx='278' cy='58' r='1.1' fill='rgb(255,242,192)' opacity='0.70'/><circle cx='318' cy='40' r='1.4' fill='rgb(255,252,236)' opacity='0.64'/><circle cx='130' cy='56' r='0.9' fill='rgb(255,250,228)' opacity='0.62'/></svg>"
    readonly property string sunHaloSpeckSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><defs><radialGradient id='shs' cx='32' cy='32' r='26' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(255,252,238)' stop-opacity='0.92'/><stop offset='0.22' stop-color='rgb(255,232,158)' stop-opacity='0.42'/><stop offset='0.58' stop-color='rgb(232,176,72)' stop-opacity='0.14'/><stop offset='1' stop-color='rgb(232,176,72)' stop-opacity='0'/></radialGradient></defs><circle cx='32' cy='32' r='26' fill='url(%23shs)'/><ellipse cx='32' cy='32' rx='22' ry='2.0' fill='rgb(255,248,220)' opacity='0.24'/><circle cx='32' cy='32' r='3.5' fill='rgb(255,252,240)' opacity='0.94'/></svg>"
    readonly property string sunMoteColor: "#fff0b8"

    // Moonbeam darker shadow-purple palette
    readonly property string moonCursorGhostSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><defs><linearGradient id='mcg' x1='32' y1='32' x2='48' y2='54' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(214,206,236)' stop-opacity='0.94'/><stop offset='0.48' stop-color='rgb(122,102,174)' stop-opacity='0.88'/><stop offset='1' stop-color='rgb(58,42,96)' stop-opacity='0.84'/></linearGradient></defs><path d='M32 32 L32 51.5 L36.6 47.0 L39.9 54.0 L43.0 52.5 L39.7 45.6 L46.2 45.2 Z' fill='url(%23mcg)' stroke='rgb(10,7,18)' stroke-width='1.8' stroke-linejoin='round'/></svg>"
    readonly property string moonCursorMistSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 96 96'><defs><radialGradient id='mcm1' cx='51' cy='54' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(142,122,192)' stop-opacity='0.64'/><stop offset='0.45' stop-color='rgb(74,54,116)' stop-opacity='0.44'/><stop offset='1' stop-color='rgb(32,20,56)' stop-opacity='0'/></radialGradient><radialGradient id='mcm2' cx='55' cy='62' r='18' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(74,54,116)' stop-opacity='0.70'/><stop offset='0.52' stop-color='rgb(38,26,64)' stop-opacity='0.42'/><stop offset='1' stop-color='rgb(14,10,24)' stop-opacity='0'/></radialGradient><radialGradient id='mcm3' cx='63' cy='70' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(50,36,82)' stop-opacity='0.64'/><stop offset='0.55' stop-color='rgb(24,16,42)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(8,6,16)' stop-opacity='0'/></radialGradient><radialGradient id='mcm4' cx='58' cy='76' r='12' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(64,46,104)' stop-opacity='0.54'/><stop offset='1' stop-color='rgb(16,10,28)' stop-opacity='0'/></radialGradient></defs><circle cx='51' cy='54' r='16' fill='url(%23mcm1)'/><circle cx='55' cy='62' r='18' fill='url(%23mcm2)'/><circle cx='63' cy='70' r='16' fill='url(%23mcm3)'/><circle cx='58' cy='76' r='12' fill='url(%23mcm4)'/></svg>"
    readonly property string moonSmokePuffSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='ma' cx='52' cy='54' r='48' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(44,32,74)' stop-opacity='0.82'/><stop offset='0.40' stop-color='rgb(74,56,118)' stop-opacity='0.48'/><stop offset='0.72' stop-color='rgb(112,92,164)' stop-opacity='0.18'/><stop offset='1' stop-color='rgb(112,92,164)' stop-opacity='0'/></radialGradient><radialGradient id='mb' cx='78' cy='62' r='38' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(36,24,62)' stop-opacity='0.72'/><stop offset='0.48' stop-color='rgb(78,60,122)' stop-opacity='0.38'/><stop offset='0.80' stop-color='rgb(116,96,168)' stop-opacity='0.12'/><stop offset='1' stop-color='rgb(116,96,168)' stop-opacity='0'/></radialGradient><radialGradient id='mc' cx='60' cy='78' r='34' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(30,20,52)' stop-opacity='0.64'/><stop offset='0.55' stop-color='rgb(68,50,108)' stop-opacity='0.30'/><stop offset='1' stop-color='rgb(112,92,164)' stop-opacity='0'/></radialGradient></defs><circle cx='52' cy='54' r='48' fill='url(%23ma)'/><circle cx='78' cy='62' r='38' fill='url(%23mb)'/><circle cx='60' cy='78' r='34' fill='url(%23mc)'/></svg>"
    readonly property string moonShadowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='ms' cx='64' cy='64' r='56' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(6,4,12)' stop-opacity='0.90'/><stop offset='0.45' stop-color='rgb(22,14,38)' stop-opacity='0.56'/><stop offset='0.78' stop-color='rgb(22,14,38)' stop-opacity='0.16'/><stop offset='1' stop-color='rgb(22,14,38)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='56' fill='url(%23ms)'/></svg>"
    readonly property string moonTendrilSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><linearGradient id='mtm' x1='16' y1='102' x2='112' y2='22' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(112,92,164)' stop-opacity='0'/><stop offset='0.22' stop-color='rgb(112,92,164)' stop-opacity='0.24'/><stop offset='0.65' stop-color='rgb(84,64,132)' stop-opacity='0.14'/><stop offset='1' stop-color='rgb(84,64,132)' stop-opacity='0'/></linearGradient><linearGradient id='mtd' x1='20' y1='98' x2='106' y2='26' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(10,7,20)' stop-opacity='0'/><stop offset='0.26' stop-color='rgb(10,7,20)' stop-opacity='0.52'/><stop offset='0.68' stop-color='rgb(20,14,36)' stop-opacity='0.24'/><stop offset='1' stop-color='rgb(20,14,36)' stop-opacity='0'/></linearGradient></defs><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23mtm)' stroke-width='26' stroke-linecap='round'/><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23mtm)' stroke-width='14' stroke-linecap='round'/><path d='M18 100 C 32 74, 56 54, 80 38 C 94 30, 104 26, 108 24' fill='none' stroke='url(%23mtd)' stroke-width='7' stroke-linecap='round'/></svg>"
    readonly property string moonGlowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='mg' cx='64' cy='64' r='60' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(206,196,238)' stop-opacity='0.78'/><stop offset='0.28' stop-color='rgb(116,96,168)' stop-opacity='0.44'/><stop offset='0.64' stop-color='rgb(16,10,28)' stop-opacity='0.28'/><stop offset='1' stop-color='rgb(6,4,12)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='60' fill='url(%23mg)'/></svg>"
    readonly property string moonDustMistSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 256 256'><defs><radialGradient id='mdm1' cx='106' cy='116' r='96' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(176,162,226)' stop-opacity='0.34'/><stop offset='0.44' stop-color='rgb(104,84,158)' stop-opacity='0.20'/><stop offset='0.78' stop-color='rgb(48,34,82)' stop-opacity='0.08'/><stop offset='1' stop-color='rgb(48,34,82)' stop-opacity='0'/></radialGradient><radialGradient id='mdm2' cx='158' cy='138' r='88' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(154,136,210)' stop-opacity='0.28'/><stop offset='0.48' stop-color='rgb(82,62,132)' stop-opacity='0.16'/><stop offset='0.82' stop-color='rgb(28,18,52)' stop-opacity='0.05'/><stop offset='1' stop-color='rgb(28,18,52)' stop-opacity='0'/></radialGradient><radialGradient id='mdm3' cx='128' cy='154' r='68' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(18,12,34)' stop-opacity='0.30'/><stop offset='0.58' stop-color='rgb(72,54,118)' stop-opacity='0.10'/><stop offset='1' stop-color='rgb(192,180,234)' stop-opacity='0'/></radialGradient></defs><circle cx='106' cy='116' r='96' fill='url(%23mdm1)'/><circle cx='158' cy='138' r='88' fill='url(%23mdm2)'/><circle cx='128' cy='154' r='68' fill='url(%23mdm3)'/><circle cx='78' cy='96' r='1.3' fill='rgb(228,220,250)' opacity='0.76'/><circle cx='116' cy='82' r='1.8' fill='rgb(206,194,242)' opacity='0.66'/><circle cx='164' cy='92' r='1.1' fill='rgb(236,230,255)' opacity='0.80'/><circle cx='192' cy='118' r='1.6' fill='rgb(192,176,236)' opacity='0.56'/><circle cx='144' cy='124' r='2.0' fill='rgb(224,216,250)' opacity='0.68'/><circle cx='96' cy='136' r='1.0' fill='rgb(236,230,255)' opacity='0.72'/><circle cx='66' cy='148' r='1.5' fill='rgb(188,172,232)' opacity='0.50'/><circle cx='128' cy='168' r='1.2' fill='rgb(218,208,248)' opacity='0.64'/><circle cx='178' cy='164' r='1.7' fill='rgb(202,188,240)' opacity='0.58'/><circle cx='152' cy='190' r='0.9' fill='rgb(236,230,255)' opacity='0.70'/><circle cx='104' cy='182' r='1.4' fill='rgb(184,168,230)' opacity='0.48'/><circle cx='138' cy='66' r='1.0' fill='rgb(228,220,250)' opacity='0.60'/><circle cx='88' cy='118' r='0.8' fill='rgb(240,236,255)' opacity='0.76'/><circle cx='176' cy='136' r='1.2' fill='rgb(214,204,246)' opacity='0.64'/></svg>"
    readonly property string moonSilkWispSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 384 128'><defs><linearGradient id='mswv' x1='10' y1='64' x2='374' y2='64' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(176,162,226)' stop-opacity='0'/><stop offset='0.24' stop-color='rgb(118,96,174)' stop-opacity='0.20'/><stop offset='0.58' stop-color='rgb(74,56,124)' stop-opacity='0.16'/><stop offset='0.84' stop-color='rgb(206,196,242)' stop-opacity='0.09'/><stop offset='1' stop-color='rgb(226,218,250)' stop-opacity='0'/></linearGradient><linearGradient id='mswf1' x1='18' y1='64' x2='366' y2='64' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(214,204,244)' stop-opacity='0'/><stop offset='0.28' stop-color='rgb(188,174,234)' stop-opacity='0.48'/><stop offset='0.62' stop-color='rgb(122,100,180)' stop-opacity='0.36'/><stop offset='1' stop-color='rgb(226,218,250)' stop-opacity='0'/></linearGradient><linearGradient id='mswf2' x1='30' y1='64' x2='354' y2='64' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(240,236,255)' stop-opacity='0'/><stop offset='0.34' stop-color='rgb(232,226,255)' stop-opacity='0.78'/><stop offset='0.70' stop-color='rgb(178,162,228)' stop-opacity='0.40'/><stop offset='1' stop-color='rgb(236,230,255)' stop-opacity='0'/></linearGradient></defs><path d='M10 76 C 92 22, 198 108, 304 42 C 338 24, 358 36, 374 44' fill='none' stroke='url(%23mswv)' stroke-width='15' stroke-linecap='round'/><path d='M18 72 C 98 28, 192 98, 294 46 C 328 28, 352 40, 366 48' fill='none' stroke='url(%23mswf1)' stroke-width='4.8' stroke-linecap='round'/><path d='M28 82 C 118 46, 214 106, 316 54 C 336 44, 348 48, 358 54' fill='none' stroke='url(%23mswf1)' stroke-width='2.4' stroke-linecap='round'/><path d='M34 66 C 114 26, 206 88, 308 42 C 326 34, 342 36, 354 42' fill='none' stroke='url(%23mswf2)' stroke-width='1.3' stroke-linecap='round'/><circle cx='96' cy='48' r='1.6' fill='rgb(236,230,255)' opacity='0.78'/><circle cx='162' cy='70' r='1.2' fill='rgb(214,204,244)' opacity='0.68'/><circle cx='226' cy='82' r='1.8' fill='rgb(232,224,255)' opacity='0.74'/><circle cx='278' cy='58' r='1.1' fill='rgb(206,194,242)' opacity='0.70'/><circle cx='318' cy='40' r='1.4' fill='rgb(240,236,255)' opacity='0.66'/><circle cx='130' cy='56' r='0.9' fill='rgb(236,230,255)' opacity='0.64'/></svg>"
    readonly property string moonHaloSpeckSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><defs><radialGradient id='mhs' cx='32' cy='32' r='26' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(242,238,255)' stop-opacity='0.92'/><stop offset='0.22' stop-color='rgb(184,168,236)' stop-opacity='0.44'/><stop offset='0.58' stop-color='rgb(108,86,168)' stop-opacity='0.16'/><stop offset='1' stop-color='rgb(108,86,168)' stop-opacity='0'/></radialGradient></defs><circle cx='32' cy='32' r='26' fill='url(%23mhs)'/><ellipse cx='32' cy='32' rx='22' ry='2.0' fill='rgb(228,220,255)' opacity='0.24'/><circle cx='32' cy='32' r='3.5' fill='rgb(244,240,255)' opacity='0.94'/></svg>"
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

    function easeOutQuart(t) {
        var u = 1 - Math.max(0, Math.min(1, t));
        return 1 - u * u * u * u;
    }

    function easeInOutSine(t) {
        var x = Math.max(0, Math.min(1, t));
        return 0.5 * (1 - Math.cos(Math.PI * x));
    }

    function softFade(t, peakAt) {
        var x = Math.max(0, Math.min(1, t));
        if (x < peakAt) {
            return peakAt > 0 ? root.easeInOutSine(x / peakAt) : 1;
        }
        var rem = 1 - peakAt;
        if (rem <= 0) {
            return 0;
        }
        var u = (x - peakAt) / rem;
        return Math.pow(1 - u, 2.2);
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

        readonly property int pad: 160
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

        // Layer 1: 10 sheer dusty-mist veils blooming lazily across the window (0.00 -> 0.88).
        readonly property var veilDefs: [
            { u: 0.12, v: 0.24, s0: 360, s1: 600, drift:  76, lift: 42, jit: 0.00, end: 0.84, rot: -10, op: 0.34 },
            { u: 0.16, v: 0.68, s0: 380, s1: 640, drift:  84, lift: 36, jit: 0.03, end: 0.86, rot:   8, op: 0.30 },
            { u: 0.32, v: 0.18, s0: 340, s1: 580, drift:  96, lift: 52, jit: 0.02, end: 0.85, rot:  12, op: 0.32 },
            { u: 0.36, v: 0.56, s0: 480, s1: 820, drift: 112, lift: 44, jit: 0.01, end: 0.88, rot:  -6, op: 0.38 },
            { u: 0.38, v: 0.84, s0: 360, s1: 610, drift:  92, lift: 35, jit: 0.04, end: 0.86, rot: -12, op: 0.28 },
            { u: 0.56, v: 0.30, s0: 520, s1: 880, drift: 128, lift: 56, jit: 0.02, end: 0.88, rot:   7, op: 0.40 },
            { u: 0.60, v: 0.72, s0: 440, s1: 760, drift: 118, lift: 40, jit: 0.03, end: 0.87, rot:  -9, op: 0.34 },
            { u: 0.76, v: 0.20, s0: 360, s1: 620, drift: 142, lift: 62, jit: 0.04, end: 0.86, rot:  14, op: 0.30 },
            { u: 0.82, v: 0.54, s0: 420, s1: 720, drift: 158, lift: 48, jit: 0.01, end: 0.88, rot:  -8, op: 0.34 },
            { u: 0.88, v: 0.82, s0: 340, s1: 560, drift: 148, lift: 38, jit: 0.05, end: 0.86, rot:  11, op: 0.26 }
        ]

        // Layer 3: 18 flowy gossamer silk wisps drifting upward and gently leaning along departAngle.
        readonly property var wispDefs: [
            { u: 0.08, v: 0.14, w0: 260, w1: 480, drift:  82, lift:  86, sway:  24, ph: 0.4, jit: 0.02, dur: 0.78, tilt: -18, rotD:  18, op: 0.56 },
            { u: 0.14, v: 0.48, w0: 310, w1: 560, drift:  96, lift:  64, sway: -22, ph: 1.2, jit: 0.04, dur: 0.80, tilt:  12, rotD: -16, op: 0.60 },
            { u: 0.12, v: 0.82, w0: 240, w1: 440, drift:  74, lift:  52, sway:  20, ph: 2.1, jit: 0.06, dur: 0.76, tilt: -22, rotD:  20, op: 0.46 },
            { u: 0.24, v: 0.26, w0: 280, w1: 510, drift: 108, lift:  94, sway: -26, ph: 0.8, jit: 0.03, dur: 0.82, tilt:   8, rotD:  14, op: 0.58 },
            { u: 0.28, v: 0.66, w0: 300, w1: 540, drift: 102, lift:  58, sway:  28, ph: 3.0, jit: 0.05, dur: 0.78, tilt: -14, rotD: -22, op: 0.52 },
            { u: 0.36, v: 0.08, w0: 250, w1: 460, drift: 118, lift: 102, sway: -18, ph: 1.7, jit: 0.02, dur: 0.80, tilt:  20, rotD:  16, op: 0.48 },
            { u: 0.42, v: 0.42, w0: 320, w1: 580, drift: 126, lift:  72, sway:  26, ph: 2.6, jit: 0.04, dur: 0.82, tilt:  -6, rotD: -18, op: 0.64 },
            { u: 0.44, v: 0.78, w0: 270, w1: 490, drift: 114, lift:  48, sway: -24, ph: 0.2, jit: 0.07, dur: 0.76, tilt:  16, rotD:  22, op: 0.44 },
            { u: 0.52, v: 0.18, w0: 310, w1: 560, drift: 138, lift:  98, sway:  22, ph: 3.4, jit: 0.03, dur: 0.82, tilt: -12, rotD: -14, op: 0.60 },
            { u: 0.56, v: 0.54, w0: 300, w1: 550, drift: 146, lift:  68, sway: -28, ph: 1.0, jit: 0.05, dur: 0.80, tilt:  10, rotD:  19, op: 0.56 },
            { u: 0.58, v: 0.90, w0: 240, w1: 430, drift: 122, lift:  42, sway:  20, ph: 2.2, jit: 0.08, dur: 0.74, tilt: -18, rotD: -16, op: 0.40 },
            { u: 0.66, v: 0.32, w0: 290, w1: 520, drift: 152, lift:  84, sway: -22, ph: 0.6, jit: 0.02, dur: 0.80, tilt:  14, rotD:  20, op: 0.54 },
            { u: 0.70, v: 0.68, w0: 280, w1: 510, drift: 144, lift:  54, sway:  26, ph: 2.9, jit: 0.06, dur: 0.78, tilt: -10, rotD: -20, op: 0.50 },
            { u: 0.76, v: 0.12, w0: 260, w1: 470, drift: 162, lift: 105, sway: -20, ph: 1.5, jit: 0.04, dur: 0.80, tilt: -20, rotD:  15, op: 0.46 },
            { u: 0.80, v: 0.44, w0: 310, w1: 560, drift: 168, lift:  74, sway:  24, ph: 3.1, jit: 0.03, dur: 0.82, tilt:   9, rotD: -18, op: 0.58 },
            { u: 0.84, v: 0.78, w0: 250, w1: 460, drift: 154, lift:  46, sway: -24, ph: 0.9, jit: 0.07, dur: 0.76, tilt:  18, rotD:  22, op: 0.42 },
            { u: 0.90, v: 0.26, w0: 270, w1: 490, drift: 170, lift:  88, sway:  22, ph: 2.4, jit: 0.05, dur: 0.78, tilt: -15, rotD: -17, op: 0.48 },
            { u: 0.92, v: 0.62, w0: 245, w1: 440, drift: 164, lift:  58, sway: -20, ph: 1.8, jit: 0.06, dur: 0.76, tilt:  11, rotD:  14, op: 0.38 }
        ]

        // Layer 4: 12 shimmering bokeh light specks slowly rising and twinkling to the very end.
        readonly property var speckDefs: [
            { u: 0.10, v: 0.20, sz: 28, drift:  72, lift:  84, sway:  20, ph: 0.3, lag: 0.04, dur: 0.92 },
            { u: 0.18, v: 0.64, sz: 22, drift:  86, lift:  66, sway: -18, ph: 1.4, lag: 0.08, dur: 0.90 },
            { u: 0.28, v: 0.36, sz: 38, drift: 104, lift:  92, sway:  24, ph: 2.5, lag: 0.05, dur: 0.94 },
            { u: 0.34, v: 0.80, sz: 20, drift:  90, lift:  58, sway: -16, ph: 0.9, lag: 0.10, dur: 0.88 },
            { u: 0.46, v: 0.16, sz: 34, drift: 122, lift: 106, sway:  22, ph: 3.1, lag: 0.04, dur: 0.95 },
            { u: 0.50, v: 0.52, sz: 42, drift: 132, lift:  78, sway: -24, ph: 1.8, lag: 0.06, dur: 0.94 },
            { u: 0.56, v: 0.84, sz: 24, drift: 116, lift:  62, sway:  18, ph: 2.9, lag: 0.11, dur: 0.89 },
            { u: 0.66, v: 0.28, sz: 30, drift: 140, lift:  96, sway: -20, ph: 0.5, lag: 0.07, dur: 0.92 },
            { u: 0.72, v: 0.62, sz: 26, drift: 136, lift:  72, sway:  22, ph: 2.1, lag: 0.09, dur: 0.90 },
            { u: 0.80, v: 0.18, sz: 18, drift: 148, lift: 110, sway: -18, ph: 3.6, lag: 0.12, dur: 0.88 },
            { u: 0.86, v: 0.50, sz: 36, drift: 156, lift:  82, sway:  20, ph: 1.1, lag: 0.06, dur: 0.93 },
            { u: 0.90, v: 0.78, sz: 22, drift: 144, lift:  64, sway: -16, ph: 2.7, lag: 0.10, dur: 0.90 }
        ]

        // Layer 5: 36 fine twinkling dust motes drifting across the entire window.
        readonly property var moteDefs: [
            { u: 0.05, v: 0.12, d: 2.2, drift:  58, lift:  78, sway:  18, ph: 0.2, lag: 0.02, dur: 0.92 },
            { u: 0.09, v: 0.34, d: 3.4, drift:  66, lift:  92, sway: -22, ph: 1.1, lag: 0.06, dur: 0.90 },
            { u: 0.07, v: 0.58, d: 1.8, drift:  54, lift:  64, sway:  16, ph: 2.3, lag: 0.10, dur: 0.88 },
            { u: 0.11, v: 0.84, d: 2.8, drift:  72, lift:  52, sway: -20, ph: 0.7, lag: 0.04, dur: 0.94 },
            { u: 0.16, v: 0.20, d: 3.8, drift:  80, lift: 104, sway:  24, ph: 1.9, lag: 0.08, dur: 0.91 },
            { u: 0.19, v: 0.46, d: 1.6, drift:  74, lift:  70, sway: -15, ph: 3.2, lag: 0.03, dur: 0.95 },
            { u: 0.22, v: 0.72, d: 2.6, drift:  88, lift:  58, sway:  21, ph: 0.5, lag: 0.11, dur: 0.87 },
            { u: 0.25, v: 0.92, d: 3.0, drift:  64, lift:  48, sway: -19, ph: 2.8, lag: 0.05, dur: 0.92 },
            { u: 0.29, v: 0.10, d: 2.0, drift:  92, lift: 112, sway:  17, ph: 1.4, lag: 0.07, dur: 0.90 },
            { u: 0.31, v: 0.38, d: 3.6, drift:  98, lift:  86, sway: -23, ph: 3.0, lag: 0.02, dur: 0.96 },
            { u: 0.34, v: 0.62, d: 1.9, drift:  86, lift:  68, sway:  19, ph: 0.9, lag: 0.09, dur: 0.89 },
            { u: 0.37, v: 0.86, d: 2.5, drift:  94, lift:  54, sway: -17, ph: 2.1, lag: 0.12, dur: 0.86 },
            { u: 0.41, v: 0.24, d: 3.2, drift: 108, lift:  98, sway:  25, ph: 0.4, lag: 0.04, dur: 0.94 },
            { u: 0.43, v: 0.50, d: 1.7, drift: 102, lift:  76, sway: -16, ph: 1.7, lag: 0.08, dur: 0.91 },
            { u: 0.46, v: 0.76, d: 4.0, drift: 112, lift:  60, sway:  22, ph: 2.6, lag: 0.06, dur: 0.92 },
            { u: 0.49, v: 0.08, d: 2.4, drift: 118, lift: 116, sway: -20, ph: 3.5, lag: 0.03, dur: 0.95 },
            { u: 0.52, v: 0.34, d: 2.9, drift: 114, lift:  90, sway:  18, ph: 1.2, lag: 0.10, dur: 0.88 },
            { u: 0.54, v: 0.60, d: 1.8, drift: 122, lift:  72, sway: -21, ph: 2.4, lag: 0.05, dur: 0.93 },
            { u: 0.57, v: 0.88, d: 3.1, drift: 106, lift:  50, sway:  16, ph: 0.8, lag: 0.13, dur: 0.85 },
            { u: 0.60, v: 0.18, d: 2.1, drift: 126, lift: 106, sway: -24, ph: 1.6, lag: 0.04, dur: 0.94 },
            { u: 0.63, v: 0.44, d: 3.5, drift: 130, lift:  82, sway:  20, ph: 2.9, lag: 0.07, dur: 0.90 },
            { u: 0.65, v: 0.70, d: 2.0, drift: 120, lift:  62, sway: -18, ph: 0.3, lag: 0.11, dur: 0.88 },
            { u: 0.68, v: 0.94, d: 2.7, drift: 116, lift:  46, sway:  22, ph: 3.3, lag: 0.06, dur: 0.91 },
            { u: 0.71, v: 0.26, d: 3.9, drift: 136, lift:  96, sway: -19, ph: 1.0, lag: 0.02, dur: 0.96 },
            { u: 0.74, v: 0.52, d: 1.6, drift: 132, lift:  74, sway:  17, ph: 2.2, lag: 0.08, dur: 0.90 },
            { u: 0.77, v: 0.78, d: 2.8, drift: 128, lift:  56, sway: -23, ph: 3.7, lag: 0.05, dur: 0.93 },
            { u: 0.80, v: 0.12, d: 2.3, drift: 142, lift: 118, sway:  21, ph: 0.6, lag: 0.09, dur: 0.89 },
            { u: 0.82, v: 0.38, d: 3.3, drift: 138, lift:  88, sway: -16, ph: 1.8, lag: 0.03, dur: 0.95 },
            { u: 0.85, v: 0.64, d: 1.9, drift: 146, lift:  66, sway:  20, ph: 2.7, lag: 0.10, dur: 0.88 },
            { u: 0.88, v: 0.88, d: 2.6, drift: 134, lift:  49, sway: -22, ph: 1.3, lag: 0.07, dur: 0.91 },
            { u: 0.91, v: 0.22, d: 3.7, drift: 150, lift: 102, sway:  18, ph: 3.1, lag: 0.04, dur: 0.94 },
            { u: 0.93, v: 0.48, d: 2.0, drift: 144, lift:  76, sway: -20, ph: 0.1, lag: 0.12, dur: 0.86 },
            { u: 0.95, v: 0.74, d: 2.9, drift: 148, lift:  58, sway:  15, ph: 2.5, lag: 0.06, dur: 0.92 },
            { u: 0.27, v: 0.56, d: 2.4, drift:  90, lift:  78, sway:  26, ph: 1.5, lag: 0.05, dur: 0.93 },
            { u: 0.48, v: 0.42, d: 3.1, drift: 110, lift:  88, sway: -25, ph: 2.0, lag: 0.03, dur: 0.95 },
            { u: 0.72, v: 0.40, d: 2.2, drift: 134, lift:  90, sway:  23, ph: 3.4, lag: 0.07, dur: 0.90 }
        ]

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
            windowDepartureWindow.spanScale = Math.max(0.50, Math.min(1.40, Math.sqrt(clampedW * clampedH) / 1380));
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

        // Layer 1: 10 sheer dusty-mist veils blooming lazily across the window (0.00 -> 0.88)
        Repeater {
            model: windowDepartureWindow.veilDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowDepartureWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.14 + modelData.jit
                readonly property real span: Math.max(0.24, modelData.end - lag)
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - lag) / span))
                readonly property real e: root.easeOutQuart(lt)
                readonly property real dist: modelData.drift * e * windowDepartureWindow.spanScale
                readonly property real sz: (modelData.s0 + (modelData.s1 - modelData.s0) * e) * windowDepartureWindow.spanScale
                source: windowDepartureWindow.useSun ? root.sunDustMistSvg : root.moonDustMistSvg
                sourceSize: Qt.size(256, 256)
                smooth: true
                visible: windowDepartureWindow.progress > lag && lt < 1
                width: sz
                height: sz
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + Math.cos(windowDepartureWindow.departAngle) * dist - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + Math.sin(windowDepartureWindow.departAngle) * dist * 0.45 - modelData.lift * e - height * 0.5
                rotation: modelData.rot + windowDepartureWindow.seedB * 0.5 + (windowDepartureWindow.sweepRight ? 1 : -1) * 14 * e
                opacity: root.softFade(lt, 0.24) * modelData.op
            }
        }

        // Layer 2: Whisper-thin unraveling window halo with diagonal light sheen (0.00 -> 0.56)
        Item {
            readonly property real p: Math.max(0, Math.min(1, windowDepartureWindow.progress / 0.56))
            readonly property real e: root.easeOutQuart(p)
            readonly property real dx: Math.cos(windowDepartureWindow.departAngle) * 20 * e
            readonly property real dy: Math.sin(windowDepartureWindow.departAngle) * 10 * e - 12 * e
            visible: windowDepartureWindow.progress < 0.56
            x: windowDepartureWindow.winX + dx
            y: windowDepartureWindow.winY + dy
            width: windowDepartureWindow.winW
            height: windowDepartureWindow.winH
            scale: 1.0 + 0.016 * e
            opacity: Math.pow(1 - p, 1.9)

            // Soft 5px outer aura
            Rectangle {
                anchors.fill: parent
                anchors.margins: -3
                radius: 13
                color: "transparent"
                border.color: windowDepartureWindow.useSun ? "#f2c868" : "#9c82dc"
                border.width: 5
                opacity: 0.24
            }

            // Delicate 1.5px hairline silhouette + whisper-sheer interior breath
            Rectangle {
                anchors.fill: parent
                radius: 10
                color: windowDepartureWindow.useSun ? "#17f0be58" : "#177e62c4"
                border.color: windowDepartureWindow.useSun ? "#fff4cc" : "#dcd2fa"
                border.width: 1.5

                // Subtle top hairline shimmer
                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 2
                    height: 1.5
                    color: windowDepartureWindow.useSun ? "#68fff8dc" : "#68ece4ff"
                }

                // Diagonal light-sheen glint gliding softly across the window (0.00 -> 0.48)
                Item {
                    anchors.fill: parent
                    clip: true

                    Rectangle {
                        readonly property real sp: Math.max(0, Math.min(1, windowDepartureWindow.progress / 0.48))
                        readonly property real se: root.easeInOutSine(sp)
                        readonly property real sw: Math.max(120, parent.width * 0.26)
                        visible: windowDepartureWindow.progress < 0.48
                        width: sw
                        height: parent.height * 1.9
                        x: windowDepartureWindow.sweepRight
                            ? (-sw * 1.2 + (parent.width + sw * 2.4) * se)
                            : (parent.width + sw * 0.2 - (parent.width + sw * 2.4) * se)
                        y: -parent.height * 0.45
                        rotation: 18
                        opacity: Math.sin(sp * Math.PI) * 0.42
                        gradient: Gradient {
                            orientation: Gradient.Horizontal
                            GradientStop { position: 0.0;  color: "transparent" }
                            GradientStop { position: 0.34; color: windowDepartureWindow.useSun ? "#28ffe6a2" : "#2cb49ce8" }
                            GradientStop { position: 0.50; color: windowDepartureWindow.useSun ? "#78fff8dc" : "#74e8e0ff" }
                            GradientStop { position: 0.66; color: windowDepartureWindow.useSun ? "#28ffe6a2" : "#2cb49ce8" }
                            GradientStop { position: 1.0;  color: "transparent" }
                        }
                    }
                }
            }
        }

        // Layer 3: 18 flowy gossamer silk wisps drifting upward like incense smoke in sunlight
        Repeater {
            model: windowDepartureWindow.wispDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowDepartureWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.14 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - lag) / modelData.dur))
                readonly property real e: root.easeOutQuart(lt)
                readonly property real dist: modelData.drift * e * windowDepartureWindow.spanScale
                readonly property real w: (modelData.w0 + (modelData.w1 - modelData.w0) * e) * windowDepartureWindow.spanScale
                source: windowDepartureWindow.useSun ? root.sunSilkWispSvg : root.moonSilkWispSvg
                sourceSize: Qt.size(384, 128)
                smooth: true
                visible: windowDepartureWindow.progress > lag && lt < 1
                width: w
                height: w * 0.34
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + Math.cos(windowDepartureWindow.departAngle) * dist + Math.sin(lt * Math.PI * 1.6 + modelData.ph) * modelData.sway * windowDepartureWindow.spanScale - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + Math.sin(windowDepartureWindow.departAngle) * dist * 0.40 - modelData.lift * e + Math.cos(lt * Math.PI * 1.4 + modelData.ph) * 14 * windowDepartureWindow.spanScale - height * 0.5
                rotation: modelData.tilt + windowDepartureWindow.seedB * 0.6 + (windowDepartureWindow.sweepRight ? 6 : -6) + modelData.rotD * e
                opacity: root.softFade(lt, 0.22) * modelData.op
            }
        }

        // Layer 4: 12 shimmering bokeh light specks slowly rising and twinkling to the end
        Repeater {
            model: windowDepartureWindow.speckDefs
            delegate: Image {
                required property var modelData
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - modelData.lag) / modelData.dur))
                readonly property real e: root.easeOutQuart(lt)
                readonly property real dist: modelData.drift * e * windowDepartureWindow.spanScale
                readonly property real twinkle: 0.55 + 0.45 * Math.sin(lt * Math.PI * 3.5 + modelData.ph)
                readonly property real sz: modelData.sz * windowDepartureWindow.spanScale * (0.85 + 0.30 * Math.sin(lt * Math.PI))
                source: windowDepartureWindow.useSun ? root.sunHaloSpeckSvg : root.moonHaloSpeckSvg
                sourceSize: Qt.size(64, 64)
                smooth: true
                visible: windowDepartureWindow.progress > modelData.lag && lt < 1
                width: sz
                height: sz
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + Math.cos(windowDepartureWindow.departAngle) * dist + Math.sin(lt * Math.PI * 2.1 + modelData.ph) * modelData.sway * windowDepartureWindow.spanScale - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + Math.sin(windowDepartureWindow.departAngle) * dist * 0.35 - modelData.lift * e - height * 0.5
                opacity: root.softFade(lt, 0.18) * twinkle * 0.88
            }
        }

        // Layer 5: 36 fine twinkling dust motes lazily ascending across the whole window
        Repeater {
            model: windowDepartureWindow.moteDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - modelData.lag) / modelData.dur))
                readonly property real e: root.easeOutQuart(lt)
                readonly property real dist: modelData.drift * e * windowDepartureWindow.spanScale
                readonly property real twinkle: 0.52 + 0.48 * Math.sin(lt * Math.PI * 3.6 + modelData.ph)
                visible: windowDepartureWindow.progress > modelData.lag && lt < 1
                width: modelData.d
                height: modelData.d
                radius: modelData.d * 0.5
                color: windowDepartureWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + Math.cos(windowDepartureWindow.departAngle) * dist + Math.sin(lt * Math.PI * 2.2 + modelData.ph) * modelData.sway * windowDepartureWindow.spanScale - width * 0.5
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + Math.sin(windowDepartureWindow.departAngle) * dist * 0.35 - modelData.lift * e - height * 0.5
                opacity: root.softFade(lt, 0.20) * twinkle * 0.84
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

        readonly property int pad: 160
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

        // Layer 1: 10 sheer gathering dusty-mist veils drifting gently inward (0.00 -> 0.86).
        readonly property var veilDefs: [
            { u: 0.12, v: 0.24, s0: 620, s1: 360, r0: 110, jit: 0.00, dur: 0.72, rot: -10, op: 0.34 },
            { u: 0.16, v: 0.68, s0: 640, s1: 380, r0: 124, jit: 0.03, dur: 0.74, rot:   8, op: 0.30 },
            { u: 0.32, v: 0.18, s0: 590, s1: 340, r0: 138, jit: 0.02, dur: 0.72, rot:  12, op: 0.32 },
            { u: 0.36, v: 0.56, s0: 800, s1: 460, r0: 146, jit: 0.01, dur: 0.76, rot:  -6, op: 0.38 },
            { u: 0.38, v: 0.84, s0: 600, s1: 360, r0: 132, jit: 0.04, dur: 0.74, rot: -12, op: 0.28 },
            { u: 0.56, v: 0.30, s0: 860, s1: 490, r0: 162, jit: 0.02, dur: 0.76, rot:   7, op: 0.40 },
            { u: 0.60, v: 0.72, s0: 740, s1: 430, r0: 154, jit: 0.03, dur: 0.74, rot:  -9, op: 0.34 },
            { u: 0.76, v: 0.20, s0: 610, s1: 350, r0: 174, jit: 0.04, dur: 0.72, rot:  14, op: 0.30 },
            { u: 0.82, v: 0.54, s0: 700, s1: 400, r0: 186, jit: 0.01, dur: 0.74, rot:  -8, op: 0.34 },
            { u: 0.88, v: 0.82, s0: 560, s1: 320, r0: 176, jit: 0.05, dur: 0.72, rot:  11, op: 0.26 }
        ]

        // Layer 2a: 12 flowy gathering silk wisps curling softly inward (0.00 -> 0.72).
        readonly property var gatherWispDefs: [
            { u: 0.08, v: 0.16, w0: 500, w1: 240, r0: 156, cross: -48, ph: 0.3, jit: 0.01, dur: 0.64, tilt: -18, curl:  22, op: 0.56 },
            { u: 0.14, v: 0.54, w0: 540, w1: 260, r0: 172, cross:  26, ph: 1.4, jit: 0.03, dur: 0.66, tilt:  12, curl: -18, op: 0.60 },
            { u: 0.16, v: 0.86, w0: 460, w1: 220, r0: 138, cross:  52, ph: 2.2, jit: 0.04, dur: 0.62, tilt: -14, curl:  20, op: 0.48 },
            { u: 0.30, v: 0.22, w0: 520, w1: 250, r0: 186, cross: -56, ph: 0.9, jit: 0.02, dur: 0.66, tilt:   9, curl: -22, op: 0.58 },
            { u: 0.34, v: 0.68, w0: 510, w1: 245, r0: 178, cross:  38, ph: 2.8, jit: 0.05, dur: 0.64, tilt: -16, curl:  16, op: 0.52 },
            { u: 0.46, v: 0.10, w0: 480, w1: 230, r0: 196, cross: -60, ph: 1.7, jit: 0.02, dur: 0.66, tilt:  20, curl: -20, op: 0.50 },
            { u: 0.50, v: 0.46, w0: 580, w1: 280, r0: 210, cross: -14, ph: 3.1, jit: 0.00, dur: 0.68, tilt:  -8, curl:  18, op: 0.64 },
            { u: 0.56, v: 0.82, w0: 490, w1: 235, r0: 192, cross:  48, ph: 0.5, jit: 0.04, dur: 0.64, tilt:  14, curl: -18, op: 0.48 },
            { u: 0.68, v: 0.28, w0: 520, w1: 250, r0: 224, cross: -42, ph: 2.4, jit: 0.03, dur: 0.66, tilt: -12, curl:  22, op: 0.56 },
            { u: 0.74, v: 0.64, w0: 500, w1: 240, r0: 218, cross:  34, ph: 1.1, jit: 0.05, dur: 0.64, tilt:  16, curl: -16, op: 0.52 },
            { u: 0.84, v: 0.18, w0: 470, w1: 225, r0: 236, cross: -46, ph: 2.9, jit: 0.04, dur: 0.64, tilt: -20, curl:  20, op: 0.48 },
            { u: 0.88, v: 0.58, w0: 510, w1: 245, r0: 232, cross:  28, ph: 0.7, jit: 0.02, dur: 0.66, tilt:  11, curl: -18, op: 0.54 }
        ]

        // Layer 2b: 6 lingering afterglow wisps gently peeling upward off the materialized frame (0.32 -> 0.98).
        readonly property var lingerWispDefs: [
            { u: 0.16, v: 0.20, w0: 260, w1: 480, dx: -38, lift: 76, sway:  22, ph: 0.6, lag: 0.32, dur: 0.64, tilt: -14, rotD:  16, op: 0.46 },
            { u: 0.36, v: 0.74, w0: 280, w1: 500, dx:  28, lift: 64, sway: -20, ph: 1.9, lag: 0.36, dur: 0.62, tilt:  12, rotD: -18, op: 0.44 },
            { u: 0.50, v: 0.30, w0: 300, w1: 540, dx:  22, lift: 84, sway:  24, ph: 2.7, lag: 0.34, dur: 0.64, tilt:  -8, rotD:  14, op: 0.50 },
            { u: 0.64, v: 0.62, w0: 270, w1: 490, dx: -26, lift: 58, sway: -18, ph: 1.2, lag: 0.38, dur: 0.60, tilt:  16, rotD: -16, op: 0.42 },
            { u: 0.80, v: 0.22, w0: 260, w1: 470, dx:  40, lift: 78, sway:  20, ph: 3.1, lag: 0.35, dur: 0.63, tilt: -18, rotD:  18, op: 0.44 },
            { u: 0.86, v: 0.78, w0: 240, w1: 440, dx:  30, lift: 52, sway: -16, ph: 0.3, lag: 0.40, dur: 0.58, tilt:  10, rotD: -14, op: 0.38 }
        ]

        // Layer 3: 4 delicate corner bokeh glints blooming as the hairline frame locks in.
        readonly property var cornerDefs: [
            { u: 0.0, v: 0.0, sz0: 56, sz1: 108 },
            { u: 1.0, v: 0.0, sz0: 60, sz1: 110 },
            { u: 0.0, v: 1.0, sz0: 58, sz1: 104 },
            { u: 1.0, v: 1.0, sz0: 62, sz1: 110 }
        ]

        // Layer 4: 12 shimmering bokeh dust glints gathering then floating slowly upward to 1.00.
        readonly property var speckDefs: [
            { u: 0.10, v: 0.20, sz: 28, r0: 140, lift: 56, sway:  18, ph: 0.3, lag: 0.04, dur: 0.90 },
            { u: 0.18, v: 0.64, sz: 22, r0: 152, lift: 48, sway: -16, ph: 1.4, lag: 0.08, dur: 0.88 },
            { u: 0.28, v: 0.36, sz: 38, r0: 164, lift: 64, sway:  22, ph: 2.5, lag: 0.05, dur: 0.93 },
            { u: 0.34, v: 0.80, sz: 20, r0: 148, lift: 44, sway: -15, ph: 0.9, lag: 0.10, dur: 0.86 },
            { u: 0.46, v: 0.16, sz: 34, r0: 176, lift: 70, sway:  20, ph: 3.1, lag: 0.04, dur: 0.94 },
            { u: 0.50, v: 0.52, sz: 42, r0: 184, lift: 58, sway: -22, ph: 1.8, lag: 0.06, dur: 0.92 },
            { u: 0.56, v: 0.84, sz: 24, r0: 170, lift: 46, sway:  16, ph: 2.9, lag: 0.11, dur: 0.87 },
            { u: 0.66, v: 0.28, sz: 30, r0: 192, lift: 66, sway: -18, ph: 0.5, lag: 0.07, dur: 0.91 },
            { u: 0.72, v: 0.62, sz: 26, r0: 188, lift: 52, sway:  20, ph: 2.1, lag: 0.09, dur: 0.89 },
            { u: 0.80, v: 0.18, sz: 18, r0: 204, lift: 72, sway: -16, ph: 3.6, lag: 0.12, dur: 0.86 },
            { u: 0.86, v: 0.50, sz: 36, r0: 210, lift: 60, sway:  18, ph: 1.1, lag: 0.06, dur: 0.92 },
            { u: 0.90, v: 0.78, sz: 22, r0: 198, lift: 48, sway: -15, ph: 2.7, lag: 0.10, dur: 0.88 }
        ]

        // Layer 5a: 22 gathering fine dust motes spiraling softly inward (0.02 -> 0.78).
        readonly property var gatherMoteDefs: [
            { u: 0.06, v: 0.14, d: 2.2, r0: 146, cross: -36, ph: 0.2, lag: 0.02, dur: 0.70 },
            { u: 0.10, v: 0.42, d: 3.4, r0: 162, cross:  28, ph: 1.1, lag: 0.04, dur: 0.68 },
            { u: 0.08, v: 0.74, d: 1.8, r0: 138, cross:  42, ph: 2.3, lag: 0.06, dur: 0.66 },
            { u: 0.18, v: 0.24, d: 3.8, r0: 174, cross: -44, ph: 0.7, lag: 0.03, dur: 0.72 },
            { u: 0.22, v: 0.58, d: 1.6, r0: 158, cross:  22, ph: 1.9, lag: 0.05, dur: 0.68 },
            { u: 0.24, v: 0.88, d: 2.6, r0: 150, cross:  48, ph: 3.2, lag: 0.07, dur: 0.66 },
            { u: 0.32, v: 0.12, d: 3.0, r0: 186, cross: -50, ph: 0.5, lag: 0.02, dur: 0.72 },
            { u: 0.36, v: 0.46, d: 2.0, r0: 178, cross: -18, ph: 2.8, lag: 0.04, dur: 0.70 },
            { u: 0.38, v: 0.78, d: 3.6, r0: 168, cross:  36, ph: 1.4, lag: 0.08, dur: 0.66 },
            { u: 0.46, v: 0.28, d: 1.9, r0: 196, cross: -34, ph: 3.0, lag: 0.03, dur: 0.72 },
            { u: 0.48, v: 0.62, d: 2.5, r0: 188, cross:  26, ph: 0.9, lag: 0.05, dur: 0.70 },
            { u: 0.52, v: 0.92, d: 3.2, r0: 176, cross:  44, ph: 2.1, lag: 0.09, dur: 0.65 },
            { u: 0.58, v: 0.16, d: 1.7, r0: 208, cross: -46, ph: 0.4, lag: 0.02, dur: 0.74 },
            { u: 0.60, v: 0.50, d: 4.0, r0: 202, cross:  14, ph: 1.7, lag: 0.06, dur: 0.70 },
            { u: 0.64, v: 0.80, d: 2.4, r0: 190, cross:  38, ph: 2.6, lag: 0.07, dur: 0.68 },
            { u: 0.70, v: 0.24, d: 2.9, r0: 218, cross: -40, ph: 3.5, lag: 0.04, dur: 0.72 },
            { u: 0.74, v: 0.56, d: 1.8, r0: 212, cross:  24, ph: 1.2, lag: 0.05, dur: 0.68 },
            { u: 0.78, v: 0.86, d: 3.1, r0: 198, cross:  42, ph: 2.4, lag: 0.08, dur: 0.66 },
            { u: 0.84, v: 0.18, d: 2.1, r0: 228, cross: -36, ph: 0.8, lag: 0.03, dur: 0.72 },
            { u: 0.88, v: 0.44, d: 3.5, r0: 222, cross: -16, ph: 1.6, lag: 0.06, dur: 0.68 },
            { u: 0.90, v: 0.70, d: 2.0, r0: 214, cross:  32, ph: 2.9, lag: 0.07, dur: 0.66 },
            { u: 0.94, v: 0.30, d: 2.7, r0: 234, cross: -28, ph: 0.3, lag: 0.04, dur: 0.70 }
        ]

        // Layer 5b: 14 lingering afterglow dust motes floating lazily upward to 1.00.
        readonly property var lingerMoteDefs: [
            { u: 0.12, v: 0.22, d: 2.4, dx: -24, lift: 76, sway:  18, ph: 0.4, lag: 0.28, dur: 0.70 },
            { u: 0.18, v: 0.66, d: 3.2, dx:  18, lift: 62, sway: -20, ph: 1.5, lag: 0.32, dur: 0.66 },
            { u: 0.28, v: 0.38, d: 1.8, dx: -16, lift: 84, sway:  16, ph: 2.6, lag: 0.30, dur: 0.68 },
            { u: 0.34, v: 0.82, d: 2.8, dx:  22, lift: 56, sway: -18, ph: 0.9, lag: 0.34, dur: 0.64 },
            { u: 0.42, v: 0.16, d: 3.6, dx:  14, lift: 90, sway:  22, ph: 3.1, lag: 0.29, dur: 0.69 },
            { u: 0.48, v: 0.54, d: 2.0, dx: -20, lift: 70, sway: -17, ph: 1.8, lag: 0.33, dur: 0.66 },
            { u: 0.54, v: 0.86, d: 2.6, dx:  24, lift: 52, sway:  19, ph: 2.9, lag: 0.36, dur: 0.62 },
            { u: 0.60, v: 0.28, d: 3.4, dx: -18, lift: 82, sway: -21, ph: 0.6, lag: 0.31, dur: 0.67 },
            { u: 0.66, v: 0.64, d: 1.7, dx:  26, lift: 60, sway:  16, ph: 2.2, lag: 0.35, dur: 0.64 },
            { u: 0.72, v: 0.18, d: 2.9, dx:  16, lift: 88, sway: -19, ph: 3.4, lag: 0.28, dur: 0.70 },
            { u: 0.78, v: 0.48, d: 2.2, dx: -22, lift: 72, sway:  20, ph: 1.1, lag: 0.34, dur: 0.65 },
            { u: 0.84, v: 0.76, d: 3.8, dx:  20, lift: 54, sway: -16, ph: 2.7, lag: 0.37, dur: 0.62 },
            { u: 0.90, v: 0.32, d: 2.5, dx:  28, lift: 78, sway:  18, ph: 0.2, lag: 0.32, dur: 0.66 },
            { u: 0.50, v: 0.10, d: 3.0, dx: -12, lift: 94, sway:  22, ph: 1.9, lag: 0.30, dur: 0.68 }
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
            windowArrivalWindow.spanScale = Math.max(0.50, Math.min(1.40, Math.sqrt(clampedW * clampedH) / 1380));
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

        // Layer 1: 10 sheer gathering dusty-mist veils drifting gently inward (0.00 -> 0.86)
        Repeater {
            model: windowArrivalWindow.veilDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowArrivalWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.10 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - lag) / modelData.dur))
                readonly property real pull: root.easeOutQuart(lt)
                readonly property real rem: 1 - pull
                readonly property real dist: modelData.r0 * rem * windowArrivalWindow.spanScale
                readonly property real sz: (modelData.s0 + (modelData.s1 - modelData.s0) * pull) * windowArrivalWindow.spanScale
                source: windowArrivalWindow.useSun ? root.sunDustMistSvg : root.moonDustMistSvg
                sourceSize: Qt.size(256, 256)
                smooth: true
                visible: windowArrivalWindow.progress > lag && lt < 1
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + Math.cos(windowArrivalWindow.approachAngle) * dist - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + Math.sin(windowArrivalWindow.approachAngle) * dist * 0.45 - height * 0.5
                rotation: modelData.rot + windowArrivalWindow.seedB * 0.4 + (windowArrivalWindow.sweepRight ? -1 : 1) * 12 * rem
                opacity: root.softFade(lt, 0.26) * modelData.op
            }
        }

        // Layer 2a: 12 flowy gathering silk wisps curling softly inward (0.00 -> 0.72)
        Repeater {
            model: windowArrivalWindow.gatherWispDefs
            delegate: Image {
                required property var modelData
                readonly property real wavePos: windowArrivalWindow.sweepRight ? modelData.u : (1 - modelData.u)
                readonly property real lag: wavePos * 0.10 + modelData.jit
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - lag) / modelData.dur))
                readonly property real pull: root.easeOutQuart(lt)
                readonly property real rem: 1 - pull
                readonly property real fwd: modelData.r0 * rem * windowArrivalWindow.spanScale
                readonly property real lat: modelData.cross * rem * windowArrivalWindow.spanScale
                readonly property real c: Math.cos(windowArrivalWindow.approachAngle)
                readonly property real s: Math.sin(windowArrivalWindow.approachAngle)
                readonly property real w: (modelData.w0 + (modelData.w1 - modelData.w0) * pull) * windowArrivalWindow.spanScale
                source: windowArrivalWindow.useSun ? root.sunSilkWispSvg : root.moonSilkWispSvg
                sourceSize: Qt.size(384, 128)
                smooth: true
                visible: windowArrivalWindow.progress > lag && lt < 1
                width: w
                height: w * 0.34
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + c * fwd - s * lat + Math.sin(lt * Math.PI * 1.4 + modelData.ph) * 16 * rem * windowArrivalWindow.spanScale - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + s * fwd * 0.45 + c * lat - height * 0.5
                rotation: modelData.tilt + windowArrivalWindow.seedB * 0.5 + modelData.curl * rem
                opacity: root.softFade(lt, 0.24) * modelData.op
            }
        }

        // Layer 2b: 6 lingering afterglow wisps peeling upward off the materialized frame (0.32 -> 0.98)
        Repeater {
            model: windowArrivalWindow.lingerWispDefs
            delegate: Image {
                required property var modelData
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / modelData.dur))
                readonly property real e: root.easeOutQuart(lt)
                readonly property real w: (modelData.w0 + (modelData.w1 - modelData.w0) * e) * windowArrivalWindow.spanScale
                source: windowArrivalWindow.useSun ? root.sunSilkWispSvg : root.moonSilkWispSvg
                sourceSize: Qt.size(384, 128)
                smooth: true
                visible: windowArrivalWindow.progress > modelData.lag && lt < 1
                width: w
                height: w * 0.34
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + modelData.dx * e * windowArrivalWindow.spanScale + Math.sin(lt * Math.PI * 1.6 + modelData.ph) * modelData.sway * windowArrivalWindow.spanScale - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v - modelData.lift * e - height * 0.5
                rotation: modelData.tilt + windowArrivalWindow.seedB * 0.5 + modelData.rotD * e
                opacity: root.softFade(lt, 0.22) * modelData.op
            }
        }

        // Layer 3a: Ethereal hairline rim crystallization + diagonal light sheen (0.22 -> 0.88)
        Item {
            readonly property real p: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.22) / 0.66))
            readonly property real settle: root.easeOutQuart(Math.min(1, p / 0.52))
            visible: windowArrivalWindow.progress >= 0.22 && windowArrivalWindow.progress < 0.88
            x: windowArrivalWindow.winX
            y: windowArrivalWindow.winY
            width: windowArrivalWindow.winW
            height: windowArrivalWindow.winH
            scale: 1.018 - 0.018 * settle
            opacity: root.softFade(p, 0.26)

            // Soft 5px outer aura
            Rectangle {
                anchors.fill: parent
                anchors.margins: -3
                radius: 13
                color: "transparent"
                border.color: windowArrivalWindow.useSun ? "#f2c868" : "#9c82dc"
                border.width: 5
                opacity: 0.24
            }

            // Crisp 1.5px luminous hairline border + whisper-soft interior
            Rectangle {
                anchors.fill: parent
                radius: 10
                color: windowArrivalWindow.useSun ? "#14f0be58" : "#147e62c4"
                border.color: windowArrivalWindow.useSun ? "#fff4cc" : "#dcd2fa"
                border.width: 1.5

                // Subtle top hairline shimmer
                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 2
                    height: 1.5
                    color: windowArrivalWindow.useSun ? "#68fff8dc" : "#68ece4ff"
                }

                // Gentle diagonal light sheen gliding across the settled frame (0.26 -> 0.74)
                Item {
                    anchors.fill: parent
                    clip: true

                    Rectangle {
                        readonly property real sp: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.26) / 0.48))
                        readonly property real se: root.easeInOutSine(sp)
                        readonly property real sw: Math.max(120, parent.width * 0.26)
                        visible: windowArrivalWindow.progress >= 0.26 && windowArrivalWindow.progress < 0.74
                        width: sw
                        height: parent.height * 1.9
                        x: windowArrivalWindow.sweepRight
                            ? (-sw * 1.2 + (parent.width + sw * 2.4) * se)
                            : (parent.width + sw * 0.2 - (parent.width + sw * 2.4) * se)
                        y: -parent.height * 0.45
                        rotation: 18
                        opacity: Math.sin(sp * Math.PI) * 0.44
                        gradient: Gradient {
                            orientation: Gradient.Horizontal
                            GradientStop { position: 0.0;  color: "transparent" }
                            GradientStop { position: 0.34; color: windowArrivalWindow.useSun ? "#28ffe6a2" : "#2cb49ce8" }
                            GradientStop { position: 0.50; color: windowArrivalWindow.useSun ? "#78fff8dc" : "#74e8e0ff" }
                            GradientStop { position: 0.66; color: windowArrivalWindow.useSun ? "#28ffe6a2" : "#2cb49ce8" }
                            GradientStop { position: 1.0;  color: "transparent" }
                        }
                    }
                }
            }
        }

        // Layer 3b: 4 delicate corner bokeh glints (0.34 -> 0.84)
        Repeater {
            model: windowArrivalWindow.cornerDefs
            delegate: Image {
                required property var modelData
                readonly property real pt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.34) / 0.50))
                readonly property real sz: (modelData.sz0 + (modelData.sz1 - modelData.sz0) * root.easeOutQuart(pt)) * windowArrivalWindow.spanScale
                source: windowArrivalWindow.useSun ? root.sunHaloSpeckSvg : root.moonHaloSpeckSvg
                sourceSize: Qt.size(64, 64)
                smooth: true
                visible: windowArrivalWindow.progress >= 0.34 && windowArrivalWindow.progress <= 0.84
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v - height * 0.5
                opacity: root.softFade(pt, 0.28) * 0.82
            }
        }

        // Layer 4: 12 shimmering bokeh dust glints gathering gently then floating slowly upward
        Repeater {
            model: windowArrivalWindow.speckDefs
            delegate: Image {
                required property var modelData
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / modelData.dur))
                readonly property real gather: root.easeOutQuart(Math.min(1, lt / 0.52))
                readonly property real floatT: Math.max(0, (lt - 0.34) / 0.66)
                readonly property real floatE: root.easeOutQuart(floatT)
                readonly property real rem: 1 - gather
                readonly property real twinkle: 0.54 + 0.46 * Math.sin(lt * Math.PI * 3.6 + modelData.ph)
                readonly property real sz: modelData.sz * windowArrivalWindow.spanScale * (0.86 + 0.28 * Math.sin(lt * Math.PI))
                source: windowArrivalWindow.useSun ? root.sunHaloSpeckSvg : root.moonHaloSpeckSvg
                sourceSize: Qt.size(64, 64)
                smooth: true
                visible: windowArrivalWindow.progress > modelData.lag && lt < 1
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + Math.cos(windowArrivalWindow.approachAngle) * modelData.r0 * rem * windowArrivalWindow.spanScale + Math.sin(lt * Math.PI * 2.2 + modelData.ph) * modelData.sway * windowArrivalWindow.spanScale - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + Math.sin(windowArrivalWindow.approachAngle) * modelData.r0 * 0.35 * rem * windowArrivalWindow.spanScale - modelData.lift * floatE - height * 0.5
                opacity: root.softFade(lt, 0.22) * twinkle * 0.88
            }
        }

        // Layer 5a: 22 gathering fine dust motes spiraling softly inward (0.02 -> 0.78)
        Repeater {
            model: windowArrivalWindow.gatherMoteDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / modelData.dur))
                readonly property real pull: root.easeOutQuart(lt)
                readonly property real rem: 1 - pull
                readonly property real fwd: modelData.r0 * rem * windowArrivalWindow.spanScale
                readonly property real lat: modelData.cross * rem * windowArrivalWindow.spanScale
                readonly property real c: Math.cos(windowArrivalWindow.approachAngle)
                readonly property real s: Math.sin(windowArrivalWindow.approachAngle)
                readonly property real twinkle: 0.52 + 0.48 * Math.sin(lt * Math.PI * 3.4 + modelData.ph)
                visible: windowArrivalWindow.progress > modelData.lag && lt < 1
                width: modelData.d
                height: modelData.d
                radius: modelData.d * 0.5
                color: windowArrivalWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + c * fwd - s * lat + Math.sin(lt * Math.PI * 2.0 + modelData.ph) * 14 * rem * windowArrivalWindow.spanScale - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + s * fwd * 0.45 + c * lat - height * 0.5
                opacity: root.softFade(lt, 0.24) * twinkle * 0.86
            }
        }

        // Layer 5b: 14 lingering afterglow dust motes floating lazily upward to 1.00
        Repeater {
            model: windowArrivalWindow.lingerMoteDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / modelData.dur))
                readonly property real e: root.easeOutQuart(lt)
                readonly property real twinkle: 0.50 + 0.50 * Math.sin(lt * Math.PI * 3.6 + modelData.ph)
                visible: windowArrivalWindow.progress > modelData.lag && lt < 1
                width: modelData.d
                height: modelData.d
                radius: modelData.d * 0.5
                color: windowArrivalWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + modelData.dx * e * windowArrivalWindow.spanScale + Math.sin(lt * Math.PI * 2.2 + modelData.ph) * modelData.sway * windowArrivalWindow.spanScale - width * 0.5
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v - modelData.lift * e - height * 0.5
                opacity: root.softFade(lt, 0.20) * twinkle * 0.82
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
