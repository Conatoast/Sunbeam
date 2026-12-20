#!/usr/bin/env bash
# Run a build command inside a systemd user slice (sunbeam-builds.slice) and dynamically
# throttle/unthrottle CPUQuota, CPUWeight, and IOWeight live as Sunbeam/Sunshine streams
# connect and disconnect.
#
#   sunbeam-build-run [options] -- <command> [args...]
#
# Options:
#   --quota <pct>       CPUQuota while streaming (default: $SUNBEAM_BUILD_CPU_QUOTA or 25% of cores (200%-800%))
#   --weight <n>        CPUWeight while streaming (default: $SUNBEAM_BUILD_CPU_WEIGHT or 10)
#   --io-weight <n>     IOWeight while streaming (default: $SUNBEAM_BUILD_IO_WEIGHT or 10)
#   --poll <sec>        Poll interval in seconds (default: $SUNBEAM_BUILD_POLL_SECONDS or 1)
#   --anyway            Run unthrottled without modifying the build slice
#   --no-throttle       Alias for --anyway
#   --quiet             Suppress transition log messages
#   --status            Print detected stream state and live slice properties, then exit
#   -h, --help          Show this help
set -euo pipefail

default_streaming_quota() {
    local cpus
    cpus="$(nproc 2>/dev/null || echo 4)"
    local cores=$(( (cpus + 2) / 4 ))
    if [ "$cores" -lt 2 ]; then
        cores=2
    elif [ "$cores" -gt 8 ]; then
        cores=8
    fi
    printf '%s%%\n' "$(( cores * 100 ))"
}

SLICE="sunbeam-builds.slice"
QUOTA="${SUNBEAM_BUILD_CPU_QUOTA:-$(default_streaming_quota)}"
WEIGHT="${SUNBEAM_BUILD_CPU_WEIGHT:-10}"
IO_WEIGHT="${SUNBEAM_BUILD_IO_WEIGHT:-10}"
POLL="${SUNBEAM_BUILD_POLL_SECONDS:-1}"
NO_THROTTLE=0
QUIET=0
SHOW_STATUS=0

die() {
    echo "Error: $*" >&2
    exit 1
}

log_msg() {
    if [ "$QUIET" = 0 ]; then
        echo "[sunbeam-build-run] $*" >&2
    fi
}

while [ $# -gt 0 ]; do
    case "$1" in
        --quota) [ $# -ge 2 ] || die "--quota requires a value"; QUOTA="$2"; shift 2 ;;
        --weight) [ $# -ge 2 ] || die "--weight requires a value"; WEIGHT="$2"; shift 2 ;;
        --io-weight) [ $# -ge 2 ] || die "--io-weight requires a value"; IO_WEIGHT="$2"; shift 2 ;;
        --poll) [ $# -ge 2 ] || die "--poll requires a value"; POLL="$2"; shift 2 ;;
        --anyway|--no-throttle) NO_THROTTLE=1; shift ;;
        --quiet) QUIET=1; shift ;;
        --status) SHOW_STATUS=1; shift ;;
        -h|--help) awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"; exit 0 ;;
        --) shift; break ;;
        -*) die "Unknown option: $1 (see --help)" ;;
        *) break ;;
    esac
done

find_sunshine_log() {
    if [ -n "${SUNSHINE_LOG:-}" ]; then
        printf '%s\n' "$SUNSHINE_LOG"
        return 0
    fi
    local f
    for f in "$HOME/.config/sunshine/sunshine.log" \
             "$HOME"/.var/app/dev.lizardbyte.*/config/sunshine/sunshine.log; do
        if [ -f "$f" ]; then
            printf '%s\n' "$f"
            return 0
        fi
    done
    printf '\n'
}

has_systemd_user() {
    command -v systemd-run >/dev/null 2>&1 \
        && command -v systemctl >/dev/null 2>&1 \
        && systemctl --user show-environment >/dev/null 2>&1
}

is_streaming() {
    case "${SUNBEAM_BUILD_FORCE_STATE:-}" in
        streaming) return 0 ;;
        idle) return 1 ;;
    esac

    if [ "${SUNBEAM_BUILD_SKIP_PGREP:-0}" != 1 ]; then
        pgrep -x 'sunshine|sunbeam' >/dev/null 2>&1 || return 1
    fi

    local log_file
    log_file="$(find_sunshine_log)"
    [ -n "$log_file" ] && [ -f "$log_file" ] || return 1

    local last
    last="$(grep -aE 'CLIENT CONNECTED|CLIENT DISCONNECTED|Sunbeam virtual display: session stopped|Sunbeam isolated session: (stream detached|keeping headless|stopping headless)|PipeWire stream state: paused -> unconnected' "$log_file" 2>/dev/null | tail -n 1 || true)"
    [[ "$last" == *"CLIENT CONNECTED"* ]]
}

apply_slice_state() {
    local target="$1"
    local announce="${2:-1}"
    if [ "$target" = "streaming" ]; then
        systemctl --user set-property "$SLICE" \
            "CPUQuota=$QUOTA" "CPUWeight=$WEIGHT" "IOWeight=$IO_WEIGHT" >/dev/null 2>&1 || true
        if [ "$announce" = 1 ]; then
            log_msg "Stream active -> throttled (CPUQuota=$QUOTA, CPUWeight=$WEIGHT, IOWeight=$IO_WEIGHT)"
        fi
    else
        systemctl --user set-property "$SLICE" \
            "CPUQuota=" "CPUWeight=100" "IOWeight=100" >/dev/null 2>&1 || true
        if [ "$announce" = 1 ]; then
            log_msg "Stream ended -> unthrottled (full CPU/IO)"
        fi
    fi
}

if [ "$SHOW_STATUS" = 1 ]; then
    log_file="$(find_sunshine_log)"
    if is_streaming; then
        state="streaming"
    else
        state="idle"
    fi
    echo "State:   $state"
    echo "Log:     ${log_file:-<not found>}"
    if has_systemd_user; then
        echo "Systemd: available ($SLICE)"
        systemctl --user show "$SLICE" -p CPUQuotaPerSecUSec -p CPUWeight -p IOWeight 2>/dev/null || true
    else
        echo "Systemd: unavailable (will fall back to static nice/ionice)"
    fi
    exit 0
fi

[ $# -gt 0 ] || die "No command specified (usage: sunbeam-build-run [options] -- <command> [args...])"

if [ "$NO_THROTTLE" = 1 ]; then
    exec "$@"
fi

if ! has_systemd_user; then
    if is_streaming; then
        log_msg "Stream active (no systemd user scopes) -> running with static nice -n 19"
        if command -v ionice >/dev/null 2>&1; then
            exec ionice -c 3 nice -n 19 "$@"
        fi
        exec nice -n 19 "$@"
    fi
    exec "$@"
fi

PARENT_PID="$$"
if is_streaming; then
    INITIAL_STATE="streaming"
else
    INITIAL_STATE="idle"
fi
apply_slice_state "$INITIAL_STATE" 1

WATCHER_PID=""
cleanup() {
    if [ -n "$WATCHER_PID" ]; then
        kill "$WATCHER_PID" 2>/dev/null || true
        wait "$WATCHER_PID" 2>/dev/null || true
        WATCHER_PID=""
    fi
}
trap cleanup EXIT INT TERM

(
    last_state="$INITIAL_STATE"
    while kill -0 "$PARENT_PID" 2>/dev/null; do
        sleep "$POLL" || break
        kill -0 "$PARENT_PID" 2>/dev/null || break
        if is_streaming; then
            cur_state="streaming"
        else
            cur_state="idle"
        fi
        if [ "$cur_state" != "$last_state" ]; then
            apply_slice_state "$cur_state" 1
            last_state="$cur_state"
        fi
    done
) &
WATCHER_PID=$!

set +e
systemd-run --user --scope --slice="$SLICE" --quiet --collect -- nice -n 15 "$@"
cmd_rc=$?
set -e

cleanup
exit "$cmd_rc"
