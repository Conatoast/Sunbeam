#!/usr/bin/env bash
# Build, test, and atomically stage a Sunbeam host binary for zero-downtime updates.
#
#   tools/stage.sh [options]
#
# Options:
#   --bump <kind>       Bump sunbeam-version.properties before staging:
#                         beta        (increment beta, or bump patch and start beta.1 if stable)
#                         minor-beta  (increment minor, patch=0, beta=1)
#                         major-beta  (increment major, minor=0, patch=0, beta=1)
#                         patch       (increment patch, or promote beta to stable)
#                         minor       (increment minor, patch=0, beta=0)
#                         major       (increment major, minor=0, patch=0, beta=0)
#                         stable      (set beta=0 on current version)
#   --notes "<text>"    Release notes shown in Moonbeam's update sheet
#   --notes-file <f>    Read release notes from file
#   --target <path>       Staged binary path (default: $HOME/.local/bin/sunbeam)
#   --assets-target <dir> Staged assets directory (default: $HOME/.local/share/sunbeam/assets)
#   --build-dir <dir>     CMake build directory (default: Sunbeam/build)
#   --skip-build        Skip building sunshine and test_sunbeam
#   --skip-test         Skip running Sunbeam unit tests
#   --anyway            Build with full CPU cores even while sunshine is running
#   -h, --help          Show this help
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$ROOT/build"
VER_FILE="$ROOT/sunbeam-version.properties"
STATE_DIR="${SUNBEAM_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/sunbeam}"
TARGET="$HOME/.local/bin/sunbeam"
ASSETS_TARGET="${XDG_DATA_HOME:-$HOME/.local/share}/sunbeam/assets"

bump=""
notes=""
notes_file=""
skip_build=0
skip_test=0
anyway=0

die() {
    echo "Error: $*" >&2
    exit 1
}

while [ $# -gt 0 ]; do
    case "$1" in
        --bump) [ $# -ge 2 ] || die "--bump requires an argument"; bump="$2"; shift 2 ;;
        --notes) [ $# -ge 2 ] || die "--notes requires an argument"; notes="$2"; shift 2 ;;
        --notes-file) [ $# -ge 2 ] || die "--notes-file requires a path"; notes_file="$2"; shift 2 ;;
        --target) [ $# -ge 2 ] || die "--target requires a path"; TARGET="$2"; shift 2 ;;
        --assets-target) [ $# -ge 2 ] || die "--assets-target requires a directory"; ASSETS_TARGET="$2"; shift 2 ;;
        --build-dir) [ $# -ge 2 ] || die "--build-dir requires a path"; BUILD_DIR="$2"; shift 2 ;;
        --skip-build) skip_build=1; shift ;;
        --skip-test) skip_test=1; shift ;;
        --anyway) anyway=1; shift ;;
        -h|--help) awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"; exit 0 ;;
        *) die "Unknown option: $1 (see --help)" ;;
    esac
done

if [ -n "$notes_file" ]; then
    [ -f "$notes_file" ] || die "Notes file not found: $notes_file"
    notes="$(cat "$notes_file")"
fi

[ -f "$VER_FILE" ] || die "Missing $VER_FILE"

PYTHON="python3"
command -v "$PYTHON" >/dev/null 2>&1 || PYTHON="python"
command -v "$PYTHON" >/dev/null 2>&1 || die "python3 (or python) is required by tools/stage.sh"

if [ -n "$bump" ]; then
    "$PYTHON" - "$VER_FILE" "$bump" <<'PY'
import sys

path, kind = sys.argv[1], sys.argv[2]
props = {}
with open(path, "r", encoding="utf-8") as f:
    for line in f:
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        props[k.strip()] = int(v.strip())

major = props.get("major", 0)
minor = props.get("minor", 0)
patch = props.get("patch", 0)
beta = props.get("beta", 0)

if kind == "beta":
    if beta > 0:
        beta += 1
    else:
        patch += 1
        beta = 1
elif kind == "minor-beta":
    minor += 1
    patch = 0
    beta = 1
elif kind == "major-beta":
    major += 1
    minor = 0
    patch = 0
    beta = 1
elif kind == "patch":
    if beta > 0:
        beta = 0
    else:
        patch += 1
elif kind == "minor":
    minor += 1
    patch = 0
    beta = 0
elif kind == "major":
    major += 1
    minor = 0
    patch = 0
    beta = 0
elif kind == "stable":
    beta = 0
else:
    sys.stderr.write(f"Unknown bump kind: {kind} (expected beta, minor-beta, major-beta, stable, patch, minor, major)\n")
    sys.exit(1)

with open(path, "w", encoding="utf-8") as f:
    f.write(f"major={major}\nminor={minor}\npatch={patch}\nbeta={beta}\n")
PY
fi

VERSION="$("$PYTHON" - "$VER_FILE" <<'PY'
import sys

props = {}
with open(sys.argv[1], "r", encoding="utf-8") as f:
    for line in f:
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        props[k.strip()] = int(v.strip())

major = props.get("major", 0)
minor = props.get("minor", 0)
patch = props.get("patch", 0)
beta = props.get("beta", 0)
print(f"{major}.{minor}.{patch}-beta.{beta}" if beta > 0 else f"{major}.{minor}.{patch}")
PY
)"

if [ "$skip_build" = 0 ]; then
    [ -d "$BUILD_DIR" ] || die "Build directory not found: $BUILD_DIR"
    if [ "$anyway" = 0 ] && [ "$(uname -s)" = "Linux" ] && [ -x "$SCRIPT_DIR/sunbeam-build-run.sh" ]; then
        "$SCRIPT_DIR/sunbeam-build-run.sh" -- cmake --build "$BUILD_DIR" --target sunshine test_sunbeam
    elif [ "$anyway" = 0 ] && pgrep -x "sunshine|sunbeam" >/dev/null 2>&1; then
        echo "Sunbeam/Sunshine running: building throttled (-j 2, nice -n 19)..."
        nice -n 19 cmake --build "$BUILD_DIR" --target sunshine test_sunbeam -j 2
    else
        cmake --build "$BUILD_DIR" --target sunshine test_sunbeam
    fi
fi

# Sync built assets (dereferencing symlinks such as shaders) before running tests so
# asset-checking unit tests verify the installed runtime directory.
[ -d "$BUILD_DIR/assets" ] || die "Missing built assets directory: $BUILD_DIR/assets"
[ -d "$BUILD_DIR/assets/shaders/opengl" ] || die "Missing OpenGL shaders in $BUILD_DIR/assets/shaders/opengl"
mkdir -p "$(dirname "$ASSETS_TARGET")"
tmp_assets="$ASSETS_TARGET.tmp.$$"
old_assets="$ASSETS_TARGET.old.$$"
rm -rf "$tmp_assets" "$old_assets"
cp -rL "$BUILD_DIR/assets" "$tmp_assets"
if [ -e "$ASSETS_TARGET" ]; then
    mv "$ASSETS_TARGET" "$old_assets"
fi
mv "$tmp_assets" "$ASSETS_TARGET"
rm -rf "$old_assets"

if [ "$skip_test" = 0 ]; then
    if [ -x "$BUILD_DIR/tests/test_sunbeam" ]; then
        "$BUILD_DIR/tests/test_sunbeam"
    elif [ -x "$BUILD_DIR/tests/test_sunshine" ]; then
        "$BUILD_DIR/tests/test_sunshine" --gtest_filter="SunbeamTextInputTests.*:SunbeamUpdateTests.*:SunbeamTrayTests.*:SunbeamSettingsTests.*:SunbeamAppsTests.*:SunbeamWindowPlacementTests.*:SunbeamCursorFxTests.*:SunbeamVirtualDisplayTests.*:SunbeamIsolatedSessionTests.*"
    else
        die "Missing test binary: $BUILD_DIR/tests/test_sunbeam (or $BUILD_DIR/tests/test_sunshine)"
    fi
fi

SRC_BIN="$BUILD_DIR/sunshine"
[ -x "$SRC_BIN" ] || die "Built binary not found: $SRC_BIN"

mkdir -p "$(dirname "$TARGET")"
tmp_bin="$TARGET.tmp.$$"
cp "$SRC_BIN" "$tmp_bin"
chmod 755 "$tmp_bin"
mv -f "$tmp_bin" "$TARGET"

# Ensure KDE/KWin Wayland screencast + virtual-output + fake_input permission desktop file exists for $TARGET.
if [ "$(uname -s)" = "Linux" ]; then
    apps_dir="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
    kwin_desktop="$apps_dir/dev.lizardbyte.app.Sunshine.kwin.desktop"
    mkdir -p "$apps_dir"
    for stale in "$apps_dir"/dev.lizardbyte.app.Sunshine.kwin*.desktop; do
        [ -e "$stale" ] || continue
        [ "$stale" = "$kwin_desktop" ] && continue
        exec_line="$(awk -F= '/^Exec=/{print $2; exit}' "$stale" 2>/dev/null || true)"
        if [ -n "$exec_line" ] && { [ ! -e "$exec_line" ] || [ "$exec_line" = "$TARGET" ]; }; then
            rm -f "$stale"
        fi
    done
    cat > "$kwin_desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Sunbeam KWin Screencast Permission
Comment=Allows Sunbeam to capture displays, create KDE virtual outputs, and inject KWin input for Dual Cursor Memory and Isolated Desktop
Exec=$TARGET
NoDisplay=true
X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1,org_kde_kwin_fake_input
EOF
    if command -v kbuildsycoca6 >/dev/null 2>&1; then
        kbuildsycoca6 >/dev/null 2>&1 || true
    fi

    # Sync stream-aware dynamic build runner and systemd user slice.
    build_run_src="$SCRIPT_DIR/sunbeam-build-run.sh"
    build_run_dst="$(dirname "$TARGET")/sunbeam-build-run"
    if [ -f "$build_run_src" ]; then
        tmp_br="$build_run_dst.tmp.$$"
        cp "$build_run_src" "$tmp_br"
        chmod 755 "$tmp_br"
        mv -f "$tmp_br" "$build_run_dst"
    fi
    slice_dir="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
    slice_file="$slice_dir/sunbeam-builds.slice"
    if [ ! -f "$slice_file" ]; then
        mkdir -p "$slice_dir"
        cat > "$slice_file" <<EOF
[Unit]
Description=Sunbeam Stream-Aware Build Slice (auto-throttles while streaming)

[Slice]
CPUAccounting=yes
IOAccounting=yes
EOF
        if command -v systemctl >/dev/null 2>&1; then
            systemctl --user daemon-reload >/dev/null 2>&1 || true
        fi
    fi
fi

SHA256="$(sha256sum "$TARGET" | awk '{print $1}')"
COMMIT="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo "unknown")"
STAGED_AT="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

mkdir -p "$STATE_DIR"
manifest_path="$STATE_DIR/staged-update.json"
tmp_manifest="$manifest_path.tmp.$$"

"$PYTHON" - "$tmp_manifest" "$VERSION" "$COMMIT" "$notes" "$TARGET" "$SHA256" "$STAGED_AT" <<'PY'
import json
import sys

out_path, version, commit, notes, target, sha256, staged_at = sys.argv[1:8]
payload = {
    "version": version,
    "commit": commit,
    "notes": notes,
    "binaryPath": target,
    "sha256": sha256,
    "stagedAt": staged_at,
}
with open(out_path, "w", encoding="utf-8") as f:
    json.dump(payload, f, indent=2)
    f.write("\n")
PY
mv -f "$tmp_manifest" "$manifest_path"

echo "Staged Sunbeam $VERSION ($COMMIT)"
echo "  Binary:   $TARGET"
echo "  Assets:   $ASSETS_TARGET"
echo "  SHA-256:  $SHA256"
echo "  Manifest: $manifest_path"
