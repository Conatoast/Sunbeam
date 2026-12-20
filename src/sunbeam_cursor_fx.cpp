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

  std::string generate_kwin_qml_script(const qml_script_params_t &params) {
    const int overlay_size = std::clamp(params.overlay_size_px, 96, 512);
    const int dep_ms = std::clamp(params.departure_duration_ms, 150, 2500);
    const int arr_delay_ms = std::clamp(params.arrival_delay_ms, 0, 500);
    const int arr_ms = std::clamp(params.arrival_duration_ms, 150, 2500);
    const int cooldown_ms = std::clamp(params.cooldown_ms, 50, 2000);

    static constexpr const char *tmpl = R"QML(
import QtQuick
import QtQuick.Window as QuickWindow
import org.kde.kwin

QtObject {
    id: root

    readonly property string targetOutput: __TARGET_OUTPUT__
    readonly property int overlaySize: __OVERLAY_SIZE__
    readonly property int departureDurationMs: __DEPARTURE_MS__
    readonly property int arrivalDelayMs: __ARRIVAL_DELAY_MS__
    readonly property int arrivalDurationMs: __ARRIVAL_MS__
    readonly property int cooldownMs: __COOLDOWN_MS__

    // Pure GPU scene-graph sprites using inline SVG data URIs ('%23' encodes '#' for url(#id)).
    // All gradients fall off monotonically to 0 opacity so there are no hard rings or blade edges.
    readonly property string smokePuffSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='a' cx='52' cy='54' r='48' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(68,54,104)' stop-opacity='0.78'/><stop offset='0.40' stop-color='rgb(96,80,144)' stop-opacity='0.46'/><stop offset='0.72' stop-color='rgb(138,124,196)' stop-opacity='0.18'/><stop offset='1' stop-color='rgb(148,134,202)' stop-opacity='0'/></radialGradient><radialGradient id='b' cx='78' cy='62' r='38' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(56,44,92)' stop-opacity='0.64'/><stop offset='0.48' stop-color='rgb(112,96,160)' stop-opacity='0.34'/><stop offset='0.80' stop-color='rgb(148,134,202)' stop-opacity='0.12'/><stop offset='1' stop-color='rgb(148,134,202)' stop-opacity='0'/></radialGradient><radialGradient id='c' cx='60' cy='78' r='34' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(48,36,80)' stop-opacity='0.58'/><stop offset='0.55' stop-color='rgb(104,88,152)' stop-opacity='0.26'/><stop offset='1' stop-color='rgb(148,134,202)' stop-opacity='0'/></radialGradient></defs><circle cx='52' cy='54' r='48' fill='url(%23a)'/><circle cx='78' cy='62' r='38' fill='url(%23b)'/><circle cx='60' cy='78' r='34' fill='url(%23c)'/></svg>"
    readonly property string shadowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='s' cx='64' cy='64' r='56' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(8,6,16)' stop-opacity='0.86'/><stop offset='0.45' stop-color='rgb(24,18,40)' stop-opacity='0.50'/><stop offset='0.78' stop-color='rgb(24,18,40)' stop-opacity='0.14'/><stop offset='1' stop-color='rgb(24,18,40)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='56' fill='url(%23s)'/></svg>"
    readonly property string tendrilSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><linearGradient id='tm' x1='16' y1='102' x2='112' y2='22' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(138,124,196)' stop-opacity='0'/><stop offset='0.22' stop-color='rgb(148,134,206)' stop-opacity='0.26'/><stop offset='0.65' stop-color='rgb(120,104,176)' stop-opacity='0.14'/><stop offset='1' stop-color='rgb(120,104,176)' stop-opacity='0'/></linearGradient><linearGradient id='td' x1='20' y1='98' x2='106' y2='26' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(18,13,34)' stop-opacity='0'/><stop offset='0.26' stop-color='rgb(14,10,26)' stop-opacity='0.44'/><stop offset='0.68' stop-color='rgb(26,18,46)' stop-opacity='0.20'/><stop offset='1' stop-color='rgb(26,18,46)' stop-opacity='0'/></linearGradient></defs><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23tm)' stroke-width='26' stroke-linecap='round'/><path d='M16 102 C 30 74, 54 54, 80 38 C 94 30, 106 24, 112 22' fill='none' stroke='url(%23tm)' stroke-width='14' stroke-linecap='round'/><path d='M18 100 C 32 74, 56 54, 80 38 C 94 30, 104 26, 108 24' fill='none' stroke='url(%23td)' stroke-width='7' stroke-linecap='round'/></svg>"
    readonly property string mistRingSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='r' cx='64' cy='64' r='62' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(158,144,214)' stop-opacity='0'/><stop offset='0.55' stop-color='rgb(158,144,214)' stop-opacity='0'/><stop offset='0.73' stop-color='rgb(186,174,232)' stop-opacity='0.44'/><stop offset='0.82' stop-color='rgb(138,124,196)' stop-opacity='0.30'/><stop offset='1' stop-color='rgb(138,124,196)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='62' fill='url(%23r)'/></svg>"
    readonly property string glowCoreSvg: "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 128 128'><defs><radialGradient id='g' cx='64' cy='64' r='60' gradientUnits='userSpaceOnUse'><stop offset='0' stop-color='rgb(220,214,248)' stop-opacity='0.86'/><stop offset='0.28' stop-color='rgb(152,136,208)' stop-opacity='0.52'/><stop offset='0.64' stop-color='rgb(24,18,40)' stop-opacity='0.28'/><stop offset='1' stop-color='rgb(10,7,18)' stop-opacity='0'/></radialGradient></defs><circle cx='64' cy='64' r='60' fill='url(%23g)'/></svg>"

    property point lastPos: Qt.point(0, 0)
    property string lastScreenName: ""
    property real lastMoveMs: 0
    property real lastTriggerMs: -10000
    property bool initialized: false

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
        property real seedAngle: 0
        property bool loggedFrame: false
        readonly property real cx: width * 0.5
        readonly property real cy: height * 0.5

        readonly property var puffDefs: [
            { a: 0.00, d: 38, r0: 26, r1: 68, lift: 16, lag: 0.00, tw:  0.42 },
            { a: 0.63, d: 50, r0: 22, r1: 60, lift: 20, lag: 0.04, tw: -0.35 },
            { a: 1.28, d: 34, r0: 28, r1: 72, lift: 12, lag: 0.02, tw:  0.28 },
            { a: 1.94, d: 54, r0: 24, r1: 64, lift: 14, lag: 0.06, tw: -0.46 },
            { a: 2.58, d: 42, r0: 26, r1: 62, lift: 10, lag: 0.01, tw:  0.38 },
            { a: 3.19, d: 48, r0: 22, r1: 66, lift: 18, lag: 0.05, tw: -0.31 },
            { a: 3.84, d: 40, r0: 28, r1: 70, lift: 22, lag: 0.03, tw:  0.50 },
            { a: 4.46, d: 52, r0: 24, r1: 58, lift: 24, lag: 0.07, tw: -0.40 },
            { a: 5.08, d: 36, r0: 26, r1: 64, lift: 21, lag: 0.02, tw:  0.33 },
            { a: 5.71, d: 44, r0: 22, r1: 56, lift: 17, lag: 0.08, tw: -0.29 }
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
            departureWindow.seedAngle = Math.random() * Math.PI * 2;
            departureWindow.loggedFrame = false;
            var tx = px + 4;
            var ty = py + 6;
            departureWindow.placeAt(tx, ty);
            departureWindow.visible = true;
            departureWindow.placeAt(tx, ty);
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

        // 1. Soft misty reality-pucker halo (0.0 -> 0.30)
        Image {
            readonly property real p: Math.max(0, Math.min(1, departureWindow.progress / 0.30))
            readonly property real sz: 82 * (1 - root.easeOutCubic(p) * 0.68) + 18
            source: root.mistRingSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: departureWindow.progress < 0.30
            width: sz
            height: sz
            x: departureWindow.cx - width / 2
            y: departureWindow.cy - height / 2
            opacity: (1 - p) * 0.85
        }

        // 1b. Brief cold pinpoint dissolve glow (0.0 -> 0.30)
        Image {
            readonly property real p: Math.max(0, Math.min(1, departureWindow.progress / 0.30))
            readonly property real sz: 36 * (1 - p * 0.45) + 10
            source: root.glowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: departureWindow.progress < 0.30
            width: sz
            height: sz
            x: departureWindow.cx - width / 2
            y: departureWindow.cy - height / 2
            opacity: (1 - p) * 0.82
        }

        // 2. Central abyssal obsidian shadow core for dark readability on light windows
        Image {
            readonly property real t: Math.max(0, Math.min(1, departureWindow.progress))
            readonly property real sz: 54 + 56 * root.easeOutCubic(t)
            source: root.shadowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            width: sz
            height: sz
            x: departureWindow.cx - width / 2
            y: departureWindow.cy - height / 2 - t * 6
            opacity: root.smoothFade(t, 0.14) * 0.82
        }

        // 2b. Central smoky indigo-violet mist veil expanding slightly upward
        Image {
            readonly property real t: Math.max(0, Math.min(1, departureWindow.progress))
            readonly property real sz: 52 + 70 * root.easeOutCubic(t)
            source: root.smokePuffSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            width: sz
            height: sz
            x: departureWindow.cx - width / 2
            y: departureWindow.cy - height / 2 - t * 8
            rotation: departureWindow.seedAngle * 57.2958 + t * 28
            opacity: root.smoothFade(t, 0.16) * 0.82
        }

        // 3. 10 billowing organic shadow-smoke puffs drifting gently upward
        Repeater {
            model: departureWindow.puffDefs
            delegate: Image {
                required property var modelData
                readonly property real lt: Math.max(0, Math.min(1, (departureWindow.progress - modelData.lag) / (1 - modelData.lag)))
                readonly property real e: root.easeOutCubic(lt)
                readonly property real ang: modelData.a + departureWindow.seedAngle * 0.45 + modelData.tw * e
                readonly property real dist: modelData.d * e
                readonly property real sz: modelData.r0 + (modelData.r1 - modelData.r0) * e
                source: root.smokePuffSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: departureWindow.progress > modelData.lag && lt < 1
                width: sz
                height: sz
                x: departureWindow.cx + Math.cos(ang) * dist - width / 2
                y: departureWindow.cy + Math.sin(ang) * dist - modelData.lift * e - height / 2
                rotation: (modelData.a + modelData.tw * e * 1.4) * 57.2958
                opacity: root.smoothFade(lt, 0.18) * 0.84
            }
        }

        // 4. 5 curved wraith tendrils unfurling outward in a subtle spiral
        Repeater {
            model: 5
            delegate: Image {
                required property int index
                readonly property real t: Math.max(0, Math.min(1, departureWindow.progress))
                readonly property real te: root.easeOutCubic(t)
                readonly property real baseA: departureWindow.seedAngle + (index * Math.PI * 2) / 5
                readonly property real dist: 16 + 34 * te
                readonly property real sz: 34 + 54 * te
                source: root.tendrilSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                width: sz
                height: sz
                x: departureWindow.cx + Math.cos(baseA + 0.42 * te) * dist - width / 2
                y: departureWindow.cy + Math.sin(baseA + 0.42 * te) * dist - t * 10 - height / 2
                rotation: (baseA + 0.9 * te) * 57.2958 + 45
                opacity: root.smoothFade(t, 0.22) * 0.78
            }
        }

        // 5. 7 tiny faint pale ghostly motes drifting upward
        Repeater {
            model: 7
            delegate: Rectangle {
                required property int index
                readonly property real mLag: index * 0.035
                readonly property real mt: Math.max(0, Math.min(1, (departureWindow.progress - mLag) / (1 - mLag)))
                readonly property real me: root.easeOutCubic(mt)
                readonly property real ma: departureWindow.seedAngle * 1.2 + index * 0.92
                readonly property real d: 2.5 + (index % 2) * 1.4
                visible: departureWindow.progress > mLag && mt < 1
                width: d
                height: d
                radius: d / 2
                color: "#dad4f4"
                x: departureWindow.cx + Math.cos(ma) * (14 + 38 * me) + Math.sin(mt * Math.PI * 2 + index) * 4 - width / 2
                y: departureWindow.cy + Math.sin(ma) * (10 + 22 * me) - (20 + index * 6) * me - height / 2
                opacity: root.smoothFade(mt, 0.24) * 0.80
            }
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
        property real seedAngle: 0
        property bool loggedFrame: false
        readonly property real cx: width * 0.5
        readonly property real cy: height * 0.5

        function placeAt(px, py) {
            arrivalWindow.x = Math.round(px - arrivalWindow.width / 2);
            arrivalWindow.y = Math.round(py - arrivalWindow.height / 2);
        }

        function stopAnimation() {
            arrivalSeq.stop();
            arrivalWindow.visible = false;
        }

        function trigger(px, py) {
            arrivalSeq.stop();
            arrivalWindow.progress = 0;
            arrivalWindow.seedAngle = Math.random() * Math.PI * 2;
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

        // 1. 9 shadowy mist puffs spiraling inward onto the landing point (0.0 -> 0.70)
        Repeater {
            model: 9
            delegate: Image {
                required property int index
                readonly property real lag: (index % 3) * 0.05
                readonly property real wt: arrivalWindow.progress / 0.70
                readonly property real lt: Math.max(0, Math.min(1, (wt - lag) / (1 - lag)))
                readonly property real pull: root.easeInOutCubic(lt)
                readonly property real baseA: arrivalWindow.seedAngle + (index * Math.PI * 2) / 9
                readonly property real startR: 56 + (index % 3) * 8
                readonly property real r: startR * (1 - pull)
                readonly property real spiralA: baseA + (1 - pull) * 1.15
                readonly property real sz: 48 * (1 - pull * 0.62) + 12
                readonly property real alphaIn: Math.min(1, lt * 3.0)
                readonly property real alphaOut: lt > 0.76 ? (1 - lt) / 0.24 : 1
                source: root.smokePuffSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: arrivalWindow.progress > 0 && wt > lag && lt < 1
                width: sz
                height: sz
                x: arrivalWindow.cx + Math.cos(spiralA) * r - width / 2
                y: arrivalWindow.cy + Math.sin(spiralA) * r - height / 2
                rotation: (spiralA + pull * 1.2) * 57.2958
                opacity: alphaIn * alphaOut * 0.80
            }
        }

        // 2. 5 curved shadowy tendrils drawn inward toward center (0.0 -> 0.68)
        Repeater {
            model: 5
            delegate: Image {
                required property int index
                readonly property real tt: Math.max(0, Math.min(1, arrivalWindow.progress / 0.68))
                readonly property real tIn: root.easeInOutCubic(tt)
                readonly property real baseA: arrivalWindow.seedAngle * 0.7 + (index * Math.PI * 2) / 5
                readonly property real dist: 48 * (1 - tIn * 0.86)
                readonly property real sz: 62 * (1 - tIn * 0.50) + 16
                source: root.tendrilSvg
                sourceSize: Qt.size(128, 128)
                smooth: true
                visible: arrivalWindow.progress > 0 && arrivalWindow.progress < 0.68
                width: sz
                height: sz
                x: arrivalWindow.cx + Math.cos(baseA + 0.85 * (1 - tIn)) * dist - width / 2
                y: arrivalWindow.cy + Math.sin(baseA + 0.85 * (1 - tIn)) * dist - height / 2
                rotation: (baseA + 0.5 * (1 - tIn)) * 57.2958 + 225
                opacity: Math.sin(tt * Math.PI) * 0.76
            }
        }

        // 3. Ethereal contracting misty halo (0.05 -> 0.66)
        Image {
            readonly property real rt: Math.max(0, Math.min(1, (arrivalWindow.progress - 0.05) / 0.61))
            readonly property real sz: 146 * (1 - root.easeOutCubic(rt) * 0.80) + 18
            source: root.mistRingSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: arrivalWindow.progress >= 0.05 && arrivalWindow.progress <= 0.66
            width: sz
            height: sz
            x: arrivalWindow.cx - width / 2
            y: arrivalWindow.cy - height / 2
            opacity: Math.sin(rt * Math.PI) * 0.78
        }

        // 3b. Faint dark shadow pool gathering at the landing point
        Image {
            readonly property real gt: Math.max(0, Math.min(1, arrivalWindow.progress / 0.72))
            readonly property real sz: 72 * (1 - root.easeInOutCubic(gt) * 0.45) + 20
            source: root.shadowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: arrivalWindow.progress > 0 && arrivalWindow.progress < 0.85
            width: sz
            height: sz
            x: arrivalWindow.cx - width / 2
            y: arrivalWindow.cy - height / 2
            opacity: Math.sin(Math.min(1, arrivalWindow.progress / 0.85) * Math.PI) * 0.72
        }

        // 4. 6 pale ghostly motes pulled inward into the landing point (0.0 -> 0.66)
        Repeater {
            model: 6
            delegate: Rectangle {
                required property int index
                readonly property real mot: Math.max(0, Math.min(1, arrivalWindow.progress / 0.66))
                readonly property real mPull: root.easeInCubic(mot)
                readonly property real ma: arrivalWindow.seedAngle * 1.4 + (index * Math.PI * 2) / 6 + (1 - mPull) * 0.85
                readonly property real mr: (50 + (index % 2) * 16) * (1 - mPull)
                visible: arrivalWindow.progress > 0 && arrivalWindow.progress < 0.66
                width: 3
                height: 3
                radius: 1.5
                color: "#dad4f4"
                x: arrivalWindow.cx + Math.cos(ma) * mr - width / 2
                y: arrivalWindow.cy + Math.sin(ma) * mr - height / 2
                opacity: Math.sin(mot * Math.PI) * 0.80
            }
        }

        // 5. Restrained cold-violet/obsidian materialization pulse (0.50 -> 1.0)
        Image {
            readonly property real pt: Math.max(0, Math.min(1, (arrivalWindow.progress - 0.50) / 0.50))
            readonly property real sz: 14 + 54 * root.easeOutCubic(pt)
            source: root.glowCoreSvg
            sourceSize: Qt.size(128, 128)
            smooth: true
            visible: arrivalWindow.progress >= 0.50
            width: sz
            height: sz
            x: arrivalWindow.cx - width / 2
            y: arrivalWindow.cy - height / 2
            opacity: root.smoothFade(pt, 0.22) * 0.86
        }
    }

    property Connections workspaceConnections: Connections {
        target: Workspace
        function onCursorPosChanged() {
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
                departureWindow.trigger(root.lastPos.x, root.lastPos.y);
                arrivalWindow.trigger(pos.x, pos.y);
            }

            root.lastPos = pos;
            root.lastScreenName = screenName;
            root.lastMoveMs = nowMs;
        }
    }

    Component.onCompleted: {
        var pos = Workspace.cursorPos;
        var s = Workspace.screenAt(pos);
        root.lastPos = pos;
        root.lastScreenName = s ? s.name : "";
        root.lastMoveMs = 0;
        root.initialized = true;
        console.info("Sunbeam cursor FX: QML ready for", root.targetOutput, "initialScreen=", root.lastScreenName);
    }

    Component.onDestruction: {
        departureWindow.stopAnimation();
        arrivalWindow.stopAnimation();
    }
}
)QML";

    std::string script(tmpl);
    script = replace_all(std::move(script), "__TARGET_OUTPUT__", json_quote(params.target_output));
    script = replace_all(std::move(script), "__OVERLAY_SIZE__", std::to_string(overlay_size));
    script = replace_all(std::move(script), "__DEPARTURE_MS__", std::to_string(dep_ms));
    script = replace_all(std::move(script), "__ARRIVAL_DELAY_MS__", std::to_string(arr_delay_ms));
    script = replace_all(std::move(script), "__ARRIVAL_MS__", std::to_string(arr_ms));
    script = replace_all(std::move(script), "__COOLDOWN_MS__", std::to_string(cooldown_ms));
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
      bool session_active = false;
      std::string desired_output;

      std::atomic<bool> fast_enabled {true};

      // Worker-owned KWin/GDBus state
      GDBusConnection *dbus_conn = nullptr;
      bool dbus_warned = false;
      int loaded_script_id = -1;
      std::string loaded_output;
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

    void load_for_output(runtime_state_t &st, const std::string &output) {
      GDBusConnection *conn = ensure_dbus_conn(st);
      if (!conn) {
        return;
      }

      unload_current(st);
      // Clear any stale instance left behind by a previous process.
      kwin_unload_script(conn);

      qml_script_params_t params;
      params.target_output = output;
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
      BOOST_LOG(info) << "Sunbeam cursor FX: loaded KWin declarative script for output ["
                      << output << "] from [" << path << "]";
    }

    void worker_loop() {
      auto &st = rt();
      cleanup_stale_runtime_files();
      for (;;) {
        bool want_stop = false;
        bool want_active = false;
        std::string want_output;

        {
          std::unique_lock lk {st.mutex};
          st.cv.wait(lk, [&st]() {
            return st.stop_requested || st.reconcile_dirty;
          });
          want_stop = st.stop_requested;
          st.reconcile_dirty = false;
          want_active = !want_stop && st.enabled && st.session_active && !st.desired_output.empty();
          want_output = want_active ? st.desired_output : std::string {};
        }

        if (want_stop) {
          unload_current(st);
          break;
        }

        if (!want_active) {
          unload_current(st);
        } else if (st.loaded_output != want_output) {
          load_for_output(st, want_output);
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
    st.reconcile_dirty = st.enabled && st.session_active && !st.desired_output.empty();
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
#else
  namespace {
    std::atomic<bool> g_enabled {true};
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
#endif
}  // namespace sunbeam::cursor_fx
