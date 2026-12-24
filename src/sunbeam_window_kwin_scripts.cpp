/**
 * @file src/sunbeam_window_kwin_scripts.cpp
 * @brief KWin 6 JavaScript script generators and secure temp script file helper for window placement and closing.
 */

// standard includes
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#ifdef __linux__
  #include <unistd.h>
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "sunbeam_kwin_scripting.h"
#include "sunbeam_window_kwin_scripts.h"
#include "sunbeam_window_matcher.h"

namespace fs = std::filesystem;

namespace sunbeam::window_placement {
  namespace {
    std::string json_quote(std::string_view s) {
      return nlohmann::json(std::string(s)).dump();
    }

    std::string replace_all(std::string s, std::string_view from, std::string_view to) {
      if (from.empty()) {
        return s;
      }
      std::size_t pos = 0;
      while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
      }
      return s;
    }
  }  // namespace

  namespace kwin_scripts {
    std::string write_temp_script(const std::string &content, const char *prefix) {
#ifdef __linux__
      const char *runtime_dir = std::getenv("XDG_RUNTIME_DIR");
      const fs::path dir = (runtime_dir && runtime_dir[0] != '\0') ? fs::path(runtime_dir) : fs::temp_directory_path();
      const fs::path path = dir / (std::string(prefix ? prefix : "sunbeam-window-placement-") + std::to_string(getpid()) + ".js");
      return sunbeam::kwin_scripting::write_secure_file(path.string(), content.data(), content.size()) ? path.string() : std::string {};
#else
      (void) content;
      (void) prefix;
      return {};
#endif
    }
  }  // namespace kwin_scripts

  std::string generate_kwin_script(const kwin_script_params_t &params) {
    static constexpr std::string_view tmpl = R"JS((function() {
    var DBUS_SERVICE = __DBUS_SERVICE__;
    var DBUS_PATH = __DBUS_PATH__;
    var DBUS_INTERFACE = __DBUS_INTERFACE__;
    var SCAN_ID = __SCAN_ID__;
    var TARGET_OUTPUT = __TARGET_OUTPUT__;
    var FAST_STEAM_CLASS = __FAST_STEAM_CLASS__;
    var FAST_FLATPAK_ID = __FAST_FLATPAK_ID__;
    var FAST_BIG_PICTURE = __FAST_BIG_PICTURE__;
    var WATCH_EXISTING_TRANSITIONS = __WATCH_EXISTING_TRANSITIONS__;

    var matchedIds = {};
    var movingIds = {};
    var guardUntil = {};
    var addedAt = {};
    var lastQueryAt = {};
    var lastMeta = {};
    var wiredIds = {};
    var existingScanned = false;

    function strVal(v) {
        return (v === undefined || v === null) ? "" : String(v);
    }

    function stripDesktop(name) {
        var s = strVal(name).toLowerCase();
        if (s.length >= 8 && s.slice(-8) === ".desktop") {
            return s.slice(0, -8);
        }
        return s;
    }

    function findTargetOutput(name) {
        if (!name) return null;
        var outs = workspace.screens || [];
        for (var i = 0; i < outs.length; ++i) {
            if (outs[i] && outs[i].name === name) {
                return outs[i];
            }
        }
        return null;
    }

    function isExcludedWindow(w) {
        return !w || !!w.deleted || !!w.desktopWindow || !!w.dock || !!w.popupWindow ||
            !!w.tooltip || !!w.notification || !!w.criticalNotification ||
            !!w.onScreenDisplay || !!w.appletPopup || !!w.menu ||
            !!w.dropdownMenu || !!w.popupMenu || !!w.comboBox ||
            !!w.dndIcon || !!w.inputMethod;
    }

    function serializeWindow(w) {
        return {
            internalId: strVal(w.internalId),
            pid: Number(w.pid || 0),
            resourceClass: strVal(w.resourceClass),
            resourceName: strVal(w.resourceName),
            desktopFileName: strVal(w.desktopFileName),
            caption: strVal(w.caption),
            outputName: (w.output && w.output.name) ? strVal(w.output.name) : "",
            normalWindow: !!w.normalWindow,
            dialog: !!w.dialog,
            splash: !!w.splash,
            fullScreen: !!w.fullScreen,
            moveableAcrossScreens: !!w.moveableAcrossScreens,
            excludedType: isExcludedWindow(w),
            minimized: !!w.minimized,
            minimizable: (w.minimizable === undefined || w.minimizable === null) ? true : !!w.minimizable
        };
    }

    function findWindowById(id) {
        var wins = workspace.windowList();
        for (var i = 0; i < wins.length; ++i) {
            if (wins[i] && !wins[i].deleted && strVal(wins[i].internalId) === id) {
                return wins[i];
            }
        }
        return null;
    }

    function metaSignature(w) {
        return strVal(w.resourceClass) + "\n" + strVal(w.resourceName) + "\n" +
            strVal(w.desktopFileName) + "\n" + strVal(w.caption) + "\n" + (w.fullScreen ? "1" : "0");
    }

    function moveWindowToOutput(w, targetOutput, focusWindow) {
        if (!w || w.deleted || !targetOutput) return false;
        var id = strVal(w.internalId);
        if (movingIds[id]) return false;
        movingIds[id] = true;
        try {
            if (w.minimized) {
                w.minimized = false;
            }
            if (!w.onAllDesktops && workspace.currentDesktop) {
                var desks = w.desktops || [];
                var onCur = false;
                for (var i = 0; i < desks.length; ++i) {
                    if (desks[i] === workspace.currentDesktop) {
                        onCur = true;
                        break;
                    }
                }
                if (!onCur) {
                    w.desktops = [workspace.currentDesktop];
                }
            }
            var moved = false;
            if (!(w.output && w.output.name === targetOutput.name)) {
                var wasFullScreen = !!w.fullScreen;
                workspace.sendClientToScreen(w, targetOutput);
                moved = true;
                if (wasFullScreen && !w.fullScreen) {
                    w.fullScreen = true;
                } else if (!wasFullScreen && (!w.maximizeMode || w.maximizeMode === 0)) {
                    try {
                        var area = workspace.clientArea(KWin.MaximizeArea, w, targetOutput);
                        var fg = w.frameGeometry;
                        if (area && fg) {
                            var nw = fg.width;
                            var nh = fg.height;
                            var nx = fg.x;
                            var ny = fg.y;
                            var changed = false;
                            if (nw > area.width && area.width > 0) { nw = area.width; changed = true; }
                            if (nh > area.height && area.height > 0) { nh = area.height; changed = true; }
                            if (nx < area.x) { nx = area.x; changed = true; }
                            if (ny < area.y) { ny = area.y; changed = true; }
                            if (nx + nw > area.x + area.width) { nx = Math.max(area.x, area.x + area.width - nw); changed = true; }
                            if (ny + nh > area.y + area.height) { ny = Math.max(area.y, area.y + area.height - nh); changed = true; }
                            if (changed) {
                                fg.x = nx;
                                fg.y = ny;
                                fg.width = nw;
                                fg.height = nh;
                                w.frameGeometry = fg;
                            }
                        }
                    } catch (e) {}
                }
            }
            if (focusWindow) {
                workspace.activeWindow = w;
            }
            return moved;
        } finally {
            movingIds[id] = false;
        }
    }

    function armGuard(w) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        matchedIds[id] = true;
        guardUntil[id] = Date.now() + 8000;
        wireWindowSignals(w, false);
    }

    function matchesFastPath(w) {
        if (isExcludedWindow(w) || !(w.normalWindow || w.dialog || w.splash)) {
            return false;
        }
        var cls = strVal(w.resourceClass).toLowerCase();
        var rname = strVal(w.resourceName).toLowerCase();
        if (FAST_STEAM_CLASS && (cls === FAST_STEAM_CLASS || rname === FAST_STEAM_CLASS)) {
            return true;
        }
        if (FAST_FLATPAK_ID && stripDesktop(w.desktopFileName) === FAST_FLATPAK_ID) {
            return true;
        }
        if (FAST_BIG_PICTURE && strVal(w.caption).toLowerCase().indexOf("big picture") !== -1) {
            return true;
        }
        return false;
    }

    function evaluateSingleWindow(w) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        if (matchedIds[id]) return;
        var target = findTargetOutput(TARGET_OUTPUT);
        if (!target) return;
        if (matchesFastPath(w)) {
            armGuard(w);
            moveWindowToOutput(w, target, true);
            return;
        }
        var now = Date.now();
        if (lastQueryAt[id] && now - lastQueryAt[id] < 200) {
            return;
        }
        lastQueryAt[id] = now;
        lastMeta[id] = metaSignature(w);
        var payload = JSON.stringify({ scanId: SCAN_ID, window: serializeWindow(w) });
        callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "EvaluateWindow", payload, function(replyJson) {
            try {
                var res = JSON.parse(replyJson || "{}");
                if (res && res.move === true) {
                    var live = findWindowById(id);
                    var out = findTargetOutput(TARGET_OUTPUT);
                    if (live && out) {
                        armGuard(live);
                        moveWindowToOutput(live, out, true);
                    }
                }
            } catch (e) {}
        });
    }

    function handleLateMetadataChange(w, watchAlways) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        if (matchedIds[id]) return;
        if (!watchAlways) {
            var started = addedAt[id] || 0;
            if (!started || Date.now() - started > 15000) {
                return;
            }
        }
        var sig = metaSignature(w);
        if (sig === lastMeta[id]) return;
        lastMeta[id] = sig;
        evaluateSingleWindow(w);
    }

    function wireWindowSignals(w, isNewWindow) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        if (wiredIds[id]) return;
        wiredIds[id] = true;

        var watchAlways = WATCH_EXISTING_TRANSITIONS && !isNewWindow;
        var recheckSnapBack = function() {
            if (!w || w.deleted) return;
            var deadline = guardUntil[id] || 0;
            if (deadline > 0 && Date.now() <= deadline) {
                var target = findTargetOutput(TARGET_OUTPUT);
                if (target && w.output && w.output.name !== TARGET_OUTPUT) {
                    moveWindowToOutput(w, target, false);
                }
            }
        };

        w.outputChanged.connect(recheckSnapBack);
        w.fullScreenChanged.connect(function() {
            recheckSnapBack();
            if (isNewWindow || WATCH_EXISTING_TRANSITIONS) {
                handleLateMetadataChange(w, watchAlways);
            }
        });
        if (isNewWindow || WATCH_EXISTING_TRANSITIONS) {
            w.captionChanged.connect(function() { handleLateMetadataChange(w, watchAlways); });
        }
        if (isNewWindow) {
            w.windowClassChanged.connect(function() { handleLateMetadataChange(w, false); });
            w.desktopFileNameChanged.connect(function() { handleLateMetadataChange(w, false); });
        }
        w.closed.connect(function() {
            delete matchedIds[id];
            delete movingIds[id];
            delete guardUntil[id];
            delete addedAt[id];
            delete lastQueryAt[id];
            delete lastMeta[id];
            delete wiredIds[id];
        });
    }

    function scanExisting() {
        if (existingScanned) return;
        var target = findTargetOutput(TARGET_OUTPUT);
        if (!target) return;
        existingScanned = true;

        var wins = workspace.windowList();
        var serialized = [];
        for (var i = 0; i < wins.length; ++i) {
            var w = wins[i];
            if (!w || w.deleted) continue;
            serialized.push(serializeWindow(w));
            if (WATCH_EXISTING_TRANSITIONS) {
                wireWindowSignals(w, false);
            }
        }

        var payload = JSON.stringify({ scanId: SCAN_ID, windows: serialized });
        callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "EvaluateExisting", payload, function(replyJson) {
            var movedCount = 0;
            var alreadyCount = 0;
            var minimizedCount = 0;
            try {
                var res = JSON.parse(replyJson || "{}");
                var out = findTargetOutput(TARGET_OUTPUT);
                var minimizeIds = (res && res.minimize) ? res.minimize : [];
                var moveIds = (res && res.move) ? res.move : [];
                var alreadyIds = (res && res.alreadyOnTarget) ? res.alreadyOnTarget : [];
                for (var z = 0; z < minimizeIds.length; ++z) {
                    var zw = findWindowById(strVal(minimizeIds[z]));
                    if (zw && !zw.deleted && !zw.minimized && zw.minimizable !== false) {
                        try {
                            zw.minimized = true;
                            minimizedCount++;
                        } catch (e) {}
                    }
                }
                for (var a = 0; a < alreadyIds.length; ++a) {
                    var aw = findWindowById(strVal(alreadyIds[a]));
                    if (aw) {
                        armGuard(aw);
                        if (aw.minimized) {
                            aw.minimized = false;
                        }
                        if (moveIds.length === 0 && a === alreadyIds.length - 1) {
                            workspace.activeWindow = aw;
                        }
                        alreadyCount++;
                    }
                }
                for (var m = 0; m < moveIds.length; ++m) {
                    var mw = findWindowById(strVal(moveIds[m]));
                    if (mw && out) {
                        armGuard(mw);
                        moveWindowToOutput(mw, out, m === moveIds.length - 1);
                        movedCount++;
                    }
                }
            } catch (e) {}
            var report = JSON.stringify({
                scanId: SCAN_ID,
                movedCount: movedCount,
                alreadyOnTargetCount: alreadyCount,
                minimizedCount: minimizedCount
            });
            callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "ReportExistingResult", report, function() {});
        });
    }

    workspace.windowAdded.connect(function(w) {
        if (!w || w.deleted) return;
        var id = strVal(w.internalId);
        addedAt[id] = Date.now();
        lastMeta[id] = metaSignature(w);
        wireWindowSignals(w, true);
        evaluateSingleWindow(w);
    });

    workspace.screensChanged.connect(function() {
        if (!existingScanned && findTargetOutput(TARGET_OUTPUT)) {
            scanExisting();
        }
    });

    scanExisting();
})();
)JS";

    std::string script(tmpl);
    script = replace_all(std::move(script), "__DBUS_SERVICE__", json_quote(params.dbus_service));
    script = replace_all(std::move(script), "__DBUS_PATH__", json_quote(params.dbus_path));
    script = replace_all(std::move(script), "__DBUS_INTERFACE__", json_quote(params.dbus_interface));
    script = replace_all(std::move(script), "__SCAN_ID__", json_quote(params.scan_id));
    script = replace_all(std::move(script), "__TARGET_OUTPUT__", json_quote(params.target_output));
    script = replace_all(std::move(script), "__FAST_STEAM_CLASS__", json_quote(matcher::to_lower_copy(params.fast_steam_class)));
    script = replace_all(std::move(script), "__FAST_FLATPAK_ID__", json_quote(matcher::to_lower_copy(params.fast_flatpak_id)));
    script = replace_all(std::move(script), "__FAST_BIG_PICTURE__", params.fast_big_picture ? "true" : "false");
    script = replace_all(std::move(script), "__WATCH_EXISTING_TRANSITIONS__", params.watch_existing_transitions ? "true" : "false");
    return script;
  }

  std::string generate_close_kwin_script(const close_kwin_script_params_t &params) {
    static constexpr std::string_view tmpl = R"JS((function() {
    var DBUS_SERVICE = __DBUS_SERVICE__;
    var DBUS_PATH = __DBUS_PATH__;
    var DBUS_INTERFACE = __DBUS_INTERFACE__;
    var SCAN_ID = __SCAN_ID__;

    function strVal(v) {
        return (v === undefined || v === null) ? "" : String(v);
    }

    function isExcludedWindow(w) {
        return !w || !!w.deleted || !!w.desktopWindow || !!w.dock || !!w.popupWindow ||
            !!w.tooltip || !!w.notification || !!w.criticalNotification ||
            !!w.onScreenDisplay || !!w.appletPopup || !!w.menu ||
            !!w.dropdownMenu || !!w.popupMenu || !!w.comboBox ||
            !!w.dndIcon || !!w.inputMethod;
    }

    function serializeWindow(w) {
        return {
            internalId: strVal(w.internalId),
            pid: Number(w.pid || 0),
            resourceClass: strVal(w.resourceClass),
            resourceName: strVal(w.resourceName),
            desktopFileName: strVal(w.desktopFileName),
            caption: strVal(w.caption),
            outputName: (w.output && w.output.name) ? strVal(w.output.name) : "",
            normalWindow: !!w.normalWindow,
            dialog: !!w.dialog,
            splash: !!w.splash,
            fullScreen: !!w.fullScreen,
            moveableAcrossScreens: !!w.moveableAcrossScreens,
            excludedType: isExcludedWindow(w)
        };
    }

    function findWindowById(id) {
        var wins = workspace.windowList();
        for (var i = 0; i < wins.length; ++i) {
            if (wins[i] && !wins[i].deleted && strVal(wins[i].internalId) === id) {
                return wins[i];
            }
        }
        return null;
    }

    var wins = workspace.windowList();
    var serialized = [];
    for (var i = 0; i < wins.length; ++i) {
        var w = wins[i];
        if (!w || w.deleted) continue;
        serialized.push(serializeWindow(w));
    }

    var payload = JSON.stringify({ scanId: SCAN_ID, windows: serialized });
    callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "EvaluateClose", payload, function(replyJson) {
        var closedCount = 0;
        try {
            var res = JSON.parse(replyJson || "{}");
            var closeIds = (res && res.close) ? res.close : [];
            for (var c = 0; c < closeIds.length; ++c) {
                var cw = findWindowById(strVal(closeIds[c]));
                if (cw && !cw.deleted) {
                    try {
                        cw.closeWindow();
                        closedCount++;
                    } catch (e) {}
                }
            }
        } catch (e) {}
        var report = JSON.stringify({
            scanId: SCAN_ID,
            closedCount: closedCount
        });
        callDBus(DBUS_SERVICE, DBUS_PATH, DBUS_INTERFACE, "ReportCloseResult", report, function() {});
    });
})();
)JS";

    std::string script(tmpl);
    script = replace_all(std::move(script), "__DBUS_SERVICE__", json_quote(params.dbus_service));
    script = replace_all(std::move(script), "__DBUS_PATH__", json_quote(params.dbus_path));
    script = replace_all(std::move(script), "__DBUS_INTERFACE__", json_quote(params.dbus_interface));
    script = replace_all(std::move(script), "__SCAN_ID__", json_quote(params.scan_id));
    return script;
  }
}  // namespace sunbeam::window_placement
