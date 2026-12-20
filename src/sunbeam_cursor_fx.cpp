/**
 * @file src/sunbeam_cursor_fx.cpp
 * @brief Bundled KWin 6 declarative QML cursor-teleport smoke dissolve & coalescence effect.
 */

// standard includes
#include <algorithm>
#include <atomic>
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

Item {
    id: root

    readonly property string targetOutput: __TARGET_OUTPUT__
    readonly property int overlaySize: __OVERLAY_SIZE__
    readonly property int departureDurationMs: __DEPARTURE_MS__
    readonly property int arrivalDelayMs: __ARRIVAL_DELAY_MS__
    readonly property int arrivalDurationMs: __ARRIVAL_MS__
    readonly property int cooldownMs: __COOLDOWN_MS__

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

    function paintShadowWisp(ctx, x, y, radius, coreAlpha, midAlpha, rimAlpha) {
        if (radius <= 0.5 || (coreAlpha <= 0.002 && midAlpha <= 0.002 && rimAlpha <= 0.002)) {
            return;
        }
        var g = ctx.createRadialGradient(x, y, 0, x, y, radius);
        g.addColorStop(0.0, "rgba(10, 7, 18, " + coreAlpha.toFixed(4) + ")");
        g.addColorStop(0.38, "rgba(54, 42, 82, " + midAlpha.toFixed(4) + ")");
        g.addColorStop(0.72, "rgba(152, 136, 208, " + rimAlpha.toFixed(4) + ")");
        g.addColorStop(1.0, "rgba(54, 42, 82, 0)");
        ctx.fillStyle = g;
        ctx.beginPath();
        ctx.arc(x, y, radius, 0, Math.PI * 2);
        ctx.fill();
    }

    QuickWindow.Window {
        id: departureWindow
        flags: Qt.BypassWindowManagerHint | Qt.FramelessWindowHint | Qt.WindowTransparentForInput | Qt.WindowDoesNotAcceptFocus | Qt.WindowStaysOnTopHint
        color: "transparent"
        width: root.overlaySize
        height: root.overlaySize
        visible: false

        property real progress: 0
        property real seedAngle: 0

        function placeAt(px, py) {
            departureWindow.x = Math.round(px - departureWindow.width / 2);
            departureWindow.y = Math.round(py - departureWindow.height / 2);
        }

        function trigger(px, py) {
            departureSeq.stop();
            departureWindow.progress = 0;
            departureWindow.seedAngle = Math.random() * Math.PI * 2;
            var cx = px + 4;
            var cy = py + 6;
            departureWindow.placeAt(cx, cy);
            departureWindow.visible = true;
            departureWindow.placeAt(cx, cy);
            departureCanvas.requestPaint();
            departureSeq.restart();
        }

        onProgressChanged: {
            if (departureWindow.visible && departureCanvas.available) {
                departureCanvas.requestPaint();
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

        Canvas {
            id: departureCanvas
            anchors.fill: parent
            renderTarget: Canvas.Image

            onAvailableChanged: {
                if (available && departureWindow.visible) {
                    requestPaint();
                }
            }

            onPaint: {
                if (!available) {
                    return;
                }
                var ctx = getContext("2d");
                if (!ctx) {
                    return;
                }
                var w = width;
                var h = height;
                ctx.clearRect(0, 0, w, h);

                var t = Math.max(0, Math.min(1, departureWindow.progress));
                if (t >= 1.0) {
                    return;
                }
                var cx = w * 0.5;
                var cy = h * 0.5;
                var seed = departureWindow.seedAngle;

                // 1. Subtle reality-pucker dark-indigo ring + brief cold pinpoint flash
                if (t < 0.28) {
                    var p = t / 0.28;
                    var ringR = 26 * (1 - root.easeOutCubic(p)) + 3;
                    var ringA = (1 - p) * 0.62;
                    ctx.save();
                    ctx.strokeStyle = "rgba(152, 136, 208, " + ringA.toFixed(4) + ")";
                    ctx.lineWidth = 1.8 * (1 - p * 0.6);
                    ctx.beginPath();
                    ctx.arc(cx, cy, ringR, 0, Math.PI * 2);
                    ctx.stroke();

                    var coreR = 14 * (1 - p) + 3;
                    var pin = ctx.createRadialGradient(cx, cy, 0, cx, cy, coreR);
                    pin.addColorStop(0.0, "rgba(214, 208, 240, " + ((1 - p) * 0.78).toFixed(4) + ")");
                    pin.addColorStop(0.45, "rgba(10, 7, 18, " + ((1 - p) * 0.62).toFixed(4) + ")");
                    pin.addColorStop(1.0, "rgba(10, 7, 18, 0)");
                    ctx.fillStyle = pin;
                    ctx.beginPath();
                    ctx.arc(cx, cy, coreR, 0, Math.PI * 2);
                    ctx.fill();
                    ctx.restore();
                }

                // 2. Central abyssal shadow veil that expands slightly and dissipates
                var centerFade = root.smoothFade(t, 0.14);
                root.paintShadowWisp(
                    ctx,
                    cx,
                    cy - t * 6,
                    18 + 24 * root.easeOutCubic(t),
                    0.68 * centerFade,
                    0.48 * centerFade,
                    0.28 * centerFade
                );

                // 3. 10 layered billowing shadow-smoke puffs drifting slightly upward
                var puffDefs = [
                    { a: 0.00, d: 34, r0: 10, r1: 30, lift: 14, lag: 0.00, tw:  0.42 },
                    { a: 0.63, d: 44, r0:  8, r1: 26, lift: 18, lag: 0.04, tw: -0.35 },
                    { a: 1.28, d: 30, r0: 11, r1: 32, lift: 10, lag: 0.02, tw:  0.28 },
                    { a: 1.94, d: 48, r0:  9, r1: 28, lift: 12, lag: 0.06, tw: -0.46 },
                    { a: 2.58, d: 38, r0: 10, r1: 27, lift:  8, lag: 0.01, tw:  0.38 },
                    { a: 3.19, d: 42, r0:  8, r1: 29, lift: 16, lag: 0.05, tw: -0.31 },
                    { a: 3.84, d: 36, r0: 11, r1: 31, lift: 20, lag: 0.03, tw:  0.50 },
                    { a: 4.46, d: 46, r0:  9, r1: 25, lift: 22, lag: 0.07, tw: -0.40 },
                    { a: 5.08, d: 32, r0: 10, r1: 28, lift: 19, lag: 0.02, tw:  0.33 },
                    { a: 5.71, d: 40, r0:  8, r1: 24, lift: 15, lag: 0.08, tw: -0.29 }
                ];
                for (var i = 0; i < puffDefs.length; ++i) {
                    var pf = puffDefs[i];
                    var lt = (t - pf.lag) / (1 - pf.lag);
                    if (lt <= 0 || lt >= 1) {
                        continue;
                    }
                    var e = root.easeOutCubic(lt);
                    var ang = pf.a + seed * 0.45 + pf.tw * e;
                    var dist = pf.d * e;
                    var px = cx + Math.cos(ang) * dist;
                    var py = cy + Math.sin(ang) * dist - pf.lift * e * 0.9;
                    var rad = pf.r0 + (pf.r1 - pf.r0) * e;
                    var fade = root.smoothFade(lt, 0.18);
                    root.paintShadowWisp(
                        ctx,
                        px,
                        py,
                        rad,
                        0.68 * fade,
                        0.48 * fade,
                        0.28 * fade
                    );
                }

                // 4. 5 thin curved Bezier smoke tendrils curling outward along spiral arcs
                ctx.save();
                ctx.lineCap = "round";
                for (var j = 0; j < 5; ++j) {
                    var baseA = seed + (j * Math.PI * 2) / 5;
                    var te = root.easeOutCubic(t);
                    var tFade = root.smoothFade(t, 0.22);
                    var rStart = 5 + 14 * te;
                    var rMid = 18 + 26 * te;
                    var rEnd = 26 + 44 * te;
                    var sx = cx + Math.cos(baseA) * rStart;
                    var sy = cy + Math.sin(baseA) * rStart - t * 6;
                    var mx = cx + Math.cos(baseA + 0.55) * rMid;
                    var my = cy + Math.sin(baseA + 0.55) * rMid - t * 10;
                    var ex = cx + Math.cos(baseA + 0.92) * rEnd;
                    var ey = cy + Math.sin(baseA + 0.92) * rEnd - t * 15;

                    ctx.strokeStyle = "rgba(152, 136, 208, " + (0.48 * tFade).toFixed(4) + ")";
                    ctx.lineWidth = Math.max(0.6, 2.2 * (1 - t * 0.72));
                    ctx.beginPath();
                    ctx.moveTo(sx, sy);
                    ctx.quadraticCurveTo(mx, my, ex, ey);
                    ctx.stroke();

                    ctx.strokeStyle = "rgba(10, 7, 18, " + (0.62 * tFade).toFixed(4) + ")";
                    ctx.lineWidth = Math.max(0.8, 3.6 * (1 - t * 0.65));
                    ctx.beginPath();
                    ctx.moveTo(sx, sy);
                    ctx.quadraticCurveTo(mx, my, ex, ey);
                    ctx.stroke();
                }
                ctx.restore();

                // 5. 7 tiny pale spectral motes drifting lazily upward
                ctx.save();
                for (var m = 0; m < 7; ++m) {
                    var mLag = m * 0.035;
                    var mt = (t - mLag) / (1 - mLag);
                    if (mt <= 0 || mt >= 1) {
                        continue;
                    }
                    var ma = seed * 1.2 + m * 0.92;
                    var me = root.easeOutCubic(mt);
                    var mxPos = cx + Math.cos(ma) * (12 + 34 * me) + Math.sin(mt * Math.PI * 2 + m) * 4;
                    var myPos = cy + Math.sin(ma) * (8 + 20 * me) - (18 + m * 5) * me;
                    var mFade = root.smoothFade(mt, 0.25);
                    var mr = 1.2 + (m % 2) * 0.8;
                    ctx.fillStyle = "rgba(214, 208, 240, " + (0.76 * mFade).toFixed(4) + ")";
                    ctx.beginPath();
                    ctx.arc(mxPos, myPos, mr, 0, Math.PI * 2);
                    ctx.fill();
                }
                ctx.restore();
            }
        }
    }

    QuickWindow.Window {
        id: arrivalWindow
        flags: Qt.BypassWindowManagerHint | Qt.FramelessWindowHint | Qt.WindowTransparentForInput | Qt.WindowDoesNotAcceptFocus | Qt.WindowStaysOnTopHint
        color: "transparent"
        width: root.overlaySize
        height: root.overlaySize
        visible: false

        property real progress: 0
        property real seedAngle: 0

        function placeAt(px, py) {
            arrivalWindow.x = Math.round(px - arrivalWindow.width / 2);
            arrivalWindow.y = Math.round(py - arrivalWindow.height / 2);
        }

        function trigger(px, py) {
            arrivalSeq.stop();
            arrivalWindow.progress = 0;
            arrivalWindow.seedAngle = Math.random() * Math.PI * 2;
            arrivalWindow.placeAt(px, py);
            arrivalWindow.visible = true;
            arrivalWindow.placeAt(px, py);
            arrivalCanvas.requestPaint();
            arrivalSeq.restart();
        }

        onProgressChanged: {
            if (arrivalWindow.visible && arrivalCanvas.available) {
                arrivalCanvas.requestPaint();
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

        Canvas {
            id: arrivalCanvas
            anchors.fill: parent
            renderTarget: Canvas.Image

            onAvailableChanged: {
                if (available && arrivalWindow.visible) {
                    requestPaint();
                }
            }

            onPaint: {
                if (!available) {
                    return;
                }
                var ctx = getContext("2d");
                if (!ctx) {
                    return;
                }
                var w = width;
                var h = height;
                ctx.clearRect(0, 0, w, h);

                var t = Math.max(0, Math.min(1, arrivalWindow.progress));
                if (t <= 0 || t >= 1.0) {
                    return;
                }
                var cx = w * 0.5;
                var cy = h * 0.5;
                var seed = arrivalWindow.seedAngle;

                // 1. 9 shadowy mist wisps spiraling inward from ~62px halo to the landing point
                if (t < 0.72) {
                    var wt = t / 0.72;
                    for (var i = 0; i < 9; ++i) {
                        var lag = (i % 3) * 0.05;
                        var lt = (wt - lag) / (1 - lag);
                        if (lt <= 0 || lt >= 1) {
                            continue;
                        }
                        var pull = root.easeInOutCubic(lt);
                        var baseA = seed + (i * Math.PI * 2) / 9;
                        var startR = 54 + (i % 3) * 8;
                        var r = startR * (1 - pull);
                        var spiralA = baseA + (1 - pull) * 1.15;
                        var px = cx + Math.cos(spiralA) * r;
                        var py = cy + Math.sin(spiralA) * r;
                        var puffR = 20 * (1 - pull * 0.62) + 4;
                        var alphaIn = Math.min(1, lt * 3.0);
                        var alphaOut = lt > 0.76 ? (1 - lt) / 0.24 : 1;
                        var wFade = alphaIn * alphaOut;
                        root.paintShadowWisp(
                            ctx,
                            px,
                            py,
                            puffR,
                            0.58 * wFade,
                            0.44 * wFade,
                            0.30 * wFade
                        );
                    }
                }

                // 2. 5 shadowy tendrils drawn inward like dark ink pulled back into a point
                if (t < 0.68) {
                    var tt = t / 0.68;
                    var tIn = root.easeInOutCubic(tt);
                    var tAlpha = Math.sin(tt * Math.PI) * 0.85;
                    ctx.save();
                    ctx.lineCap = "round";
                    for (var j = 0; j < 5; ++j) {
                        var a0 = seed * 0.7 + (j * Math.PI * 2) / 5;
                        var outerR = 62 * (1 - tIn * 0.88);
                        var midR = 34 * (1 - tIn * 0.82);
                        var innerR = Math.max(0, 14 * (1 - tIn));
                        var ox = cx + Math.cos(a0 + 0.9 * (1 - tIn)) * outerR;
                        var oy = cy + Math.sin(a0 + 0.9 * (1 - tIn)) * outerR;
                        var mx = cx + Math.cos(a0 + 0.45 * (1 - tIn)) * midR;
                        var my = cy + Math.sin(a0 + 0.45 * (1 - tIn)) * midR;
                        var ix = cx + Math.cos(a0) * innerR;
                        var iy = cy + Math.sin(a0) * innerR;

                        ctx.strokeStyle = "rgba(10, 7, 18, " + (0.58 * tAlpha).toFixed(4) + ")";
                        ctx.lineWidth = 2.6 * (1 - tIn * 0.45);
                        ctx.beginPath();
                        ctx.moveTo(ox, oy);
                        ctx.quadraticCurveTo(mx, my, ix, iy);
                        ctx.stroke();

                        ctx.strokeStyle = "rgba(152, 136, 208, " + (0.44 * tAlpha).toFixed(4) + ")";
                        ctx.lineWidth = 1.1;
                        ctx.beginPath();
                        ctx.moveTo(ox, oy);
                        ctx.quadraticCurveTo(mx, my, ix, iy);
                        ctx.stroke();
                    }
                    ctx.restore();
                }

                // 3. Faint contracting spectral ring (0.05 -> 0.62)
                if (t >= 0.05 && t <= 0.64) {
                    var rt = (t - 0.05) / 0.59;
                    var ringR = 56 * (1 - root.easeOutCubic(rt)) + 3;
                    var ringA = Math.sin(rt * Math.PI) * 0.52;
                    ctx.save();
                    ctx.strokeStyle = "rgba(214, 208, 240, " + ringA.toFixed(4) + ")";
                    ctx.lineWidth = 1.4;
                    ctx.beginPath();
                    ctx.arc(cx, cy, ringR, 0, Math.PI * 2);
                    ctx.stroke();
                    ctx.restore();
                }

                // 4. 6 pale ghostly motes drawn toward center
                if (t < 0.66) {
                    var mot = t / 0.66;
                    ctx.save();
                    for (var m = 0; m < 6; ++m) {
                        var mPull = root.easeInCubic(mot);
                        var ma = seed * 1.4 + (m * Math.PI * 2) / 6 + (1 - mPull) * 0.85;
                        var mr = (48 + (m % 2) * 14) * (1 - mPull);
                        var mxPos = cx + Math.cos(ma) * mr;
                        var myPos = cy + Math.sin(ma) * mr;
                        var mA = Math.sin(mot * Math.PI) * 0.76;
                        ctx.fillStyle = "rgba(214, 208, 240, " + mA.toFixed(4) + ")";
                        ctx.beginPath();
                        ctx.arc(mxPos, myPos, 1.5, 0, Math.PI * 2);
                        ctx.fill();
                    }
                    ctx.restore();
                }

                // 5. Restrained cold-violet/obsidian materialization pulse (0.52 -> 0.88)
                if (t >= 0.52) {
                    var pt = (t - 0.52) / 0.48;
                    var pulseR = 6 + 22 * root.easeOutCubic(pt);
                    var pulseA = root.smoothFade(pt, 0.22);
                    var pg = ctx.createRadialGradient(cx, cy, 0, cx, cy, pulseR);
                    pg.addColorStop(0.0, "rgba(214, 208, 240, " + (0.72 * pulseA).toFixed(4) + ")");
                    pg.addColorStop(0.32, "rgba(152, 136, 208, " + (0.50 * pulseA).toFixed(4) + ")");
                    pg.addColorStop(0.68, "rgba(10, 7, 18, " + (0.40 * pulseA).toFixed(4) + ")");
                    pg.addColorStop(1.0, "rgba(10, 7, 18, 0)");
                    ctx.save();
                    ctx.fillStyle = pg;
                    ctx.beginPath();
                    ctx.arc(cx, cy, pulseR, 0, Math.PI * 2);
                    ctx.fill();
                    ctx.restore();
                }
            }
        }
    }

    Connections {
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
        departureSeq.stop();
        arrivalSeq.stop();
        departureWindow.visible = false;
        arrivalWindow.visible = false;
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

      // Isolate each load in a fresh directory so Qt6 QQmlTypeLoader never hits
      // stale cached directory listings ("File name case mismatch") on KWin Wayland.
      const fs::path load_dir = root_dir / ("run-" + std::to_string(getpid()) + "-" + std::to_string(++st.load_seq));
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
                      << output << "]";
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
