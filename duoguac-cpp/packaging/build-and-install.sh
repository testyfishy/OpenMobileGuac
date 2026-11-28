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
install -m 0644 "${SCRIPT_DIR}/duoguac.desktop" "${PREFIX_APPS}/duoguac.desktop"

echo "Installed ${PREFIX_BIN}/duoguac and ${PREFIX_APPS}/duoguac.desktop"
