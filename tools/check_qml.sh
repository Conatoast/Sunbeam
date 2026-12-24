#!/usr/bin/env bash
# Validate Sunbeam QML files (extracted effects/overlays) with Qt 6 qmllint.
# Usage:
#   tools/check_qml.sh                     # lint all *.qml under src_assets/ and src/
#   tools/check_qml.sh path/to/file.qml... # lint explicit files
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

QMLLINT=""
for candidate in \
  "${QMLLINT_BIN:-}" \
  "$(command -v qmllint6 2>/dev/null || true)" \
  "$(command -v qmllint 2>/dev/null || true)" \
  /usr/lib/qt6/bin/qmllint \
  /usr/lib64/qt6/bin/qmllint; do
  if [[ -n "${candidate}" && -x "${candidate}" ]]; then
    QMLLINT="${candidate}"
    break
  fi
done

if [[ -z "${QMLLINT}" ]]; then
  echo "ERROR: qmllint (Qt 6) not found in PATH or /usr/lib/qt6/bin/qmllint." >&2
  echo "Install qt6-declarative (Arch) or qt6-declarative-dev-tools (Debian/Ubuntu)." >&2
  exit 2
fi

FILES=()
if [[ $# -gt 0 ]]; then
  FILES=("$@")
else
  while IFS= read -r -d '' f; do
    FILES+=("$f")
  done < <(find "${REPO_ROOT}/src_assets" "${REPO_ROOT}/src" -type f -name '*.qml' -print0 2>/dev/null)
fi

if [[ ${#FILES[@]} -eq 0 ]]; then
  echo "check_qml.sh: no .qml files found yet (using ${QMLLINT}); nothing to lint."
  exit 0
fi

# KWin scripts import runtime-only modules (org.kde.kwin, org.kde.plasma.core, etc.) and access
# KWin globals (`workspace`, `options`, `KWin`). Keep syntax, JS errors, duplicate properties,
# and invalid QtQuick properties as hard errors while softening runtime-module/unqualified warnings
# to info so qmllint catches real bugs without false-failing on KWin host globals.
echo "check_qml.sh: linting ${#FILES[@]} QML file(s) with ${QMLLINT}"
"${QMLLINT}" \
  --import info \
  --unqualified info \
  --missing-property info \
  --access-singleton-via-object info \
  "${FILES[@]}"
echo "check_qml.sh: OK (${#FILES[@]} file(s) passed)"
