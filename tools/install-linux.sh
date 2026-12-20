#!/usr/bin/env bash
# Idempotent Linux installer for Sunbeam (binary, assets, KDE KWin permission,
# systemd user drop-in, and optional sunshine.conf setup).
#
#   tools/install-linux.sh [options]
#
# Options:
#   --build-dir <dir>            CMake build directory (default: Sunbeam/build)
#   --target <path>              Installed binary path (default: $HOME/.local/bin/sunbeam)
#   --skip-build                 Skip building (passed through to stage.sh)
#   --skip-test                  Skip unit tests (passed through to stage.sh)
#   --restart                    Restart systemd user service after install (refuses if stream active)
#   --clean-legacy-streamscreen  Remove StreamScreen stream-start.sh/stream-stop.sh from global_prep_cmd
#   -h, --help                   Show this help
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$ROOT/build"
TARGET="$HOME/.local/bin/sunbeam"
SKIP_BUILD=0
SKIP_TEST=0
DO_RESTART=0
CLEAN_LEGACY=0

die() {
    echo "Error: $*" >&2
    exit 1
}

while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir) [ $# -ge 2 ] || die "--build-dir requires a path"; BUILD_DIR="$2"; shift 2 ;;
        --target) [ $# -ge 2 ] || die "--target requires a path"; TARGET="$2"; shift 2 ;;
        --skip-build) SKIP_BUILD=1; shift ;;
        --skip-test) SKIP_TEST=1; shift ;;
        --restart) DO_RESTART=1; shift ;;
        --clean-legacy-streamscreen) CLEAN_LEGACY=1; shift ;;
        -h|--help) awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"; exit 0 ;;
        *) die "Unknown option: $1 (see --help)" ;;
    esac
done

[ "$(uname -s)" = "Linux" ] || die "install-linux.sh only supports Linux"

if [ ! -f "$BUILD_DIR/build.ninja" ] && [ ! -f "$BUILD_DIR/Makefile" ]; then
    cmake -S "$ROOT" \
          -B "$BUILD_DIR" \
          -G Ninja \
          -DCMAKE_BUILD_TYPE=Release \
          -DCMAKE_INSTALL_PREFIX="$HOME/.local" \
          -DSUNSHINE_ASSETS_DIR="share/sunbeam/assets" \
          -DBUILD_TESTS=ON
fi

stage_args=(--build-dir "$BUILD_DIR" --target "$TARGET")
[ "$SKIP_BUILD" = 1 ] && stage_args+=(--skip-build)
[ "$SKIP_TEST" = 1 ] && stage_args+=(--skip-test)
bash "$SCRIPT_DIR/stage.sh" "${stage_args[@]}"

# Ensure systemd user drop-in points to the installed Sunbeam binary.
dropin_dir="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/app-dev.lizardbyte.app.Sunshine.service.d"
dropin_file="$dropin_dir/sunbeam.conf"
mkdir -p "$dropin_dir"
cat > "$dropin_file" <<EOF
[Service]
ExecStart=
ExecStart=$TARGET
EOF
echo "Wrote systemd drop-in: $dropin_file"
if command -v systemctl >/dev/null 2>&1; then
    systemctl --user daemon-reload >/dev/null 2>&1 || true
fi

# Ensure KWin Wayland permission file grants screencast and fake_input.
kwin_desktop="${XDG_DATA_HOME:-$HOME/.local/share}/applications/dev.lizardbyte.app.Sunshine.kwin.desktop"
mkdir -p "$(dirname "$kwin_desktop")"
cat > "$kwin_desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Sunbeam KWin Screencast Permission
Comment=Allows Sunbeam to capture displays, create KDE virtual outputs, and warp cursor for Dual Cursor Memory
Exec=$TARGET
NoDisplay=true
X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1,org_kde_kwin_fake_input
EOF
echo "Wrote KWin permission desktop file: $kwin_desktop"

# Configure capture = kwin on KDE Wayland when capture is not already set.
conf_dir="${XDG_CONFIG_HOME:-$HOME/.config}/sunshine"
conf_file="$conf_dir/sunshine.conf"
mkdir -p "$conf_dir"
is_kde_wayland=0
if [ -n "${WAYLAND_DISPLAY:-}" ] && { echo "${XDG_CURRENT_DESKTOP:-}" | grep -qi "KDE" || [ -n "${KDE_FULL_SESSION:-}" ]; }; then
    is_kde_wayland=1
fi

python3 - "$conf_file" "$is_kde_wayland" "$CLEAN_LEGACY" <<'PY'
import json
import os
import sys

conf_path, is_kde_s, clean_legacy_s = sys.argv[1:4]
is_kde = is_kde_s == "1"
clean_legacy = clean_legacy_s == "1"

lines = []
if os.path.exists(conf_path):
    with open(conf_path, "r", encoding="utf-8") as f:
        lines = f.read().splitlines()

has_capture = any(line.split("=", 1)[0].strip() == "capture" for line in lines if "=" in line and not line.lstrip().startswith("#"))
changed = False

if is_kde and not has_capture:
    lines.append("capture = kwin")
    changed = True
    print("Added 'capture = kwin' to", conf_path)

if clean_legacy:
    new_lines = []
    for line in lines:
        if "=" in line and not line.lstrip().startswith("#"):
            k, v = line.split("=", 1)
            if k.strip() == "global_prep_cmd":
                try:
                    entries = json.loads(v.strip())
                    if isinstance(entries, list):
                        filtered = [
                            e for e in entries
                            if not (
                                isinstance(e, dict)
                                and (
                                    "stream-start.sh" in str(e.get("do", ""))
                                    or "stream-stop.sh" in str(e.get("undo", ""))
                                )
                            )
                        ]
                        if len(filtered) != len(entries):
                            changed = True
                            print("Removed legacy StreamScreen global_prep_cmd entry")
                            if filtered:
                                new_lines.append("global_prep_cmd = " + json.dumps(filtered, separators=(",", ":")))
                            continue
                except json.JSONDecodeError:
                    pass
        new_lines.append(line)
    lines = new_lines

if changed:
    tmp_path = conf_path + f".tmp.{os.getpid()}"
    with open(tmp_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + ("\n" if lines else ""))
    os.replace(tmp_path, conf_path)
PY

if [ "$DO_RESTART" = 1 ]; then
    log_file="${SUNSHINE_LOG:-$conf_dir/sunshine.log}"
    if pgrep -x "sunshine|sunbeam" >/dev/null 2>&1 && [ -f "$log_file" ]; then
        last_state="$(grep -E "CLIENT (CONNECTED|DISCONNECTED)" "$log_file" | tail -n 1 || true)"
        if echo "$last_state" | grep -q "CLIENT CONNECTED"; then
            echo "Refusing to restart: an active stream is connected. Use Moonbeam's Restart & Reconnect instead." >&2
            exit 1
        fi
    fi
    systemctl --user restart app-dev.lizardbyte.app.Sunshine.service
    echo "Restarted app-dev.lizardbyte.app.Sunshine.service"
fi

echo "Sunbeam Linux install complete."
