#!/usr/bin/env bash
# Install, update, or uninstall Sunbeam (Linux host) and Moonbeam (Android APK).
#
#   tools/install.sh [options]
#
# Options:
#   --dry-run                Show every step without modifying files, building, or touching services
#   --prefix <dir>           Install prefix for binary, assets, and desktop entry (default: $HOME/.local)
#   --build-dir <dir>        Sunbeam CMake build directory (default: <repo>/build)
#   --state-dir <dir>        Sunbeam state directory (default: $XDG_STATE_HOME/sunbeam or $HOME/.local/state/sunbeam;
#                            defaults to <prefix>/state/sunbeam when --prefix is set)
#   --systemd-dir <dir>      Systemd user unit directory (default: $XDG_CONFIG_HOME/systemd/user or $HOME/.config/systemd/user;
#                            defaults to <prefix>/config/systemd/user when --prefix is set)
#   --config-dir <dir>       Sunbeam/Sunshine config directory (default: $XDG_CONFIG_HOME/sunshine or $HOME/.config/sunshine)
#   --build-moonbeam         Build Moonbeam debug APK from a local checkout instead of downloading the official release
#   --moonbeam-dir <dir>     Moonbeam checkout path (implies --build-moonbeam; default: <repo>/../Moonbeam)
#   --moonbeam-abi <abis>    Limit Moonbeam NDK ABIs (implies --build-moonbeam; e.g. arm64-v8a)
#   --android-home <dir>     Android SDK directory for --build-moonbeam (default: ${ANDROID_HOME:-$HOME/Android/Sdk})
#   --no-sunbeam             Skip building and installing Sunbeam
#   --no-moonbeam            Skip downloading/building and installing Moonbeam
#   --no-service             Skip systemd user service actions (disable/enable/start/restart)
#   --restart                Restart sunbeam.service if already running (default: leave live streams running)
#   --skip-build             Skip CMake configure and build (stage existing build directory)
#   --skip-tests             Skip running Sunbeam unit tests during staging
#   --clean-legacy-streamscreen  Remove legacy StreamScreen stream-start.sh/stream-stop.sh entries from global_prep_cmd
#   --jobs <n>               Max parallel build jobs (default: 8)
#   --uninstall              Remove the service, binary, assets, state manifest, and KWin desktop entry
#   --purge-config           With --uninstall, also delete config and pairings (<config-dir>)
#   -h, --help               Show this help
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
NDK_VERSION="29.0.14206865"
MOONBEAM_FEED_URL="https://github.com/Conatoast/Moonbeam-Releases/releases/download/feed/updates.json"

PREFIX="$HOME/.local"
custom_prefix=0
BUILD_DIR="$ROOT/build"
STATE_DIR=""
SYSTEMD_DIR=""
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/sunshine"
MOONBEAM_DIR="$(cd "$ROOT/.." && pwd)/Moonbeam"
MOONBEAM_ABI=""
ANDROID_SDK="${ANDROID_HOME:-$HOME/Android/Sdk}"
JOBS=8

dry_run=0
do_sunbeam=1
do_moonbeam=1
build_moonbeam=0
do_service=1
do_restart=0
skip_build=0
skip_tests=0
clean_legacy_streamscreen=0
do_uninstall=0
purge_config=0

die() { echo "Error: $*" >&2; exit 1; }
step() { printf '\n==> %s\n' "$*"; }

run() {
    if [ "$dry_run" = 1 ]; then
        printf '  [dry-run] '
        printf '%q ' "$@"
        printf '\n'
    else
        "$@"
    fi
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) dry_run=1; shift ;;
        --prefix) [ $# -ge 2 ] || die "--prefix requires a path"; PREFIX="$2"; custom_prefix=1; shift 2 ;;
        --build-dir) [ $# -ge 2 ] || die "--build-dir requires a path"; BUILD_DIR="$2"; shift 2 ;;
        --state-dir) [ $# -ge 2 ] || die "--state-dir requires a path"; STATE_DIR="$2"; shift 2 ;;
        --systemd-dir) [ $# -ge 2 ] || die "--systemd-dir requires a path"; SYSTEMD_DIR="$2"; shift 2 ;;
        --config-dir) [ $# -ge 2 ] || die "--config-dir requires a path"; CONFIG_DIR="$2"; shift 2 ;;
        --build-moonbeam) build_moonbeam=1; shift ;;
        --moonbeam-dir) [ $# -ge 2 ] || die "--moonbeam-dir requires a path"; MOONBEAM_DIR="$2"; build_moonbeam=1; shift 2 ;;
        --moonbeam-abi) [ $# -ge 2 ] || die "--moonbeam-abi requires an ABI list"; MOONBEAM_ABI="$2"; build_moonbeam=1; shift 2 ;;
        --android-home) [ $# -ge 2 ] || die "--android-home requires a path"; ANDROID_SDK="$2"; shift 2 ;;
        --no-sunbeam) do_sunbeam=0; shift ;;
        --no-moonbeam) do_moonbeam=0; shift ;;
        --no-service) do_service=0; shift ;;
        --restart) do_restart=1; shift ;;
        --skip-build) skip_build=1; shift ;;
        --skip-tests) skip_tests=1; shift ;;
        --clean-legacy-streamscreen) clean_legacy_streamscreen=1; shift ;;
        --jobs) [ $# -ge 2 ] || die "--jobs requires a number"; JOBS="$2"; shift 2 ;;
        --uninstall) do_uninstall=1; shift ;;
        --purge-config) purge_config=1; shift ;;
        -h|--help) awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"; exit 0 ;;
        *) die "Unknown option: $1 (see --help)" ;;
    esac
done

[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "--jobs must be a positive integer"

if [ -z "$STATE_DIR" ]; then
    if [ "$custom_prefix" = 1 ]; then
        STATE_DIR="$PREFIX/state/sunbeam"
    else
        STATE_DIR="${SUNBEAM_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/sunbeam}"
    fi
fi
if [ -z "$SYSTEMD_DIR" ]; then
    if [ "$custom_prefix" = 1 ]; then
        SYSTEMD_DIR="$PREFIX/config/systemd/user"
    else
        SYSTEMD_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
    fi
fi

BIN_TARGET="$PREFIX/bin/sunbeam"
ASSETS_TARGET="$PREFIX/share/sunbeam/assets"
if [ "$custom_prefix" = 1 ]; then
    APPS_DIR="$PREFIX/share/applications"
else
    APPS_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
fi
KWIN_DESKTOP="$APPS_DIR/dev.lizardbyte.app.Sunshine.kwin.desktop"
UNIT_NAME="sunbeam.service"
UNIT_PATH="$SYSTEMD_DIR/$UNIT_NAME"

is_kde_session() {
    echo "${XDG_CURRENT_DESKTOP:-}" | grep -qi "KDE" || [ -n "${KDE_FULL_SESSION:-}" ]
}

is_kde_wayland() {
    [ -n "${WAYLAND_DISPLAY:-}" ] && is_kde_session
}

has_active_stream() {
    local log_file="${SUNSHINE_LOG:-$CONFIG_DIR/sunshine.log}"
    if pgrep -x "sunshine|sunbeam" >/dev/null 2>&1 && [ -f "$log_file" ]; then
        local last_state
        last_state="$(grep -E "CLIENT (CONNECTED|DISCONNECTED)" "$log_file" | tail -n 1 || true)"
        if echo "$last_state" | grep -q "CLIENT CONNECTED"; then
            return 0
        fi
    fi
    return 1
}

write_file() {
    local dest="$1"
    local content="$2"
    if [ "$dry_run" = 1 ]; then
        echo "  [dry-run] write $dest"
        return
    fi
    mkdir -p "$(dirname "$dest")"
    printf '%s' "$content" > "$dest"
}

check_packages() {
    step "Checking system packages"
    if ! command -v pacman >/dev/null 2>&1; then
        echo "  pacman not found; skipping Arch package check (ensure build/runtime deps from docs/sunbeam_install.md are installed)."
        return 0
    fi

    local -a pkgs=()
    if [ "$do_sunbeam" = 1 ]; then
        pkgs+=(
            at-spi2-core avahi cmake curl gcc git libcap libdrm libevdev
            libpipewire libpulse libva libx11 libxcb libxfixes libxrandr libxtst
            miniupnpc ninja nodejs npm numactl openssl opus pkgconf
            python python-jinja qt6-base qt6-svg shaderc vulkan-icd-loader wayland
        )
        if [ -e /dev/nvidia0 ] && [ ! -x /opt/cuda/bin/nvcc ]; then
            pkgs+=(cuda)
        fi
        if is_kde_session && ! command -v kscreen-doctor >/dev/null 2>&1; then
            pkgs+=(libkscreen)
        fi
    fi

    if [ "$do_moonbeam" = 1 ]; then
        if [ "$build_moonbeam" = 1 ]; then
            [ "$do_sunbeam" = 1 ] || pkgs+=(git)
        else
            [ "$do_sunbeam" = 1 ] || pkgs+=(curl python)
        fi
    fi

    local -a missing=()
    local p
    for p in "${pkgs[@]}"; do
        pacman -Q "$p" >/dev/null 2>&1 || missing+=("$p")
    done

    if [ "$do_moonbeam" = 1 ] && [ "$build_moonbeam" = 1 ] && ! command -v java >/dev/null 2>&1; then
        missing+=(jdk17-openjdk)
    fi

    if [ "${#missing[@]}" -gt 0 ]; then
        echo "  Missing packages: ${missing[*]}"
        echo "  Install them first with:"
        echo "    sudo pacman -S --needed ${missing[*]}"
        if [ "$dry_run" = 0 ]; then
            exit 1
        fi
    else
        echo "  All required system packages are installed."
    fi

    if [ "$do_moonbeam" = 1 ] && ! command -v adb >/dev/null 2>&1; then
        echo "  Optional: install android-tools for adb phone installation (sudo pacman -S --needed android-tools)."
    fi
}

webui_needs_build() {
    local marker="$BUILD_DIR/assets/web/index.html"
    [ -f "$marker" ] || return 0
    local f
    for f in "$ROOT/package.json" "$ROOT/package-lock.json" "$ROOT/vite.config.js"; do
        [ -f "$f" ] && [ "$f" -nt "$marker" ] && return 0
    done
    [ -n "$(find "$ROOT/src_assets/common/assets/web" -type f -newer "$marker" -print -quit 2>/dev/null)" ]
}

install_sunbeam() {
    step "Building and staging Sunbeam"
    if [ "$skip_build" = 1 ]; then
        echo "  Skipping CMake configure and build (--skip-build)."
    else
        if [ ! -f "$ROOT/third-party/lizardbyte-common/CMakeLists.txt" ]; then
            run git -C "$ROOT" submodule update --init --recursive --depth 1 third-party/lizardbyte-common
        else
            echo "  Submodule third-party/lizardbyte-common is ready."
        fi

        local -a cmake_args=(
            -S "$ROOT"
            -B "$BUILD_DIR"
            -DCMAKE_BUILD_TYPE=Release
            -DBUILD_DOCS=OFF
            -DBUILD_TESTS=ON
            -DCMAKE_INSTALL_PREFIX="$PREFIX"
            -DSUNSHINE_ASSETS_DIR="share/sunbeam/assets"
            -DSUNSHINE_EXECUTABLE_PATH="$BIN_TARGET"
        )
        if [ ! -f "$BUILD_DIR/CMakeCache.txt" ] && command -v ninja >/dev/null 2>&1; then
            cmake_args+=(-G Ninja)
        fi

        local -a cmake_env=()
        if [ -x /opt/cuda/bin/nvcc ]; then
            echo "  CUDA detected at /opt/cuda (NVENC enabled)."
            cmake_env=(CUDA_PATH=/opt/cuda)
            case ":$PATH:" in
                *:/opt/cuda/bin:*) ;;
                *) cmake_env+=("PATH=/opt/cuda/bin:$PATH") ;;
            esac
        else
            echo "  CUDA not found at /opt/cuda (building without CUDA/NVENC)."
            cmake_args+=(-DSUNSHINE_ENABLE_CUDA=OFF -DCUDA_FAIL_ON_MISSING=OFF)
        fi

        local need_configure=1
        if [ -f "$BUILD_DIR/CMakeCache.txt" ] \
            && grep -Fqx "CMAKE_INSTALL_PREFIX:PATH=$PREFIX" "$BUILD_DIR/CMakeCache.txt"; then
            need_configure=0
        fi
        if [ "$need_configure" = 1 ]; then
            run env -C "$ROOT" "${cmake_env[@]}" nice -n 10 cmake "${cmake_args[@]}"
        else
            echo "  CMake build directory already configured for $PREFIX."
        fi
        local -a build_targets=(sunshine test_sunshine)
        if webui_needs_build; then
            build_targets+=(web-ui)
        else
            echo "  Web UI is up to date (skipping npm ci / web-ui rebuild)."
        fi
        if [ -x "$ROOT/tools/sunbeam-build-run.sh" ]; then
            run env -C "$ROOT" "$ROOT/tools/sunbeam-build-run.sh" -- cmake --build "$BUILD_DIR" --target "${build_targets[@]}" -j "$JOBS"
        else
            run env -C "$ROOT" nice -n 10 cmake --build "$BUILD_DIR" --target "${build_targets[@]}" -j "$JOBS"
        fi
    fi

    local -a stage_args=(
        --skip-build
        --build-dir "$BUILD_DIR"
        --target "$BIN_TARGET"
        --assets-target "$ASSETS_TARGET"
    )
    [ "$skip_tests" = 1 ] && stage_args+=(--skip-test)
    run env "SUNBEAM_STATE_DIR=$STATE_DIR" "$ROOT/tools/stage.sh" "${stage_args[@]}"
}

setup_capture_and_input() {
    step "Configuring screen capture and input access"
    if [ -d "$APPS_DIR" ]; then
        local stale
        for stale in "$APPS_DIR"/dev.lizardbyte.app.Sunshine.kwin*.desktop; do
            [ -f "$stale" ] || continue
            [ "$stale" = "$KWIN_DESKTOP" ] && continue
            if grep -Fqx "Exec=$BIN_TARGET" "$stale" 2>/dev/null; then
                echo "  Removing duplicate KWin permission file: $stale"
                run rm -f "$stale"
            fi
        done
    fi

    local kwin_entry
    kwin_entry="[Desktop Entry]
Type=Application
Name=Sunbeam KWin Screencast Permission
Comment=Allows Sunbeam to capture displays, create KDE virtual outputs, and inject KWin input for Dual Cursor Memory and Isolated Desktop
Exec=$BIN_TARGET
NoDisplay=true
X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1,org_kde_kwin_fake_input
"
    write_file "$KWIN_DESKTOP" "$kwin_entry"
    if command -v kbuildsycoca6 >/dev/null 2>&1; then
        if [ "$dry_run" = 1 ]; then
            echo "  [dry-run] kbuildsycoca6"
        else
            kbuildsycoca6 >/dev/null 2>&1 || true
        fi
    fi
    echo "  KWin Wayland capture (.desktop permission): $KWIN_DESKTOP"
    echo "    Grants zkde_screencast_unstable_v1 and org_kde_kwin_fake_input (capture, virtual outputs, Dual Cursor Memory, Isolated Desktop)."
    echo "    Needs no sudo/setcap and survives staged updates because the binary stays at $BIN_TARGET."
    echo "  Optional KMS capture (pre-login / non-KWin): run after install and after each staged update"
    echo "  (replacing the binary clears file capabilities; leave unset to use KWin/Portal capture):"
    echo "    sudo setcap cap_sys_admin,cap_sys_nice+p $BIN_TARGET"

    if [ -f /usr/lib/udev/rules.d/60-sunshine.rules ] || [ -f /etc/udev/rules.d/60-sunshine.rules ]; then
        echo "  Input udev rules (60-sunshine.rules) are already installed."
    else
        echo "  Input udev rules not found (/dev/uinput, /dev/uhid). Run once with sudo:"
        echo "    sudo install -Dm644 $ROOT/src_assets/linux/misc/60-sunshine.rules /etc/udev/rules.d/60-sunshine.rules"
        echo "    sudo install -Dm644 $ROOT/src_assets/linux/misc/60-sunshine.conf /etc/modules-load.d/60-sunshine.conf"
        echo "    sudo udevadm control --reload-rules && sudo udevadm trigger && sudo modprobe uhid uinput"
    fi
}

setup_build_throttler() {
    step "Setting up stream-aware build throttler (sunbeam-build-run)"
    local build_run_src="$ROOT/tools/sunbeam-build-run.sh"
    local build_run_dst="$(dirname "$BIN_TARGET")/sunbeam-build-run"
    local slice_path="$SYSTEMD_DIR/sunbeam-builds.slice"

    if [ -f "$build_run_src" ]; then
        if [ "$dry_run" = 1 ]; then
            echo "  [dry-run] install -m 755 $build_run_src $build_run_dst"
        else
            mkdir -p "$(dirname "$build_run_dst")"
            local tmp_br="$build_run_dst.tmp.$$"
            cp "$build_run_src" "$tmp_br"
            chmod 755 "$tmp_br"
            mv -f "$tmp_br" "$build_run_dst"
        fi
        echo "  Installed stream-aware build runner: $build_run_dst"
    fi

    local slice_content="[Unit]
Description=Sunbeam Stream-Aware Build Slice (auto-throttles while streaming)

[Slice]
CPUAccounting=yes
IOAccounting=yes
"
    write_file "$slice_path" "$slice_content"
    echo "  Wrote systemd build slice: $slice_path"
    if [ "$do_service" = 1 ] && command -v systemctl >/dev/null 2>&1; then
        run systemctl --user daemon-reload
    fi
}

setup_service() {
    step "Setting up systemd user service ($UNIT_NAME)"
    local unit_content
    unit_content="[Unit]
Description=Sunbeam self-hosted game stream host
StartLimitIntervalSec=500
StartLimitBurst=5
After=graphical-session.target xdg-desktop-autostart.target xdg-desktop-portal.service

[Service]
ExecStartPre=/bin/sleep 5
ExecStart=$BIN_TARGET
Restart=on-failure
RestartSec=5s

[Install]
WantedBy=graphical-session.target
"
    write_file "$UNIT_PATH" "$unit_content"

    if [ "$do_service" = 0 ]; then
        echo "  Skipping systemctl actions (--no-service). Unit written to $UNIT_PATH."
        return 0
    fi

    if ! command -v systemctl >/dev/null 2>&1; then
        echo "  systemctl not found; start Sunbeam manually with: $BIN_TARGET"
        return 0
    fi

    local stock
    local deferred_handover=0
    for stock in app-dev.lizardbyte.app.Sunshine.service sunshine.service; do
        if systemctl --user is-active "$stock" >/dev/null 2>&1 && has_active_stream; then
            echo "  Warning: $stock is active with a connected stream; skipping handover to avoid interrupting the live stream." >&2
            echo "  The update is staged in $STATE_DIR/staged-update.json — use Moonbeam's Restart & Reconnect," >&2
            echo "  or re-run this installer after disconnecting to switch to $UNIT_NAME." >&2
            deferred_handover=1
            continue
        fi
        if systemctl --user is-enabled "$stock" >/dev/null 2>&1 || systemctl --user is-active "$stock" >/dev/null 2>&1; then
            echo "  Disabling stock Sunshine unit ($stock) so it does not conflict with Sunbeam."
            run systemctl --user disable --now "$stock"
        fi
    done

    run systemctl --user daemon-reload
    if [ "$deferred_handover" = 1 ]; then
        return 0
    fi
    if systemctl --user is-active "$UNIT_NAME" >/dev/null 2>&1; then
        if [ "$do_restart" = 1 ]; then
            if has_active_stream; then
                echo "Refusing to restart: an active stream is connected. Use Moonbeam's Restart & Reconnect instead." >&2
                exit 1
            fi
            run systemctl --user restart "$UNIT_NAME"
        else
            echo "  $UNIT_NAME is already running; not restarting to avoid interrupting a live stream."
            echo "  The update is staged in $STATE_DIR/staged-update.json — apply it from Moonbeam's update sheet,"
            echo "  on the next restart, or re-run with --restart (or: systemctl --user restart $UNIT_NAME)."
        fi
    else
        run systemctl --user enable --now "$UNIT_NAME"
    fi
}

detect_tailscale_ip() {
    local ip=""
    if command -v tailscale >/dev/null 2>&1; then
        ip="$(tailscale ip -4 2>/dev/null | head -n 1 || true)"
    fi
    if [ -z "$ip" ] && command -v ip >/dev/null 2>&1; then
        ip="$(ip -4 -o addr show dev tailscale0 scope global 2>/dev/null | awk '{sub(/\/.*/, "", $4); print $4; exit}' || true)"
    fi
    printf '%s' "$ip"
}

detect_lan_ip() {
    local ts_ip="${1:-}"
    local ip=""
    if command -v ip >/dev/null 2>&1; then
        ip="$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{for (i=1; i<=NF; i++) if ($i=="src") {print $(i+1); exit}}' || true)"
        if [ -z "$ip" ] || [ "$ip" = "$ts_ip" ]; then
            ip="$(ip -4 -o addr show scope global 2>/dev/null | awk -v ts="$ts_ip" '$2 !~ /^(lo|tailscale|docker|br-|virbr|veth)/ {sub(/\/.*/, "", $4); if ($4 != ts) {print $4; exit}}' || true)"
        fi
    fi
    printf '%s' "$ip"
}

configure_config() {
    step "Configuring Sunbeam settings, pairings, and web UI origins"
    if [ -f "$CONFIG_DIR/sunshine_state.json" ] || [ -f "$CONFIG_DIR/sunshine.conf" ]; then
        echo "  Existing Sunshine config/pairings found in $CONFIG_DIR."
        echo "  Sunbeam reads $CONFIG_DIR directly, so existing settings and pairings carry over unchanged."
    else
        echo "  No existing config in $CONFIG_DIR; Sunbeam will create it on first start (web UI: https://localhost:47990)."
    fi

    local ts_ip lan_ip
    ts_ip="$(detect_tailscale_ip)"
    lan_ip="$(detect_lan_ip "$ts_ip")"

    local -a ips=()
    [ -n "$ts_ip" ] && ips+=("$ts_ip")
    [ -n "$lan_ip" ] && [ "$lan_ip" != "$ts_ip" ] && ips+=("$lan_ip")
    if [ "${#ips[@]}" -eq 0 ]; then
        echo "  No LAN or Tailscale IPv4 address detected; leaving csrf_allowed_origins unchanged."
    fi

    local kde_wayland=0
    if is_kde_wayland; then
        kde_wayland=1
    fi

    local py="python3"
    command -v "$py" >/dev/null 2>&1 || py="python"
    if ! command -v "$py" >/dev/null 2>&1; then
        echo "  python3 not found; skipping sunshine.conf updates in $CONFIG_DIR/sunshine.conf."
        return 0
    fi

    "$py" - "$CONFIG_DIR/sunshine.conf" "$dry_run" "$kde_wayland" "$clean_legacy_streamscreen" "${ips[@]}" <<'PY'
import json
import os
import sys

conf_path = sys.argv[1]
dry_run = sys.argv[2] == "1"
is_kde_wayland = sys.argv[3] == "1"
clean_legacy = sys.argv[4] == "1"
ips = sys.argv[5:]

lines = []
if os.path.isfile(conf_path):
    with open(conf_path, "r", encoding="utf-8") as f:
        lines = f.read().splitlines()

changed = False

# 1. Default to capture = kwin on KDE Wayland when capture is not already set.
has_capture = False
port = 47989
csrf_idx = None
existing_origins = []
for i, raw in enumerate(lines):
    s = raw.strip()
    if not s or s.startswith("#") or "=" not in s:
        continue
    key, val = (p.strip() for p in s.split("=", 1))
    if key == "capture":
        has_capture = True
    elif key == "port":
        try:
            port = int(val)
        except ValueError:
            pass
    elif key == "csrf_allowed_origins":
        csrf_idx = i
        existing_origins = [item.strip() for item in val.split(",") if item.strip()]

if is_kde_wayland and not has_capture:
    lines.append("capture = kwin")
    changed = True
    prefix = "[dry-run] " if dry_run else ""
    print(f"  {prefix}Add 'capture = kwin' to {conf_path} (KDE Wayland virtual display default)")

# 2. Optional legacy StreamScreen global_prep_cmd cleanup.
if clean_legacy:
    new_lines = []
    removed_legacy = False
    for raw in lines:
        s = raw.strip()
        if s and not s.startswith("#") and "=" in s:
            k, v = s.split("=", 1)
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
                            removed_legacy = True
                            prefix = "[dry-run] " if dry_run else ""
                            print(f"  {prefix}Remove legacy StreamScreen entry from global_prep_cmd in {conf_path}")
                            if filtered:
                                new_lines.append("global_prep_cmd = " + json.dumps(filtered, separators=(",", ":")))
                            continue
                except json.JSONDecodeError:
                    pass
        new_lines.append(raw)
    if removed_legacy:
        lines = new_lines

# 3. Merge LAN and Tailscale origins into csrf_allowed_origins.
if ips:
    web_port = port + 1
    candidates = [f"https://{ip}:{web_port}" for ip in ips]
    merged = list(existing_origins)
    added = []
    for origin in candidates:
        if origin not in merged:
            merged.append(origin)
            added.append(origin)

    if not added:
        print(f"  csrf_allowed_origins already allows: {', '.join(candidates)}")
    else:
        new_line = f"csrf_allowed_origins = {','.join(merged)}"
        changed = True
        if dry_run:
            print(f"  [dry-run] update {conf_path}: add to csrf_allowed_origins: {', '.join(added)}")
            print(f"  [dry-run]   -> {new_line}")
        else:
            if csrf_idx is not None:
                lines[csrf_idx] = new_line
            else:
                lines.append(new_line)
            print(f"  Updated {conf_path}: added to csrf_allowed_origins: {', '.join(added)}")

if changed and not dry_run:
    os.makedirs(os.path.dirname(conf_path), exist_ok=True)
    tmp_path = f"{conf_path}.tmp.{os.getpid()}"
    with open(tmp_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + ("\n" if lines else ""))
    os.replace(tmp_path, conf_path)
PY
}

deliver_moonbeam_apk() {
    local apk="$1"
    local pkg_id="$2"
    echo "  APK: $apk"

    if command -v adb >/dev/null 2>&1; then
        local -a devices=()
        mapfile -t devices < <(adb devices 2>/dev/null | awk 'NR > 1 && $2 == "device" { print $1 }')
        if [ "${#devices[@]}" -eq 1 ]; then
            local dev="${devices[0]}"
            echo "  Connected Android device: $dev"
            if [ "$dry_run" = 1 ]; then
                run adb -s "$dev" install -r "$apk"
                return 0
            fi
            local out status=0
            out="$(adb -s "$dev" install -r "$apk" 2>&1)" || status=$?
            [ -n "$out" ] && printf '%s\n' "$out"
            if [ "$status" -eq 0 ]; then
                return 0
            fi
            if printf '%s' "$out" | grep -qE 'INSTALL_FAILED_UPDATE_INCOMPATIBLE|INSTALL_PARSE_FAILED_INCONSISTENT_CERTIFICATES|signatures do not match'; then
                echo "Error: Android refused to install $pkg_id over the existing app because it was signed with a different key." >&2
                echo "Uninstall the existing app first (note: its pairings and settings are removed with it):" >&2
                echo "  adb -s $dev uninstall $pkg_id" >&2
                echo "Then install the new APK:" >&2
                echo "  adb -s $dev install -r $apk" >&2
            fi
            exit "$status"
        elif [ "${#devices[@]}" -gt 1 ]; then
            echo "  Multiple Android devices connected; install manually to the target phone:"
            local d
            for d in "${devices[@]}"; do
                echo "    adb -s $d install -r $apk"
            done
            return 0
        fi
    fi

    echo "  No Android phone connected via adb. To install on your phone:"
    echo "    1. Connect over USB (USB debugging on) or Wireless debugging:"
    echo "         adb pair <phone-ip>:<pair-port>"
    echo "         adb connect <phone-ip>:<port>"
    echo "    2. Run:"
    echo "         adb install -r $apk"
    echo "    (Or copy the APK to the phone and open it to install.)"
}

download_moonbeam() {
    step "Downloading official Moonbeam Android APK"
    local py="python3"
    command -v "$py" >/dev/null 2>&1 || py="python"
    command -v curl >/dev/null 2>&1 || die "curl is required to download Moonbeam"
    command -v "$py" >/dev/null 2>&1 || die "python3 (or python) is required to read the Moonbeam release feed"

    local feed_json=""
    if ! feed_json="$(curl -fsSL "$MOONBEAM_FEED_URL" 2>/dev/null)"; then
        if [ "$dry_run" = 1 ]; then
            echo "  [dry-run] fetch $MOONBEAM_FEED_URL (could not reach feed right now)"
            echo "  [dry-run] download stable APK into $STATE_DIR/downloads/, verify sha256, and install via adb"
            return 0
        fi
        die "Failed to fetch Moonbeam release feed: $MOONBEAM_FEED_URL"
    fi

    local parsed
    if ! parsed="$(printf '%s' "$feed_json" | "$py" -c '
import json, sys
data = json.load(sys.stdin)
entry = data.get("stable")
if not isinstance(entry, dict):
    sys.exit("Moonbeam feed has no stable entry")
for k in ("versionName", "apkUrl", "sha256"):
    v = entry.get(k)
    if not isinstance(v, str) or not v.strip():
        sys.exit(f"Moonbeam feed stable.{k} is missing")
    print(v.strip())
' 2>&1)"; then
        die "Failed to parse Moonbeam feed: $parsed"
    fi
    local -a meta=()
    mapfile -t meta <<< "$parsed"
    if [ "${#meta[@]}" -ne 3 ] || [ -z "${meta[0]}" ] || [ -z "${meta[1]}" ] || [ -z "${meta[2]}" ]; then
        die "Failed to parse Moonbeam feed: expected 3 fields, got ${#meta[@]}"
    fi
    local version="${meta[0]}"
    local apk_url="${meta[1]}"
    local expected_sha="${meta[2],,}"
    local dl_dir="$STATE_DIR/downloads"
    local apk_name="${apk_url##*/}"
    [ -n "$apk_name" ] || apk_name="moonbeam-${version}-nonRoot-release.apk"
    local apk="$dl_dir/$apk_name"

    echo "  Official release: Moonbeam $version (com.joshpefinis.moonbeam, signed by Josh's release key)"
    echo "  Feed: $MOONBEAM_FEED_URL"

    if [ "$dry_run" = 1 ]; then
        run mkdir -p "$dl_dir"
        run curl -fsSL -o "$apk" "$apk_url"
        echo "  [dry-run] verify sha256 == $expected_sha"
    elif [ -f "$apk" ] && [ "$(sha256sum "$apk" | awk '{print tolower($1)}')" = "$expected_sha" ]; then
        echo "  Already downloaded and verified (sha256 matches)."
    else
        mkdir -p "$dl_dir"
        local tmp_apk="$apk.tmp.$$"
        rm -f "$tmp_apk"
        curl -fL --progress-bar -o "$tmp_apk" "$apk_url"
        local actual_sha
        actual_sha="$(sha256sum "$tmp_apk" | awk '{print tolower($1)}')"
        if [ "$actual_sha" != "$expected_sha" ]; then
            rm -f "$tmp_apk"
            die "Moonbeam APK checksum mismatch: expected $expected_sha, got $actual_sha"
        fi
        mv -f "$tmp_apk" "$apk"
        echo "  Verified sha256: $actual_sha"
    fi

    if [ "$dry_run" = 0 ]; then
        local old_apk
        for old_apk in "$dl_dir"/moonbeam-*.apk; do
            [ -f "$old_apk" ] || continue
            [ "$old_apk" = "$apk" ] && continue
            rm -f "$old_apk"
        done
    fi

    deliver_moonbeam_apk "$apk" "com.joshpefinis.moonbeam"
}

build_moonbeam_from_source() {
    step "Building Moonbeam Debug APK from checkout"
    if [ ! -x "$MOONBEAM_DIR/gradlew" ] || [ ! -f "$MOONBEAM_DIR/app/build.gradle" ]; then
        die "Moonbeam checkout not found at $MOONBEAM_DIR (pass --moonbeam-dir <path>, omit --build-moonbeam for the official release, or pass --no-moonbeam)"
    fi

    local ndk_dir="$ANDROID_SDK/ndk/$NDK_VERSION"
    if [ ! -d "$ANDROID_SDK" ] || [ ! -d "$ndk_dir" ]; then
        echo "  Android SDK ($ANDROID_SDK) or NDK $NDK_VERSION ($ndk_dir) is missing."
        echo "  Set ANDROID_HOME or pass --android-home <dir> once NDK $NDK_VERSION is installed."
        [ "$dry_run" = 1 ] || exit 1
    else
        echo "  Android SDK: $ANDROID_SDK (NDK $NDK_VERSION found)"
    fi

    if [ ! -f "$MOONBEAM_DIR/app/src/main/jni/moonlight-core/moonlight-common-c/src/Limelight.h" ]; then
        run git -C "$MOONBEAM_DIR" submodule update --init --recursive --depth 1
    else
        echo "  Moonbeam submodule moonlight-common-c is ready."
    fi

    # nonRootDebug uses applicationIdSuffix ".debug" (com.joshpefinis.moonbeam.debug, "Moonbeam (Debug)"),
    # so a local build signed with ~/.android/debug.keystore sits beside the official release without clashing.
    local -a gradle_args=(
        -p "$MOONBEAM_DIR" assembleNonRootDebug
        "--max-workers=$JOBS" "-Porg.gradle.workers.max=$JOBS"
    )
    if [ -n "$MOONBEAM_ABI" ]; then
        echo "  Limiting Moonbeam ABIs to: $MOONBEAM_ABI"
        gradle_args+=("-PmoonbeamAbis=$MOONBEAM_ABI")
    fi
    run env "ANDROID_HOME=$ANDROID_SDK" nice -n 10 "$MOONBEAM_DIR/gradlew" "${gradle_args[@]}"

    local apk="$MOONBEAM_DIR/app/build/outputs/apk/nonRoot/debug/app-nonRoot-debug.apk"
    deliver_moonbeam_apk "$apk" "com.joshpefinis.moonbeam.debug"
}

install_moonbeam() {
    if [ "$build_moonbeam" = 1 ]; then
        build_moonbeam_from_source
    else
        download_moonbeam
    fi
}

uninstall_sunbeam() {
    step "Uninstalling Sunbeam"
    if [ "$do_service" = 1 ] && command -v systemctl >/dev/null 2>&1; then
        if systemctl --user is-enabled "$UNIT_NAME" >/dev/null 2>&1 || systemctl --user is-active "$UNIT_NAME" >/dev/null 2>&1; then
            run systemctl --user disable --now "$UNIT_NAME"
        fi
    fi

    if [ -e "$UNIT_PATH" ] || [ -e "$SYSTEMD_DIR/sunbeam-builds.slice" ]; then
        run rm -f "$UNIT_PATH" "$SYSTEMD_DIR/sunbeam-builds.slice"
        if [ "$do_service" = 1 ] && command -v systemctl >/dev/null 2>&1; then
            run systemctl --user daemon-reload
        fi
    fi

    run rm -f "$BIN_TARGET" "$(dirname "$BIN_TARGET")/sunbeam-build-run" "$KWIN_DESKTOP" "$STATE_DIR/staged-update.json"
    run rm -rf "$ASSETS_TARGET" "$STATE_DIR/downloads"

    # Remove any temporary KWin permission files created by kwingrab.cpp for this binary.
    if [ -d "$APPS_DIR" ]; then
        local f
        for f in "$APPS_DIR"/dev.lizardbyte.app.Sunshine.kwin*.desktop; do
            [ -f "$f" ] || continue
            if grep -Fqx "Exec=$BIN_TARGET" "$f" 2>/dev/null; then
                run rm -f "$f"
            fi
        done
    fi

    if [ "$dry_run" = 0 ]; then
        rmdir "$PREFIX/share/sunbeam" 2>/dev/null || true
        rmdir "$STATE_DIR" 2>/dev/null || true
    fi

    if [ "$purge_config" = 1 ]; then
        echo "  Removing config and pairings (--purge-config): $CONFIG_DIR"
        run rm -rf "$CONFIG_DIR"
    else
        echo "  Kept config and pairings in $CONFIG_DIR (pass --purge-config to remove them)."
    fi
}

if [ "$do_uninstall" = 1 ]; then
    uninstall_sunbeam
    exit 0
fi

check_packages
if [ "$do_sunbeam" = 1 ]; then
    install_sunbeam
    setup_capture_and_input
    configure_config
    setup_build_throttler
    setup_service
fi
if [ "$do_moonbeam" = 1 ]; then
    install_moonbeam
fi

step "Done"
