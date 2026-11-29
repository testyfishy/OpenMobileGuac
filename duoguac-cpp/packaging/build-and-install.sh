#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_DIR}/build"

cmake -S "${REPO_DIR}" -B "${BUILD_DIR}" -G Ninja -DCMAKE_BUILD_TYPE=Release -DDUOGUAC_BUILD_TESTS=ON
cmake --build "${BUILD_DIR}" --parallel
QT_QPA_PLATFORM=offscreen ctest --test-dir "${BUILD_DIR}" --output-on-failure

PREFIX_BIN="${HOME}/.local/bin"
PREFIX_APPS="${HOME}/.local/share/applications"
mkdir -p "${PREFIX_BIN}" "${PREFIX_APPS}"
install -m 0755 "${BUILD_DIR}/duoguac" "${PREFIX_BIN}/duoguac"
sed "s|^Exec=.*|Exec=${PREFIX_BIN}/duoguac|" "${SCRIPT_DIR}/duoguac.desktop" > "${PREFIX_APPS}/duoguac.desktop"
chmod 0644 "${PREFIX_APPS}/duoguac.desktop"

if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database "${PREFIX_APPS}" >/dev/null 2>&1 || true
fi
if command -v kbuildsycoca6 >/dev/null 2>&1; then
  kbuildsycoca6 >/dev/null 2>&1 || true
fi

echo "Installed ${PREFIX_BIN}/duoguac and ${PREFIX_APPS}/duoguac.desktop"
