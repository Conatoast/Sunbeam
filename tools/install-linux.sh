#!/usr/bin/env bash
# Deprecated compatibility wrapper forwarding to tools/install.sh --no-moonbeam.
#
#   tools/install-linux.sh [options]
#
# Legacy options mapped to tools/install.sh:
#   --build-dir <dir>            -> --build-dir <dir>
#   --target <prefix>/bin/sunbeam -> --prefix <prefix>
#   --skip-build                 -> --skip-build
#   --skip-test                  -> --skip-tests
#   --restart                    -> --restart
#   --clean-legacy-streamscreen  -> --clean-legacy-streamscreen
#   -h, --help                   Show this help (see also: tools/install.sh --help)
#
# Any other options are passed through to tools/install.sh.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

die() {
    echo "Error: $*" >&2
    exit 1
}

args=()
while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir)
            [ $# -ge 2 ] || die "--build-dir requires a path"
            args+=(--build-dir "$2")
            shift 2
            ;;
        --target)
            [ $# -ge 2 ] || die "--target requires a path"
            target="$2"
            if [[ "$target" == */bin/sunbeam ]]; then
                args+=(--prefix "${target%/bin/sunbeam}")
            else
                die "--target must end with /bin/sunbeam (got '$target'). Use tools/install.sh --prefix <dir> instead."
            fi
            shift 2
            ;;
        --skip-build)
            args+=(--skip-build)
            shift
            ;;
        --skip-test)
            args+=(--skip-tests)
            shift
            ;;
        --restart)
            args+=(--restart)
            shift
            ;;
        --clean-legacy-streamscreen)
            args+=(--clean-legacy-streamscreen)
            shift
            ;;
        -h|--help)
            awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"
            exit 0
            ;;
        *)
            args+=("$1")
            shift
            ;;
    esac
done

echo "Notice: tools/install-linux.sh is deprecated; forwarding to tools/install.sh --no-moonbeam." >&2
exec bash "$SCRIPT_DIR/install.sh" --no-moonbeam "${args[@]}"
