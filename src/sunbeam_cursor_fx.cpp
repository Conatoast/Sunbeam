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

  bool should_trigger_teleport_fx(const transition_sample_t &sample) {
    if (sample.target_output.empty() || sample.prev_screen.empty()) {
      return false;
    }
    if (sample.prev_screen == sample.target_output) {
      return false;
    }
    if (sample.curr_screen != sample.target_output) {
      return false;
    }
    if (sample.ms_since_last_trigger < EDGE_COOLDOWN_MS) {
      return false;
    }

    const double step_dist = std::hypot(
      sample.curr_pos.x - sample.prev_pos.x,
      sample.curr_pos.y - sample.prev_pos.y
    );
    const double outer_dist = distance_point_to_rect(sample.prev_pos, sample.target_rect);
    const double inner_dist = distance_inside_rect_edge(sample.curr_pos, sample.target_rect);

    const bool active_motion = sample.dt_since_prev_move_ms > 0.0 &&
                               sample.dt_since_prev_move_ms <= CONTINUOUS_MOVE_DT_MS;
    const bool is_edge_crossing = active_motion &&
                                  outer_dist <= EDGE_OUTER_MARGIN_PX &&
                                  inner_dist <= EDGE_INNER_MARGIN_PX &&
                                  step_dist <= EDGE_MAX_STEP_PX;

    return !is_edge_crossing;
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
    readonly property string sunMoteColor: "#fff0b8"

    // Moonbeam darker shadow-purple palette
    readonly property string moonCursorGhostSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'><defs><linearGradient id='mcg' x1='32' y1='32' x2='48' y2='54' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(214,206,236)' stop-opacity='0.94'/><stop offset='0.48' stop-color='rgb(122,102,174)' stop-opacity='0.88'/><stop offset='1' stop-color='rgb(58,42,96)' stop-opacity='0.84'/></linearGradient></defs><path d='M32 32 L32 51.5 L36.6 47.0 L39.9 54.0 L43.0 52.5 L39.7 45.6 L46.2 45.2 Z' fill='url(%23mcg)' stroke='rgb(10,7,18)' stroke-width='1.8' stroke-linejoin='round'/></svg>"
    readonly property string moonCursorMistSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 96 96'><defs><radialGradient id='mcm1' cx='51' cy='54' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(142,122,192)' stop-opacity='0.64'/><stop offset='0.45' stop-color='rgb(74,54,116)' stop-opacity='0.44'/><stop offset='1' stop-color='rgb(32,20,56)' stop-opacity='0'/></radialGradient><radialGradient id='mcm2' cx='55' cy='62' r='18' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(74,54,116)' stop-opacity='0.70'/><stop offset='0.52' stop-color='rgb(38,26,64)' stop-opacity='0.42'/><stop offset='1' stop-color='rgb(14,10,24)' stop-opacity='0'/></radialGradient><radialGradient id='mcm3' cx='63' cy='70' r='16' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(50,36,82)' stop-opacity='0.64'/><stop offset='0.55' stop-color='rgb(24,16,42)' stop-opacity='0.34'/><stop offset='1' stop-color='rgb(8,6,16)' stop-opacity='0'/></radialGradient><radialGradient id='mcm4' cx='58' cy='76' r='12' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(64,46,104)' stop-opacity='0.54'/><stop offset='1' stop-color='rgb(16,10,28)' stop-opacity='0'/></radialGradient></defs><circle cx='51' cy='54' r='16' fill='url(%23mcm1)'/><circle cx='55' cy='62' r='18' fill='url(%23mcm2)'/><circle cx='63' cy='70' r='16' fill='url(%23mcm3)'/><circle cx='58' cy='76' r='12' fill='url(%23mcm4)'/></svg>"
    readonly property string moonSmokePuffSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='ma' cx='52' cy='54' r='48' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(44,32,74)' stop-opacity='0.82'/><stop offset='0.40' stop-color='rgb(74,56,118)' stop-opacity='0.48'/><stop offset='0.72' stop-color='rgb(112,92,164)' stop-opacity='0.18'/><stop offset='1' stop-color='rgb(112,92,164)' stop-opacity='0'/></radialGradient><radialGradient id='mb' cx='78' cy='62' r='38' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(36,24,62)' stop-opacity='0.72'/><stop offset='0.48' stop-color='rgb(78,60,122)' stop-opacity='0.38'/><stop offset='0.80' stop-color='rgb(116,96,168)' stop-opacity='0.12'/><stop offset='1' stop-color='rgb(116,96,168)' stop-opacity='0'/></radialGradient><radialGradient id='mc' cx='60' cy='78' r='34' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(30,20,52)' stop-opacity='0.64'/><stop offset='0.55' stop-color='rgb(68,50,108)' stop-opacity='0.30'/><stop offset='1' stop-color='rgb(112,92,164)' stop-opacity='0'/></radialGradient></defs><circle cx='52' cy='54' r='48' fill='url(%23ma)'/><circle cx='78' cy='62' r='38' fill='url(%23mb)'/><circle cx='60' cy='78' r='34' fill='url(%23mc)'/></svg>"
    readonly property string moonShadowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='ms' cx='64' cy='64' r='56' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(6,4,12)' stop-opacity='0.90'/><stop offset='0.45' stop-color='rgb(22,14,38)' stop-opacity='0.56'/><stop offset='0.78' stop-color='rgb(22,14,38)' stop-opacity='0.16'/><stop offset='1' stop-color='rgb(22,14,38)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='56' fill='url(%23ms)'/></svg>"
    readonly property string moonTendrilSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><linearGradient id='mtm' x1='16' y1='102' x2='112' y2='22' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(112,92,164)' stop-opacity='0'/><stop offset='0.22' stop-color='rgb(112,92,164)' stop-opacity='0.24'/><stop offset='0.65' stop-color='rgb(84,64,132)' stop-opacity='0.14'/><stop offset='1' stop-color='rgb(84,64,132)' stop-opacity='0'/></linearGradient><linearGradient id='mtd' x1='20' y1='98' x2='106' y2='26' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(10,7,20)' stop-opacity='0'/><stop offset='0.26' stop-color='rgb(10,7,20)' stop-opacity='0.52'/><stop offset='0.68' stop-color='rgb(20,14,36)' stop-opacity='0.24'/><stop offset='1' stop-color='rgb(20,14,36)' stop-opacity='0'/></linearGradient></defs><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23mtm)' stroke-width='26' stroke-linecap='round'/><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23mtm)' stroke-width='14' stroke-linecap='round'/><path d='M18 100 C 32 74, 56 54, 80 38 C 94 30, 104 26, 108 24' fill='none' stroke='url(%23mtd)' stroke-width='7' stroke-linecap='round'/></svg>"
    readonly property string moonGlowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='mg' cx='64' cy='64' r='60' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(206,196,238)' stop-opacity='0.78'/><stop offset='0.28' stop-color='rgb(116,96,168)' stop-opacity='0.44'/><stop offset='0.64' stop-color='rgb(16,10,28)' stop-opacity='0.28'/><stop offset='1' stop-color='rgb(6,4,12)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='60' fill='url(%23mg)'/></svg>"
    readonly property string moonMoteColor: "#c8bce8"

    property point lastPos: Qt.point(0, 0)
    property string lastScreenName: ""
    property real lastMoveMs: 0
    property real lastTriggerMs: -10000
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
            windowDepartureWindow.trigger(prevRect, depUseSun);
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

    function shouldTriggerTeleport(prevScreen, currScreen, prevPos, currPos, targetRect, dtMoveMs, dtTriggerMs) {
        if (root.targetOutput === "" || prevScreen === "") {
            return false;
        }
        if (prevScreen === root.targetOutput || currScreen !== root.targetOutput) {
            return false;
        }
        if (dtTriggerMs < root.cooldownMs) {
            return false;
        }
        var dx = currPos.x - prevPos.x;
        var dy = currPos.y - prevPos.y;
        var stepDist = Math.sqrt(dx * dx + dy * dy);
        var outerDist = root.distancePointToRect(prevPos.x, prevPos.y, targetRect);
        var innerDist = root.distanceInsideRectEdge(currPos.x, currPos.y, targetRect);
        var activeMotion = dtMoveMs > 0 && dtMoveMs <= 90;
        var isEdgeCrossing = activeMotion && outerDist <= 56 && innerDist <= 64 && stepDist <= 110;
        return !isEdgeCrossing;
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
        readonly property bool useSun: root.fxStyle === "sun_to_moon"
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

        function trigger(px, py) {
            departureSeq.stop();
            departureWindow.progress = 0;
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
        readonly property bool useSun: root.fxStyle === "moon_to_sun"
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

        function trigger(px, py, incomingAngle) {
            arrivalSeq.stop();
            arrivalWindow.progress = 0;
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
        width: 400
        height: 300
        visible: false

        readonly property int pad: 96
        property real progress: 0
        property real winX: pad
        property real winY: pad
        property real winW: 200
        property real winH: 100
        property real sizeScale: 1.0
        property real driftDir: 1.0
        property real seedA: 0
        property real seedB: 0
        property bool useSun: true
        property bool loggedFrame: false

        readonly property var quadDefs: [
            { u: 0.25, v: 0.28, s0: 150, s1: 270, lift: 22, lag: 0.02, end: 0.80, op: 0.50 },
            { u: 0.75, v: 0.28, s0: 140, s1: 260, lift: 26, lag: 0.05, end: 0.78, op: 0.46 },
            { u: 0.30, v: 0.74, s0: 160, s1: 290, lift: 20, lag: 0.03, end: 0.82, op: 0.52 },
            { u: 0.72, v: 0.72, s0: 145, s1: 265, lift: 24, lag: 0.07, end: 0.79, op: 0.44 }
        ]

        readonly property var puffDefs: [
            // Corners
            { u: 0.02, v: 0.04, a: -2.42, d: 72, r0: 68, r1: 186, lift: 36, lag: 0.00, end: 0.94, tw:  0.34, op: 0.78 },
            { u: 0.98, v: 0.04, a: -0.72, d: 78, r0: 74, r1: 196, lift: 42, lag: 0.02, end: 0.96, tw: -0.32, op: 0.80 },
            { u: 0.02, v: 0.96, a:  2.38, d: 68, r0: 66, r1: 178, lift: 28, lag: 0.04, end: 0.92, tw: -0.28, op: 0.74 },
            { u: 0.98, v: 0.96, a:  0.76, d: 74, r0: 72, r1: 188, lift: 26, lag: 0.03, end: 0.95, tw:  0.36, op: 0.76 },
            // Top edge
            { u: 0.28, v: 0.02, a: -1.78, d: 66, r0: 64, r1: 176, lift: 46, lag: 0.02, end: 0.90, tw:  0.26, op: 0.72 },
            { u: 0.56, v: 0.00, a: -1.48, d: 82, r0: 76, r1: 204, lift: 52, lag: 0.01, end: 0.98, tw: -0.24, op: 0.82 },
            { u: 0.80, v: 0.03, a: -1.16, d: 62, r0: 60, r1: 168, lift: 44, lag: 0.06, end: 0.88, tw:  0.40, op: 0.68 },
            // Right edge
            { u: 1.00, v: 0.34, a: -0.22, d: 70, r0: 68, r1: 182, lift: 24, lag: 0.05, end: 0.91, tw: -0.34, op: 0.74 },
            { u: 0.99, v: 0.68, a:  0.28, d: 64, r0: 62, r1: 170, lift: 20, lag: 0.08, end: 0.87, tw:  0.30, op: 0.68 },
            // Bottom edge
            { u: 0.26, v: 1.00, a:  1.72, d: 58, r0: 66, r1: 174, lift: 22, lag: 0.07, end: 0.89, tw:  0.22, op: 0.70 },
            { u: 0.54, v: 0.98, a:  1.38, d: 68, r0: 78, r1: 198, lift: 24, lag: 0.04, end: 0.93, tw: -0.20, op: 0.78 },
            { u: 0.78, v: 1.00, a:  1.06, d: 60, r0: 62, r1: 164, lift: 18, lag: 0.11, end: 0.90, tw:  0.38, op: 0.66 },
            // Left edge
            { u: 0.00, v: 0.36, a: -2.92, d: 74, r0: 66, r1: 180, lift: 28, lag: 0.06, end: 0.92, tw:  0.32, op: 0.74 },
            { u: 0.01, v: 0.66, a:  2.76, d: 62, r0: 60, r1: 168, lift: 22, lag: 0.10, end: 0.86, tw: -0.36, op: 0.66 },
            // Interior body
            { u: 0.36, v: 0.44, a: -1.32, d: 34, r0: 96, r1: 236, lift: 32, lag: 0.01, end: 0.84, tw: -0.16, op: 0.78 },
            { u: 0.66, v: 0.56, a: -0.58, d: 38, r0: 92, r1: 226, lift: 28, lag: 0.05, end: 0.86, tw:  0.18, op: 0.76 }
        ]

        readonly property var tendrilDefs: [
            { u: 0.04, v: 0.08, a: -2.25, d0: 14, d1: 72, s0: 64, s1: 184, lift: 34, lag: 0.03, end: 0.94, rotOff:  28, curl:  0.54, op: 0.74 },
            { u: 0.96, v: 0.10, a: -0.82, d0: 16, d1: 76, s0: 68, s1: 192, lift: 36, lag: 0.06, end: 0.96, rotOff: 112, curl: -0.50, op: 0.72 },
            { u: 0.50, v: 0.02, a: -1.55, d0: 18, d1: 82, s0: 70, s1: 196, lift: 44, lag: 0.09, end: 0.98, rotOff: 214, curl:  0.46, op: 0.66 },
            { u: 0.02, v: 0.88, a:  2.55, d0: 14, d1: 68, s0: 60, s1: 172, lift: 24, lag: 0.10, end: 0.90, rotOff:  74, curl: -0.48, op: 0.64 },
            { u: 0.98, v: 0.86, a:  0.58, d0: 14, d1: 70, s0: 62, s1: 176, lift: 24, lag: 0.12, end: 0.92, rotOff: 268, curl:  0.52, op: 0.62 },
            { u: 0.52, v: 0.98, a:  1.42, d0: 16, d1: 64, s0: 58, s1: 166, lift: 20, lag: 0.14, end: 0.88, rotOff: 162, curl: -0.42, op: 0.58 }
        ]

        readonly property var moteDefs: [
            { u: 0.08, v: 0.06, dx: -34, dy: -66, lag: 0.02, end: 0.90, d: 5.0, sway:  9 },
            { u: 0.34, v: 0.02, dx: -16, dy: -74, lag: 0.06, end: 0.94, d: 4.0, sway: -8 },
            { u: 0.68, v: 0.04, dx:  24, dy: -68, lag: 0.04, end: 0.88, d: 4.5, sway:  7 },
            { u: 0.94, v: 0.12, dx:  38, dy: -56, lag: 0.08, end: 0.96, d: 4.2, sway: -9 },
            { u: 0.02, v: 0.48, dx: -44, dy: -50, lag: 0.10, end: 0.92, d: 3.8, sway:  8 },
            { u: 0.98, v: 0.52, dx:  42, dy: -46, lag: 0.12, end: 0.90, d: 4.4, sway: -7 },
            { u: 0.14, v: 0.94, dx: -28, dy: -58, lag: 0.09, end: 0.86, d: 4.0, sway:  6 },
            { u: 0.46, v: 0.96, dx:  12, dy: -70, lag: 0.14, end: 0.98, d: 4.8, sway: -8 },
            { u: 0.84, v: 0.92, dx:  32, dy: -52, lag: 0.11, end: 0.92, d: 3.6, sway:  9 },
            { u: 0.50, v: 0.50, dx: -10, dy: -82, lag: 0.05, end: 0.95, d: 4.6, sway: -6 }
        ]

        function stopAnimation() {
            windowDepartureSeq.stop();
            windowDepartureWindow.visible = false;
        }

        function trigger(rect, depUseSun) {
            if (!rect) {
                return;
            }
            windowDepartureSeq.stop();
            var clampedW = Math.max(32, Math.min(3200 - pad * 2, rect.width));
            var clampedH = Math.max(32, Math.min(2000 - pad * 2, rect.height));
            windowDepartureWindow.winX = pad;
            windowDepartureWindow.winY = pad;
            windowDepartureWindow.winW = clampedW;
            windowDepartureWindow.winH = clampedH;
            windowDepartureWindow.sizeScale = Math.max(0.75, Math.min(1.65, Math.sqrt(clampedW * clampedH) / 650));
            windowDepartureWindow.useSun = !!depUseSun;
            windowDepartureWindow.driftDir = (Math.random() < 0.5 ? -1 : 1) * (0.55 + Math.random() * 0.75);
            windowDepartureWindow.seedA = (Math.random() - 0.5) * 0.30;
            windowDepartureWindow.seedB = (Math.random() - 0.5) * 0.26;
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

        // 1. 4 soft shadow-core washes across interior quadrants (0.02 -> 0.82)
        Repeater {
            model: windowDepartureWindow.quadDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real t: Math.max(0, Math.min(1, (windowDepartureWindow.progress - modelData.lag) / span))
                readonly property real e: root.easeOutCubic(t)
                readonly property real sz: (modelData.s0 + (modelData.s1 - modelData.s0) * e) * windowDepartureWindow.sizeScale
                source: windowDepartureWindow.useSun ? root.sunShadowCoreSvg : root.moonShadowCoreSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowDepartureWindow.progress > modelData.lag && windowDepartureWindow.progress < modelData.end
                width: sz
                height: sz
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + windowDepartureWindow.driftDir * 14 * e - width / 2
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v - modelData.lift * e - height / 2
                opacity: root.smoothFade(t, 0.16) * modelData.op
            }
        }

        // 2. 16 asymmetric billowing smoke puffs around edges, corners, and body
        Repeater {
            model: windowDepartureWindow.puffDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - modelData.lag) / span))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real ang: modelData.a + windowDepartureWindow.seedA + modelData.tw * e
                readonly property real dist: modelData.d * e * windowDepartureWindow.sizeScale
                readonly property real sz: (modelData.r0 + (modelData.r1 - modelData.r0) * e) * windowDepartureWindow.sizeScale
                source: windowDepartureWindow.useSun ? root.sunSmokePuffSvg : root.moonSmokePuffSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowDepartureWindow.progress > modelData.lag && windowDepartureWindow.progress < modelData.end
                width: sz
                height: sz
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + Math.cos(ang) * dist + windowDepartureWindow.driftDir * 16 * e - width / 2
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + Math.sin(ang) * dist - modelData.lift * e - height / 2
                rotation: (modelData.a + windowDepartureWindow.seedB + modelData.tw * e * 1.4) * 57.2958
                opacity: root.smoothFade(lt, 0.16) * modelData.op
            }
        }

        // 3. 6 staggered curling mist tendrils off corners and edges
        Repeater {
            model: windowDepartureWindow.tendrilDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - modelData.lag) / span))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real ang: modelData.a + windowDepartureWindow.seedA * 0.8 + modelData.curl * e
                readonly property real dist: (modelData.d0 + (modelData.d1 - modelData.d0) * e) * windowDepartureWindow.sizeScale
                readonly property real sz: (modelData.s0 + (modelData.s1 - modelData.s0) * e) * windowDepartureWindow.sizeScale
                source: windowDepartureWindow.useSun ? root.sunTendrilSvg : root.moonTendrilSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowDepartureWindow.progress > modelData.lag && windowDepartureWindow.progress < modelData.end
                width: sz
                height: sz
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + Math.cos(ang) * dist + windowDepartureWindow.driftDir * 12 * e - width / 2
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + Math.sin(ang) * dist - modelData.lift * e - height / 2
                rotation: modelData.rotOff + modelData.curl * e * 52 + windowDepartureWindow.seedB * 40
                opacity: root.smoothFade(lt, 0.22) * modelData.op
            }
        }

        // 4. 10 scattered ghostly motes drifting upward along the window outline
        Repeater {
            model: windowDepartureWindow.moteDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real mt: Math.max(0, Math.min(1, (windowDepartureWindow.progress - modelData.lag) / span))
                readonly property real me: root.easeOutCubic(mt)
                visible: windowDepartureWindow.progress > modelData.lag && windowDepartureWindow.progress < modelData.end
                width: modelData.d
                height: modelData.d
                radius: modelData.d / 2
                color: windowDepartureWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: windowDepartureWindow.winX + windowDepartureWindow.winW * modelData.u + modelData.dx * me + windowDepartureWindow.driftDir * 10 * me + Math.sin(mt * Math.PI * 2) * modelData.sway - width / 2
                y: windowDepartureWindow.winY + windowDepartureWindow.winH * modelData.v + modelData.dy * me - height / 2
                opacity: root.smoothFade(mt, 0.22) * 0.80
            }
        }

        // 5. Spectral dissolving window silhouette lifting slightly (0.00 -> 0.34)
        Rectangle {
            readonly property real p: Math.max(0, Math.min(1, windowDepartureWindow.progress / 0.34))
            readonly property real e: root.easeOutCubic(p)
            visible: windowDepartureWindow.progress < 0.34
            x: windowDepartureWindow.winX
            y: windowDepartureWindow.winY - 10 * e
            width: windowDepartureWindow.winW
            height: windowDepartureWindow.winH
            radius: 10
            scale: 1.0 + 0.03 * e
            color: windowDepartureWindow.useSun ? "#28e8aa38" : "#2e6b4fa8"
            border.color: windowDepartureWindow.useSun ? "#ffeaa0" : "#c8bce8"
            border.width: 2.5
            opacity: (1 - Math.pow(p, 1.35)) * 0.90

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 2
                height: Math.min(30, Math.max(12, parent.height * 0.12))
                radius: 8
                color: windowDepartureWindow.useSun ? "#40ffeaa0" : "#40c8bce8"
            }
        }
    }

    property QuickWindow.Window windowArrivalOverlay: QuickWindow.Window {
        id: windowArrivalWindow
        flags: Qt.ToolTip | Qt.BypassWindowManagerHint | Qt.FramelessWindowHint | Qt.WindowTransparentForInput
        color: "transparent"
        width: 400
        height: 300
        visible: false

        readonly property int pad: 96
        property real progress: 0
        property real winX: pad
        property real winY: pad
        property real winW: 200
        property real winH: 100
        property real sizeScale: 1.0
        property real approachAngle: Math.PI
        property real seedA: 0
        property real seedB: 0
        property bool useSun: false
        property bool loggedFrame: false

        readonly property var quadDefs: [
            { u: 0.25, v: 0.28, s0: 270, s1: 120, lag: 0.04, end: 0.74, op: 0.50 },
            { u: 0.75, v: 0.28, s0: 260, s1: 115, lag: 0.06, end: 0.76, op: 0.46 },
            { u: 0.30, v: 0.74, s0: 285, s1: 125, lag: 0.05, end: 0.75, op: 0.52 },
            { u: 0.72, v: 0.72, s0: 265, s1: 118, lag: 0.08, end: 0.76, op: 0.44 }
        ]

        readonly property var puffDefs: [
            // Corners
            { u: 0.02, v: 0.04, aOff: -0.22, r0: 96, s0: 186, s1: 58, lag: 0.00, end: 0.60, curl:  0.42, op: 0.78 },
            { u: 0.98, v: 0.04, aOff:  0.34, r0: 92, s0: 180, s1: 56, lag: 0.02, end: 0.58, curl: -0.36, op: 0.80 },
            { u: 0.02, v: 0.96, aOff: -0.92, r0: 88, s0: 174, s1: 52, lag: 0.04, end: 0.62, curl:  0.50, op: 0.74 },
            { u: 0.98, v: 0.96, aOff:  0.96, r0: 90, s0: 178, s1: 54, lag: 0.03, end: 0.61, curl: -0.46, op: 0.76 },
            // Top edge
            { u: 0.28, v: 0.02, aOff: -0.58, r0: 82, s0: 168, s1: 50, lag: 0.05, end: 0.60, curl:  0.34, op: 0.72 },
            { u: 0.56, v: 0.00, aOff:  0.08, r0: 98, s0: 196, s1: 60, lag: 0.01, end: 0.56, curl: -0.28, op: 0.82 },
            { u: 0.80, v: 0.03, aOff:  0.54, r0: 80, s0: 162, s1: 48, lag: 0.07, end: 0.63, curl:  0.40, op: 0.68 },
            // Right edge
            { u: 1.00, v: 0.34, aOff:  0.18, r0: 86, s0: 176, s1: 52, lag: 0.06, end: 0.62, curl: -0.38, op: 0.74 },
            { u: 0.99, v: 0.68, aOff:  0.72, r0: 78, s0: 164, s1: 48, lag: 0.09, end: 0.64, curl:  0.44, op: 0.68 },
            // Bottom edge
            { u: 0.26, v: 1.00, aOff: -1.42, r0: 80, s0: 168, s1: 50, lag: 0.08, end: 0.61, curl:  0.32, op: 0.70 },
            { u: 0.54, v: 0.98, aOff:  1.48, r0: 90, s0: 188, s1: 58, lag: 0.04, end: 0.59, curl: -0.26, op: 0.78 },
            { u: 0.78, v: 1.00, aOff:  1.88, r0: 76, s0: 158, s1: 46, lag: 0.11, end: 0.64, curl:  0.48, op: 0.64 },
            // Left edge
            { u: 0.00, v: 0.36, aOff: -0.44, r0: 88, s0: 174, s1: 52, lag: 0.06, end: 0.60, curl:  0.36, op: 0.74 },
            { u: 0.01, v: 0.66, aOff: -1.86, r0: 78, s0: 162, s1: 48, lag: 0.10, end: 0.63, curl: -0.42, op: 0.66 },
            // Interior body
            { u: 0.36, v: 0.44, aOff:  0.04, r0: 66, s0: 224, s1: 78, lag: 0.03, end: 0.58, curl: -0.20, op: 0.78 },
            { u: 0.66, v: 0.56, aOff: -0.14, r0: 62, s0: 214, s1: 74, lag: 0.07, end: 0.62, curl:  0.22, op: 0.74 }
        ]

        readonly property var tendrilDefs: [
            { u: 0.04, v: 0.08, aOff: -0.35, r0: 82, r1: 10, s0: 176, s1: 56, lag: 0.00, end: 0.60, curl:  0.64, rotOff:  24, op: 0.74 },
            { u: 0.96, v: 0.10, aOff:  0.88, r0: 76, r1:  9, s0: 168, s1: 52, lag: 0.05, end: 0.64, curl: -0.58, rotOff: 146, op: 0.68 },
            { u: 0.50, v: 0.02, aOff: -1.12, r0: 72, r1:  8, s0: 160, s1: 48, lag: 0.08, end: 0.66, curl:  0.52, rotOff: 262, op: 0.62 },
            { u: 0.02, v: 0.88, aOff: -2.05, r0: 74, r1: 10, s0: 162, s1: 50, lag: 0.09, end: 0.62, curl: -0.54, rotOff:  88, op: 0.60 },
            { u: 0.98, v: 0.86, aOff:  1.65, r0: 70, r1:  8, s0: 156, s1: 48, lag: 0.11, end: 0.65, curl:  0.50, rotOff: 198, op: 0.58 },
            { u: 0.52, v: 0.98, aOff:  0.24, r0: 68, r1:  9, s0: 150, s1: 46, lag: 0.13, end: 0.66, curl: -0.46, rotOff: 312, op: 0.54 }
        ]

        readonly property var moteDefs: [
            { u: 0.08, v: 0.06, aOff: -0.18, r0: 88, lag: 0.04, end: 0.60, curl:  0.45, d: 4.8 },
            { u: 0.34, v: 0.02, aOff:  0.52, r0: 76, lag: 0.08, end: 0.62, curl: -0.38, d: 4.0 },
            { u: 0.68, v: 0.04, aOff: -1.24, r0: 72, lag: 0.10, end: 0.64, curl:  0.52, d: 4.4 },
            { u: 0.94, v: 0.12, aOff:  1.78, r0: 68, lag: 0.12, end: 0.63, curl: -0.44, d: 3.8 },
            { u: 0.02, v: 0.48, aOff:  0.14, r0: 82, lag: 0.06, end: 0.58, curl:  0.30, d: 4.2 },
            { u: 0.98, v: 0.52, aOff: -0.76, r0: 78, lag: 0.09, end: 0.65, curl: -0.36, d: 4.0 },
            { u: 0.14, v: 0.94, aOff:  1.16, r0: 70, lag: 0.11, end: 0.62, curl:  0.42, d: 4.4 },
            { u: 0.46, v: 0.96, aOff: -2.14, r0: 74, lag: 0.13, end: 0.66, curl: -0.48, d: 3.6 },
            { u: 0.84, v: 0.92, aOff:  0.64, r0: 66, lag: 0.07, end: 0.61, curl:  0.34, d: 4.2 },
            { u: 0.50, v: 0.50, aOff: -0.32, r0: 84, lag: 0.05, end: 0.64, curl: -0.28, d: 4.6 }
        ]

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
            windowArrivalWindow.winX = pad;
            windowArrivalWindow.winY = pad;
            windowArrivalWindow.winW = clampedW;
            windowArrivalWindow.winH = clampedH;
            windowArrivalWindow.sizeScale = Math.max(0.75, Math.min(1.65, Math.sqrt(clampedW * clampedH) / 650));
            windowArrivalWindow.useSun = !!arrUseSun;
            windowArrivalWindow.approachAngle = (typeof incomingAngle === "number" && !isNaN(incomingAngle)) ? incomingAngle : Math.PI;
            windowArrivalWindow.seedA = (Math.random() - 0.5) * 0.28;
            windowArrivalWindow.seedB = (Math.random() - 0.5) * 0.24;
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

        // 1. 4 soft shadow-core pools condensing into the window quadrants (0.04 -> 0.76)
        Repeater {
            model: windowArrivalWindow.quadDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real gt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / span))
                readonly property real e: root.easeInOutCubic(gt)
                readonly property real sz: (modelData.s0 + (modelData.s1 - modelData.s0) * e) * windowArrivalWindow.sizeScale
                source: windowArrivalWindow.useSun ? root.sunShadowCoreSvg : root.moonShadowCoreSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowArrivalWindow.progress > modelData.lag && windowArrivalWindow.progress < modelData.end
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + Math.cos(windowArrivalWindow.approachAngle) * 18 * (1 - e) - width / 2
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + Math.sin(windowArrivalWindow.approachAngle) * 18 * (1 - e) - height / 2
                opacity: Math.sin(gt * Math.PI) * modelData.op
            }
        }

        // 2. 16 asymmetric inward-sweeping smoke puffs biased toward approachAngle
        Repeater {
            model: windowArrivalWindow.puffDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / span))
                readonly property real pull: root.easeInOutCubic(lt)
                readonly property real ang: windowArrivalWindow.approachAngle + modelData.aOff + windowArrivalWindow.seedA + (1 - pull) * modelData.curl
                readonly property real r: modelData.r0 * (1 - pull) * windowArrivalWindow.sizeScale
                readonly property real sz: (modelData.s0 + (modelData.s1 - modelData.s0) * pull) * windowArrivalWindow.sizeScale
                readonly property real alphaIn: Math.min(1, lt * 3.0)
                readonly property real alphaOut: lt > 0.74 ? (1 - lt) / 0.26 : 1
                source: windowArrivalWindow.useSun ? root.sunSmokePuffSvg : root.moonSmokePuffSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowArrivalWindow.progress > modelData.lag && windowArrivalWindow.progress < modelData.end
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + Math.cos(ang) * r - width / 2
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + Math.sin(ang) * r - height / 2
                rotation: (ang + pull * 0.9 + windowArrivalWindow.seedB) * 57.2958
                opacity: alphaIn * alphaOut * modelData.op
            }
        }

        // 3. 6 inward-curling mist tendrils pulling toward the window edges
        Repeater {
            model: windowArrivalWindow.tendrilDefs
            delegate: Image {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real lt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / span))
                readonly property real tIn: root.easeInOutCubic(lt)
                readonly property real ang: windowArrivalWindow.approachAngle + modelData.aOff + windowArrivalWindow.seedA * 0.7 + (1 - tIn) * modelData.curl
                readonly property real dist: (modelData.r0 + (modelData.r1 - modelData.r0) * tIn) * windowArrivalWindow.sizeScale
                readonly property real sz: (modelData.s0 + (modelData.s1 - modelData.s0) * tIn) * windowArrivalWindow.sizeScale
                source: windowArrivalWindow.useSun ? root.sunTendrilSvg : root.moonTendrilSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowArrivalWindow.progress > modelData.lag && windowArrivalWindow.progress < modelData.end
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + Math.cos(ang) * dist - width / 2
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + Math.sin(ang) * dist - height / 2
                rotation: modelData.rotOff + (ang - windowArrivalWindow.approachAngle) * 57.2958
                opacity: Math.sin(lt * Math.PI) * modelData.op
            }
        }

        // 4. 10 ghostly motes accelerating inward to the window outline (0.04 -> 0.66)
        Repeater {
            model: windowArrivalWindow.moteDefs
            delegate: Rectangle {
                required property var modelData
                readonly property real span: modelData.end - modelData.lag
                readonly property real mot: Math.max(0, Math.min(1, (windowArrivalWindow.progress - modelData.lag) / span))
                readonly property real mPull: root.easeInCubic(mot)
                readonly property real ma: windowArrivalWindow.approachAngle + modelData.aOff + windowArrivalWindow.seedB + (1 - mPull) * modelData.curl
                readonly property real mr: modelData.r0 * (1 - mPull) * windowArrivalWindow.sizeScale
                visible: windowArrivalWindow.progress > modelData.lag && windowArrivalWindow.progress < modelData.end
                width: modelData.d
                height: modelData.d
                radius: modelData.d / 2
                color: windowArrivalWindow.useSun ? root.sunMoteColor : root.moonMoteColor
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u + Math.cos(ma) * mr - width / 2
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v + Math.sin(ma) * mr - height / 2
                opacity: Math.sin(mot * Math.PI) * 0.80
            }
        }

        // 5. 4 subtle corner glimmers blooming briefly (0.46 -> 0.86)
        Repeater {
            model: windowArrivalWindow.cornerDefs
            delegate: Image {
                required property var modelData
                readonly property real pt: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.46) / 0.40))
                readonly property real sz: (34 + 68 * root.easeOutCubic(pt)) * windowArrivalWindow.sizeScale
                source: windowArrivalWindow.useSun ? root.sunGlowCoreSvg : root.moonGlowCoreSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: windowArrivalWindow.progress >= 0.46 && windowArrivalWindow.progress <= 0.86
                width: sz
                height: sz
                x: windowArrivalWindow.winX + windowArrivalWindow.winW * modelData.u - width / 2
                y: windowArrivalWindow.winY + windowArrivalWindow.winH * modelData.v - height / 2
                opacity: Math.sin(pt * Math.PI) * 0.62
            }
        }

        // 6. Spectral coalescing window frame tightening onto settled geometry (0.42 -> 1.00)
        Rectangle {
            readonly property real ct: Math.max(0, Math.min(1, (windowArrivalWindow.progress - 0.42) / 0.58))
            readonly property real settle: root.easeOutCubic(Math.min(1, ct / 0.45))
            readonly property real fadeIn: root.easeOutCubic(Math.min(1, ct / 0.40))
            readonly property real fadeOut: ct > 0.46 ? Math.pow(1 - (ct - 0.46) / 0.54, 1.45) : 1
            visible: windowArrivalWindow.progress >= 0.42 && ct < 1
            x: windowArrivalWindow.winX
            y: windowArrivalWindow.winY
            width: windowArrivalWindow.winW
            height: windowArrivalWindow.winH
            radius: 10
            scale: 1.035 - 0.035 * settle
            color: windowArrivalWindow.useSun ? "#24e8aa38" : "#2a6b4fa8"
            border.color: windowArrivalWindow.useSun ? "#ffeaa0" : "#c8bce8"
            border.width: 2.5
            opacity: fadeIn * fadeOut * 0.92

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 2
                height: Math.min(30, Math.max(12, parent.height * 0.12))
                radius: 8
                color: windowArrivalWindow.useSun ? "#38ffeaa0" : "#38c8bce8"
            }
        }
    }

    property Connections workspaceConnections: Connections {
        target: Workspace
        function onCursorPosChanged() {
            if (!root.cursorEnabled) {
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

            var targetRect = null;
            if (screenName === root.targetOutput && screen && screen.geometry) {
                targetRect = screen.geometry;
            }

            var dtMoveMs = root.lastMoveMs > 0 ? (nowMs - root.lastMoveMs) : 0;
            var dtTriggerMs = nowMs - root.lastTriggerMs;

            if (root.shouldTriggerTeleport(
                    root.lastScreenName,
                    screenName,
                    root.lastPos,
                    pos,
                    targetRect,
                    dtMoveMs,
                    dtTriggerMs)) {
                root.lastTriggerMs = nowMs;
                console.info(
                    "Sunbeam cursor FX: teleport",
                    root.lastScreenName,
                    "->",
                    screenName,
                    Math.round(root.lastPos.x) + "," + Math.round(root.lastPos.y),
                    "=>",
                    Math.round(pos.x) + "," + Math.round(pos.y)
                );
                var approachAngle = Math.atan2(root.lastPos.y - pos.y, root.lastPos.x - pos.x);
                departureWindow.trigger(root.lastPos.x, root.lastPos.y);
                arrivalWindow.trigger(pos.x, pos.y, approachAngle);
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

    struct runtime_state_t {
      std::mutex mutex;
      std::condition_variable cv;
      std::thread worker;

      bool running = false;
      bool stop_requested = false;
      bool reconcile_dirty = false;
      bool enabled = true;
      bool window_enabled = true;
      bool session_active = false;
      std::string desired_output;
      style_t desired_style = style_t::sun_to_moon;

      std::atomic<bool> fast_enabled {true};
      std::atomic<bool> fast_window_enabled {true};
      std::atomic<int> fast_style {static_cast<int>(style_t::sun_to_moon)};

      // Worker-owned KWin/GDBus state
      GDBusConnection *dbus_conn = nullptr;
      bool dbus_warned = false;
      int loaded_script_id = -1;
      std::string loaded_output;
      style_t loaded_style = style_t::sun_to_moon;
      bool loaded_cursor_enabled = true;
      bool loaded_window_enabled = true;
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

    void load_for_output(
      runtime_state_t &st,
      const std::string &output,
      style_t style,
      bool cursor_enabled,
      bool window_enabled
    ) {
      GDBusConnection *conn = ensure_dbus_conn(st);
      if (!conn) {
        return;
      }

      unload_current(st);
      // Clear any stale instance left behind by a previous process.
      kwin_unload_script(conn);

      qml_script_params_t params;
      params.target_output = output;
      params.style = style;
      params.cursor_enabled = cursor_enabled;
      params.window_enabled = window_enabled;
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
      BOOST_LOG(info) << "Sunbeam cursor FX: loaded KWin declarative script for output ["
                      << output << "] style [" << style_to_string(style)
                      << "] cursor [" << (cursor_enabled ? "ON" : "OFF")
                      << "] window [" << (window_enabled ? "ON" : "OFF")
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
          want_active = !want_stop && (want_cursor_enabled || want_window_enabled) && st.session_active && !st.desired_output.empty();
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
          st.loaded_window_enabled != want_window_enabled
        ) {
          load_for_output(st, want_output, want_style, want_cursor_enabled, want_window_enabled);
        }
      }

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
    st.reconcile_dirty = (st.enabled || st.window_enabled) && st.session_active && !st.desired_output.empty();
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

  void set_style(style_t style) {
    g_style.store(static_cast<int>(style), std::memory_order_release);
  }

  style_t get_style() {
    return static_cast<style_t>(g_style.load(std::memory_order_acquire));
  }
#endif
}  // namespace sunbeam::cursor_fx
