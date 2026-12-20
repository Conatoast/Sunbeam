#!/usr/bin/env bash
# Automated test verifying live CPUQuota/CPUWeight/IOWeight throttling & unthrottling
# in tools/sunbeam-build-run.sh without touching any running stream or service.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
RUNNER="$ROOT/tools/sunbeam-build-run.sh"
SLICE="sunbeam-builds.slice"

tmp_log="$(mktemp)"
cleanup() {
    rm -f "$tmp_log"
    # Restore slice to match the real current stream state.
    "$RUNNER" --status >/dev/null 2>&1 || true
    if "$RUNNER" --status 2>/dev/null | grep -q '^State: *streaming$'; then
        systemctl --user set-property "$SLICE" CPUQuota=200% CPUWeight=10 IOWeight=10 >/dev/null 2>&1 || true
    else
        systemctl --user set-property "$SLICE" CPUQuota= CPUWeight=100 IOWeight=100 >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

assert_slice() {
    local expected_quota="$1"
    local expected_weight="$2"
    local expected_io="$3"
    local actual_quota actual_weight actual_io
    actual_quota="$(systemctl --user show "$SLICE" -p CPUQuotaPerSecUSec --value)"
    actual_weight="$(systemctl --user show "$SLICE" -p CPUWeight --value)"
    actual_io="$(systemctl --user show "$SLICE" -p IOWeight --value)"
    if [ "$actual_quota" != "$expected_quota" ] || [ "$actual_weight" != "$expected_weight" ] || [ "$actual_io" != "$expected_io" ]; then
        echo "FAIL: expected quota=$expected_quota weight=$expected_weight io=$expected_io, got quota=$actual_quota weight=$actual_weight io=$actual_io" >&2
        exit 1
    fi
}

echo "[2026-12-20 00:00:00.000]: Info: CLIENT CONNECTED" > "$tmp_log"

# Verify --status works cleanly
status_out="$(SUNSHINE_LOG="$tmp_log" SUNBEAM_BUILD_SKIP_PGREP=1 "$RUNNER" --status)"
printf '%s\n' "$status_out" | grep -q '^State: *streaming$'

# Verify --anyway runs command and preserves exit code
out="$(SUNSHINE_LOG="$tmp_log" SUNBEAM_BUILD_SKIP_PGREP=1 "$RUNNER" --anyway -- echo ok)"
[ "$out" = "ok" ]

# Launch a short sleep inside the dynamic throttler and flip stream state live mid-run.
SUNSHINE_LOG="$tmp_log" SUNBEAM_BUILD_SKIP_PGREP=1 "$RUNNER" --poll 0.2 -- sleep 5 &
runner_pid=$!

sleep 0.6
assert_slice "2s" "10" "10"
echo "PASS: initial streaming state throttled (2s / 10 / 10)"

echo "[2026-12-20 00:00:01.000]: Info: Sunbeam virtual display: session stopped; removing virtual output in 20s" >> "$tmp_log"
sleep 0.8
assert_slice "infinity" "100" "100"
echo "PASS: mid-run disconnect unthrottled live (infinity / 100 / 100)"

echo "[2026-12-20 00:00:02.000]: Info: CLIENT CONNECTED" >> "$tmp_log"
sleep 0.8
assert_slice "2s" "10" "10"
echo "PASS: mid-run reconnect re-throttled live (2s / 10 / 10)"

wait "$runner_pid"

# Verify non-zero exit code is propagated faithfully.
set +e
SUNSHINE_LOG="$tmp_log" SUNBEAM_BUILD_SKIP_PGREP=1 "$RUNNER" --quiet -- bash -c 'exit 42'
rc=$?
set -e
[ "$rc" -eq 42 ] || { echo "FAIL: expected exit code 42, got $rc" >&2; exit 1; }
echo "PASS: exit code propagated (42)"

echo "All sunbeam-build-run tests passed."
